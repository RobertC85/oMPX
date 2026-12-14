// stream_input.cpp: the FFmpeg decoder thread behind a ring buffer (TECHSPEC section 7).
//
// Threads: one decoder thread per StreamInput (run()/runFiles(), normal priority) connects, decodes, resamples and
// push()es; the audio thread (or a service's audio path) calls read() once per 60 ms block; the main thread reads the
// status accessors. The ring is guarded by the mutex rb_: it is NOT lock-free. The critical sections are short
// copies, but the audio thread can wait for a normal-priority thread holding rb_, including the overrun path's LOGW
// under the lock. That is a documented exception (CLAUDE.md); do not widen it, and do not "fix" it without
// measuring on the PowerEdge.
//
// Invariants: the buffer plays through a reconnect (state() stays Playing while out_ is set), so a drop shorter than
// the buffer causes no failover; a short read is an underrun and re-buffers to the full target; the resampler is set
// up from the first decoded frame; the five FFmpeg handles are released by the Av destructor on every exit path.
#include "stream_input.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include "log.h"
#include "playlist.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

// Timings and limits of the decoder thread. TECHSPEC section 7 has the reasoning.
namespace {
constexpr int kRetryAfterAudioMs = 250;   // reconnect delay after a connection that delivered audio: a quick retry is seamless
constexpr int kRetryBridgingMs = 500;     // ...while the buffer is still playing out (the drop may yet be bridged)
constexpr double kDriftOnS = 0.25;        // drift control starts when the average fill is this far (s) from the target...
constexpr double kDriftOffS = 0.05;       // ...and stops when it is back within this (hysteresis, so swr stays on its exact path)
constexpr double kDriftCloseS = 30.0;     // it tries to close the gap over about this long
constexpr int kDriftMaxDivisor = 500;     // ...by at most 1/500 of the samples (0.2 %) per call
constexpr double kFillEmaKeep = 0.98;     // fill average, per decoded frame: old weight...
constexpr double kFillEmaNew = 0.02;      // ...and new weight (a separate constant: 1 - 0.98 is a different double)
constexpr const char *kProbeSize = "131072";    // avformat probesize: 128 KB
constexpr const char *kAnalyzeUs = "1000000";   // avformat analyzeduration: 1 s, in microseconds
constexpr int kRingTargetMultiple = 4;    // ring capacity = this many times buffer_ms...
constexpr int kRingMinMs = 8000;          // ...but at least this long: a stall drops back to the target instead of overflowing
constexpr double kFilesAheadS = 0.5;      // files mode: the decoder pauses when the buffer is this far (s) above its target...
constexpr int kFilesWaitMs = 20;          // ...and looks again every 20 ms

// Delay before the next connection attempt (ms); backoffS (seconds) is updated for the attempt after it.
// After a connection that delivered audio, retry at once (the buffer is still playing and a quick reconnect is
// seamless); after failed attempts back off 2, 4, 8 ... maxS. While the buffer is still playing, keep retrying
// every 0.5 s: the drop may yet be bridged.
int nextRetryDelayMs(bool hadAudio, bool bridging, int &backoffS, int minS, int maxS) {
    const int waitMs = hadAudio ? kRetryAfterAudioMs : bridging ? kRetryBridgingMs : backoffS * 1000;
    if (hadAudio || bridging) backoffS = minS; else backoffS = std::min(backoffS * 2, maxS);
    return waitMs;
}
}

static double monoS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static std::string avError(int e) { char b[128]; av_strerror(e, b, sizeof b); return b; }

void StreamInput::start(const StreamSettings &s) {
    stop();
    s_ = s; quit_ = false; out_ = false;
    // Room for 4x the target (min 8 s), allocated here so nothing allocates on the audio or decoder path afterwards.
    // The headroom is deliberate: if the consumer stalls, push() drops back to the target fill (a logged overrun)
    // instead of the ring overflowing into old audio.
    ring_.assign((size_t)rate_ * 2 * std::max(kRingTargetMultiple * s.bufferMs, kRingMinMs) / 1000, 0.f);
    head_ = tail_ = 0; fill_ = 0;
    th_ = std::thread([this] { if (s_.playlist) runFiles(); else run(); });
}

void StreamInput::stop() {
    if (!th_.joinable()) return;
    quit_ = true; cv_.notify_all(); th_.join(); state_ = Idle;
}

void StreamInput::setTitle(const std::string &t) {
    std::lock_guard<std::mutex> g(meta_);
    if (t != title_) { title_ = t; titleSerial_++; }
}
std::string StreamInput::info() { std::lock_guard<std::mutex> g(meta_); return info_; }
std::string StreamInput::lastError() { std::lock_guard<std::mutex> g(meta_); return err_; }
std::string StreamInput::title() {
    std::lock_guard<std::mutex> g(meta_);
    if (s_.playlist) advanceMarks();
    return title_;
}
std::string StreamInput::item() { std::lock_guard<std::mutex> g(meta_); advanceMarks(); return marks_.empty() ? std::string() : marks_.front().item; }
long StreamInput::itemSerial() { std::lock_guard<std::mutex> g(meta_); advanceMarks(); return itemSerial_; }
// files mode: the file on air is the last one whose audio starts at or before the play position
void StreamInput::advanceMarks() {
    bool moved = false;
    while (marks_.size() > 1 && marks_[1].at <= consumed_) { marks_.pop_front(); moved = true; }
    if (moved) { itemSerial_++; if (marks_.front().title != title_) { title_ = marks_.front().title; titleSerial_++; } }
}

void StreamInput::push(const float *s, int frames) {
    std::lock_guard<std::mutex> g(rb_);
    const size_t cap = ring_.size() / 2;
    if ((size_t)fill_ + frames > cap) {             // consumer stalled or far too slow: drop back to the target fill
        size_t keep = (size_t)rate_ * s_.bufferMs / 1000, drop = fill_ - std::min<size_t>(fill_, keep);
        tail_ = (tail_ + drop) % cap; fill_ -= drop; consumed_ += drop; overruns_++;
        LOGW("%s: buffer overrun, dropped %.2f s", s_.tag.c_str(), drop / (double)rate_);
    }
    for (int i = 0; i < frames; i++) { ring_[2 * head_] = s[2 * i]; ring_[2 * head_ + 1] = s[2 * i + 1]; head_ = (head_ + 1) % cap; }
    fill_ += frames; pushed_ += frames;
    if (!out_ && fill_ >= (long)rate_ * s_.bufferMs / 1000) { out_ = true; LOGI("%s: buffered %.1f s, playing", s_.tag.c_str(), fill_ / (double)rate_); }
}

int StreamInput::read(double *out, int frames) {
    int got = 0;
    {
        std::lock_guard<std::mutex> g(rb_);
        // keeps playing from the buffer while the connection is being re-established; paused: nothing is used, so
        // the place is kept
        if (out_ && !paused_) {
            const size_t cap = ring_.size() / 2;
            got = (int)std::min<long>(frames, fill_);
            for (int i = 0; i < got; i++) { out[2 * i] = ring_[2 * tail_]; out[2 * i + 1] = ring_[2 * tail_ + 1]; tail_ = (tail_ + 1) % cap; }
            fill_ -= got; consumed_ += got;
            if (got < frames) { underruns_++; out_ = false; }
        }
    }
    std::fill(out + 2 * got, out + 2 * frames, 0.0);
    return got;
}

void StreamInput::run() {
    int backoff = s_.reconnectMinS;
    while (!quit_) {
        bool hadAudio = session(s_.url);
        if (quit_) break;
        state_ = Error; reconnects_++;
        const bool bridging = out_ && fill_ > 0;
        const int waitMs = nextRetryDelayMs(hadAudio, bridging, backoff, s_.reconnectMinS, s_.reconnectMaxS);
        LOGW("%s: %s; reconnecting in %.1f s (%.1f s buffered)", s_.tag.c_str(), lastError().c_str(), waitMs / 1000.0, fillSeconds());
        std::unique_lock<std::mutex> l(wait_);
        cv_.wait_for(l, std::chrono::milliseconds(waitMs), [this] { return quit_.load(); });
    }
}

// Files mode: one session per file, straight on to the next at the end of each, so the buffer never notices.
// A file that can't be opened or decoded is skipped; when nothing in the list plays (folder missing, NAS share
// down, only broken files) the input reports an error and reads the list again after a back-off.
void StreamInput::runFiles() {
    int backoff = s_.reconnectMinS, failedInARow = 0;
    while (!quit_) {
        const std::string f = s_.playlist->next();
        if (!f.empty()) {
            { std::lock_guard<std::mutex> g(meta_); err_.clear(); }
            const bool played = session(f);
            if (quit_) break;
            if (played) {
                failedInARow = 0; backoff = s_.reconnectMinS;
                if (lastError() != "stream ended") LOGW("%s: %s stopped early: %s", s_.tag.c_str(), f.c_str(), lastError().c_str());
                continue;
            }
            LOGW("%s: skipped %s: %s", s_.tag.c_str(), f.c_str(), lastError().c_str());
            if (++failedInARow < std::max(1, s_.playlist->count())) continue;   // try the rest of the list
            setError("none of the " + std::to_string(failedInARow) + " file(s) could be played");
        } else setError(s_.playlist->problem());
        state_ = Error; failedInARow = 0; reconnects_++;
        LOGW("%s: %s; reading the list again in %d s (%.1f s buffered)", s_.tag.c_str(), lastError().c_str(), backoff, fillSeconds());
        std::unique_lock<std::mutex> l(wait_);
        cv_.wait_for(l, std::chrono::seconds(backoff), [this] { return quit_.load(); });
        backoff = std::min(backoff * 2, s_.reconnectMaxS);
    }
}

// The FFmpeg handles and the state of one session(). The destructor releases them all, in the order the old
// "done:" label did, so every exit path of session() cleans up the same way.
struct StreamInput::Av {
    AVFormatContext *fmt = nullptr; AVDictionary *opts = nullptr; AVCodecContext *dec = nullptr; SwrContext *swr = nullptr;
    AVPacket *pkt = av_packet_alloc(); AVFrame *frm = av_frame_alloc();
    int si = -1;                    // the audio stream's index
    bool hadAudio = false;          // audio was decoded and pushed: resets the back-off
    std::vector<float> out;         // resampler output
    double fillAvg = -1; bool correcting = false;   // drift control: average buffer fill (frames), compensation on
    std::string lastIcy;            // last ICY metadata packet seen
    ~Av() {
        av_dict_free(&opts);
        if (swr) swr_free(&swr);
        if (dec) avcodec_free_context(&dec);
        if (fmt) avformat_close_input(&fmt);
        av_packet_free(&pkt); av_frame_free(&frm);
    }
};

// one connection; returns true if any audio was decoded (resets the back-off)
bool StreamInput::session(const std::string &url) {
    state_ = Connecting;   // the buffer is kept: whatever is left plays out while we reconnect
    Av av;
    if (openInput(url, av) && findAudioStream(av)) {
        if (s_.playlist) markFileStart(av, url);
        decodeLoop(av);
    }
    if (av.fmt && !av.hadAudio) lastFmt_ = nullptr;   // opened but nothing decoded: don't trust the remembered container
    return av.hadAudio;
}

// connect (or open the file) and, only when the headers do not name the codec, probe. false = failed (setError done).
bool StreamInput::openInput(const std::string &url, Av &av) {
    int e;
    av.fmt = avformat_alloc_context();
    av.fmt->interrupt_callback.callback = [](void *p) -> int {
        auto *self = (StreamInput *)p; return self->quit_ || monoS() - self->lastIo_ > self->s_.timeoutS;
    };
    av.fmt->interrupt_callback.opaque = this;
    av_dict_set(&av.opts, "user_agent", s_.userAgent.c_str(), 0);
    av_dict_set(&av.opts, "icy", "1", 0);
    av_dict_set(&av.opts, "rw_timeout", std::to_string((long long)s_.timeoutS * 1000000).c_str(), 0);
    av_dict_set(&av.opts, "probesize", kProbeSize, 0);
    av_dict_set(&av.opts, "analyzeduration", kAnalyzeUs, 0);
    lastIo_ = monoS();

    LOGI("%s: %s %s", s_.tag.c_str(), s_.playlist ? "opening" : "connecting to", url.c_str());
    // FFmpeg identifies the container only after reading 2 KB, which for a low-bitrate stream (or near-silent FLAC)
    // can take seconds of real time. On a reconnect, reuse the container found last time so nothing is probed.
    if ((e = avformat_open_input(&av.fmt, url.c_str(), s_.playlist ? nullptr : lastFmt_, &av.opts)) < 0) {
        setError("connect failed: " + avError(e)); av.fmt = nullptr;   // avformat_open_input has freed it
        if (e == AVERROR_INVALIDDATA) lastFmt_ = nullptr;   // the stream changed container: probe next time
        return false;
    }
    lastIo_ = monoS();
    lastFmt_ = av.fmt->iformat;
    // Probing waits for up to analyzeduration of audio, which arrives in real time: on a reconnect that is time the
    // buffer has to bridge (2026-11-15 PowerEdge test: a 4 s reconnect outlasted a 3.6 s buffer). Ogg (FLAC/Vorbis/
    // Opus), MP3 and ADTS AAC headers already name the codec; the decoder works out rate and channels itself and the
    // resampler is set up from the first decoded frame, so only probe when the codec is unknown.
    // Measured with the bypass (passing lastFmt_ above, probesize 128 KB, analyzeduration 1 s as upper bounds):
    // reconnect 1.7 s in the VM (7.7 s before), about 2 s on the PowerEdge, swaps bridged. lastFmt_ is cleared when
    // the container changed (AVERROR_INVALIDDATA) or a session decoded nothing, so a wrong guess costs one probe.
    bool known = false;
    for (unsigned i = 0; i < av.fmt->nb_streams; i++) {
        const AVCodecParameters *cp = av.fmt->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_AUDIO && cp->codec_id != AV_CODEC_ID_NONE) known = true;
    }
    if (!known && (e = avformat_find_stream_info(av.fmt, nullptr)) < 0) { setError("no stream info: " + avError(e)); return false; }
    LOGD("%s: %s", s_.tag.c_str(), known ? "headers complete, no probing" : "probed stream info");
    return true;
}

// pick the audio stream and open its decoder. false = none usable (setError done).
bool StreamInput::findAudioStream(Av &av) {
    int e;
    // av_find_best_stream skips audio streams whose rate/channels aren't known yet (as in unprobed Ogg FLAC), so pick
    // the first audio stream with a decoder ourselves
    for (unsigned i = 0; i < av.fmt->nb_streams && av.si < 0; i++)
        if (av.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && avcodec_find_decoder(av.fmt->streams[i]->codecpar->codec_id)) av.si = (int)i;
    if (av.si < 0) { setError("no audio stream"); return false; }
    AVStream *st = av.fmt->streams[av.si];
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    if (!c) { setError("no decoder for codec"); return false; }
    av.dec = avcodec_alloc_context3(c); avcodec_parameters_to_context(av.dec, st->codecpar);
    if ((e = avcodec_open2(av.dec, c, nullptr)) < 0) { setError("decoder open failed: " + avError(e)); return false; }
    LOGD("%s: opened, decoding %s/%s", s_.tag.c_str(), av.fmt->iformat->name, c->name);
    return true;
}

// files mode: a file's title is its tags (artist - title), else its name; mark where its audio starts in the buffer
void StreamInput::markFileStart(Av &av, const std::string &url) {
    AVStream *st = av.fmt->streams[av.si]; AVFormatContext *fmt = av.fmt;
    auto tag = [&](const char *k) { AVDictionaryEntry *x = av_dict_get(st->metadata, k, nullptr, 0); if (!x) x = av_dict_get(fmt->metadata, k, nullptr, 0); return x ? std::string(x->value) : std::string(); };
    const std::string a = tag("artist"), t = tag("title");
    std::string name = url.substr(url.find_last_of("/\\") + 1); name = name.substr(0, name.find_last_of('.'));
    std::lock_guard<std::mutex> g(meta_);
    marks_.push_back({pushed_.load(), url, t.empty() ? name : a.empty() ? t : a + " - " + t});
    if (marks_.size() == 1) { itemSerial_++; title_ = marks_.front().title; titleSerial_++; }
}

// read, decode, resample and push until the stream ends, fails or quit_ is set
void StreamInput::decodeLoop(Av &av) {
    int e;
    while (!quit_) {
        if ((e = av_read_frame(av.fmt, av.pkt)) < 0) { setError(e == AVERROR_EOF ? "stream ended" : "read failed: " + avError(e)); break; }
        lastIo_ = monoS();
        handleMetadata(av);
        if (av.pkt->stream_index != av.si) { av_packet_unref(av.pkt); continue; }
        if ((e = avcodec_send_packet(av.dec, av.pkt)) < 0) LOGD("%s: decode error %s", s_.tag.c_str(), avError(e).c_str());
        av_packet_unref(av.pkt);
        while (avcodec_receive_frame(av.dec, av.frm) == 0)
            if (!resampleAndPush(av)) return;
    }
}

// metadata: ICY (MP3/AAC over Icecast) or in-stream comments (Ogg FLAC/Vorbis/Opus). Files mode takes it from the tags instead.
void StreamInput::handleMetadata(Av &av) {
    AVFormatContext *fmt = av.fmt; const int si = av.si;
    uint8_t *icy = nullptr;
    if (!s_.playlist && fmt->pb && av_opt_get(fmt->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &icy) >= 0 && icy) {
        std::string m = (const char *)icy; av_free(icy);
        if (m != av.lastIcy) {
            av.lastIcy = m; size_t p = m.find("StreamTitle='");
            if (p != std::string::npos) { p += 13; size_t q = m.find("';", p); setTitle(m.substr(p, q == std::string::npos ? std::string::npos : q - p)); }
        }
    }
    if (!s_.playlist && av.pkt->stream_index == si && (fmt->streams[si]->event_flags & AVSTREAM_EVENT_FLAG_METADATA_UPDATED || fmt->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED)) {
        fmt->streams[si]->event_flags &= ~AVSTREAM_EVENT_FLAG_METADATA_UPDATED; fmt->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
        AVDictionary *md = fmt->streams[si]->metadata;
        AVDictionaryEntry *t = av_dict_get(md, "title", nullptr, 0);
        if (!t) t = av_dict_get(fmt->metadata, "title", nullptr, 0);
        AVDictionaryEntry *a = av_dict_get(md, "artist", nullptr, 0);
        if (!a) a = av_dict_get(fmt->metadata, "artist", nullptr, 0);
        if (t || a) setTitle(std::string(a ? a->value : "") + (a && t ? " - " : "") + (t ? t->value : ""));
    }
}

// the resampler is set up on the first decoded frame, when the real format is known. false = failed (setError done).
bool StreamInput::setupResampler(Av &av) {
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&av.swr, &stereo, AV_SAMPLE_FMT_FLT, rate_, &av.frm->ch_layout, (AVSampleFormat)av.frm->format, av.frm->sample_rate, 0, nullptr) < 0 ||
        swr_init(av.swr) < 0) { setError("resampler setup failed"); return false; }
    char inf[256];   // the real format, from the first decoded frame
    snprintf(inf, sizeof inf, "%s/%s %d Hz %d ch%s", av.fmt->iformat->name, av.dec->codec->name, av.frm->sample_rate, av.frm->ch_layout.nb_channels,
             av.fmt->bit_rate > 0 ? (" " + std::to_string(av.fmt->bit_rate / 1000) + " kb/s").c_str() : "");
    setInfo(inf);
    LOGI("%s: %s: %s", s_.tag.c_str(), s_.playlist ? "playing" : "connected", inf);
    state_ = Buffering;   // = connected and decoding
    return true;
}

// one decoded frame: resample (with drift control) and push into the ring. false = stop the session.
bool StreamInput::resampleAndPush(Av &av) {
    if (!av.swr && !setupResampler(av)) return false;
    const int maxOut = swr_get_out_samples(av.swr, av.frm->nb_samples) + 64;
    av.out.resize((size_t)maxOut * 2);
    applyDriftControl(av, maxOut);
    uint8_t *o8 = (uint8_t *)av.out.data();
    const int n = swr_convert(av.swr, &o8, maxOut, (const uint8_t **)av.frm->extended_data, av.frm->nb_samples);
    if (n > 0 && s_.playlist) throttleFilesMode();
    if (n > 0) { push(av.out.data(), n); av.hadAudio = true; }
    return true;
}

// Drift control: the stream arrives at the sender's clock and leaves at the sound card's, so the fill creeps up or
// down. Steer it toward the target (only once playing; +-0.2 % maximum) with swr_set_compensation. The 0.2 % limit
// keeps the pitch change inaudible; the dead band and hysteresis below keep swr on its exact fast path almost all the
// time. Runs once per decoded frame on the decoder thread; av.fillAvg is in frames, err in frames.
void StreamInput::applyDriftControl(Av &av, int maxOut) {
    const long target = (long)rate_ * s_.bufferMs / 1000;
    const long f = fill_;
    av.fillAvg = av.fillAvg < 0 ? f : kFillEmaKeep * av.fillAvg + kFillEmaNew * f;
    static const bool noDrift = getenv("OMPX_NO_DRIFT") != nullptr;   // diagnostics only
    // Compensation takes swr off its fast exact-ratio path, so only correct outside a +-250 ms dead band, and
    // keep correcting until back within 50 ms (hysteresis). Typical sound-card/stream drift (<=100 ppm) needs a
    // correction burst every few minutes.
    if (!out_ || noDrift || s_.playlist) return;   // files are read at our own pace: no drift
    const double err = target - av.fillAvg;         // frames short of target
    if (!av.correcting && fabs(err) > kDriftOnS * rate_) { av.correcting = true; LOGD("%s: drift correction on (%.0f ms off)", s_.tag.c_str(), err * 1000 / rate_); }
    if (av.correcting && fabs(err) < kDriftOffS * rate_) { av.correcting = false; swr_set_compensation(av.swr, 0, 0); LOGD("%s: drift correction off", s_.tag.c_str()); }
    if (av.correcting) {
        const int dist = maxOut; int delta = (int)lround(err * dist / (rate_ * kDriftCloseS));   // close the gap over ~30 s
        const int lim = std::max(1, dist / kDriftMaxDivisor); delta = std::max(-lim, std::min(lim, delta));   // at most 0.2 %
        if (delta) swr_set_compensation(av.swr, delta, dist);
    }
}

// Files mode: read no faster than the audio is used, keeping the buffer at its target. A file decodes far faster than
// real time; without this it would fill the ring in seconds (overrun, dropped audio). The wait is a condition-variable timeout (not a sleep) so stop() is immediate.
// Called per pushed frame, decoder thread only; refreshes lastIo_ because waiting here is not a stalled read.
void StreamInput::throttleFilesMode() {
    const long target = (long)rate_ * s_.bufferMs / 1000, margin = (long)(kFilesAheadS * rate_);
    while (!quit_ && fill_ > target + margin) {
        std::unique_lock<std::mutex> l(wait_);
        cv_.wait_for(l, std::chrono::milliseconds(kFilesWaitMs), [this] { return quit_.load(); });
    }
    lastIo_ = monoS();   // the wait is not a stalled read
}
