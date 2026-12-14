// audio_io.cpp: ALSA PCM transfer and the float32 WAV sink. See audio_io.h for the interfaces, latency choice and thread
// rules. The only file that includes <alsa/asoundlib.h>. AlsaPcm::open runs on the main thread; xfer() and WavSink::write
// run on the audio thread. The sample format tried in order S32, S24, S16, float because the Juli@ takes S32_LE only, and
// rate resampling is refused (set_rate_resample 0): a silent ALSA rate conversion would hide a wrong card setup.
#include "audio_io.h"
#include <alsa/asoundlib.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>

// AlsaPcm keeps the sample format as an int (the header has no ALSA types); this turns it back
static inline snd_pcm_format_t alsaFormat(int f) { return (snd_pcm_format_t)f; }

// ---------------------------------------------------------------- ALSA
AlsaPcm::~AlsaPcm() { if (h_) snd_pcm_close(h_); }

bool AlsaPcm::open(const std::string &dev, Dir dir, int rate, int latencyMs) {
    dev_ = dev; dir_ = dir;
    int e = snd_pcm_open(&h_, dev.c_str(), dir == Playback ? SND_PCM_STREAM_PLAYBACK : SND_PCM_STREAM_CAPTURE, 0);
    if (e < 0) { LOGE("alsa %s: open failed: %s", dev.c_str(), snd_strerror(e)); return false; }
    const snd_pcm_format_t fmts[] = {SND_PCM_FORMAT_S32_LE, SND_PCM_FORMAT_S24_LE, SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_FLOAT_LE};
    snd_pcm_hw_params_t *hw; snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(h_, hw);
    snd_pcm_hw_params_set_access(h_, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    fmt_ = SND_PCM_FORMAT_UNKNOWN;
    for (auto f : fmts) if (snd_pcm_hw_params_test_format(h_, hw, f) == 0) { fmt_ = f; break; }
    if (fmt_ == SND_PCM_FORMAT_UNKNOWN) { LOGE("alsa %s: no supported sample format", dev.c_str()); return false; }
    snd_pcm_hw_params_set_format(h_, hw, alsaFormat(fmt_));
    if ((e = snd_pcm_hw_params_set_channels(h_, hw, 2)) < 0) { LOGE("alsa %s: 2 channels not supported: %s", dev.c_str(), snd_strerror(e)); return false; }
    if ((e = snd_pcm_hw_params_set_rate_resample(h_, hw, 0)) < 0) LOGW("alsa %s: cannot disable resampling", dev.c_str());
    unsigned r = rate;
    if ((e = snd_pcm_hw_params_set_rate(h_, hw, r, 0)) < 0) { LOGE("alsa %s: %d Hz not supported natively: %s", dev.c_str(), rate, snd_strerror(e)); return false; }
    unsigned bufUs = latencyMs * 1000, perUs = bufUs / 4;
    snd_pcm_hw_params_set_buffer_time_near(h_, hw, &bufUs, nullptr);
    snd_pcm_hw_params_set_period_time_near(h_, hw, &perUs, nullptr);
    if ((e = snd_pcm_hw_params(h_, hw)) < 0) { LOGE("alsa %s: hw_params: %s", dev.c_str(), snd_strerror(e)); return false; }
    snd_pcm_uframes_t bs = 0, ps = 0; snd_pcm_hw_params_get_buffer_size(hw, &bs); snd_pcm_hw_params_get_period_size(hw, &ps, nullptr);
    LOGI("alsa %s %s: %s, %d Hz, buffer %lu frames (%.0f ms), period %lu", dev.c_str(), dir == Playback ? "playback" : "capture",
         snd_pcm_format_name(alsaFormat(fmt_)), rate, (unsigned long)bs, bs * 1000.0 / rate, (unsigned long)ps);
    tmp_.resize(0);
    return true;
}

bool AlsaPcm::xfer(double *buf, int frames, IoStats &st) {
    const int bps = snd_pcm_format_physical_width(alsaFormat(fmt_)) / 8;
    tmp_.resize((size_t)frames * 2 * bps);
    if (dir_ == Playback) pack(buf, frames * 2);
    int done = 0;
    while (done < frames) {
        uint8_t *p = tmp_.data() + (size_t)done * 2 * bps;
        snd_pcm_sframes_t n = dir_ == Playback ? snd_pcm_writei(h_, p, frames - done) : snd_pcm_readi(h_, p, frames - done);
        if (n >= 0) { done += n; continue; }
        if (n == -EPIPE || n == -ESTRPIPE) {
            st.xruns++; LOGW("alsa %s: %s xrun, recovering", dev_.c_str(), dir_ == Playback ? "playback under" : "capture over");
        } else st.errors++;
        if (snd_pcm_recover(h_, (int)n, 1) < 0) { LOGE("alsa %s: unrecoverable: %s", dev_.c_str(), snd_strerror((int)n)); return false; }
    }
    if (dir_ == Capture) unpack(buf, frames * 2);
    return true;
}

void AlsaPcm::pack(const double *b, int n) {
    for (int i = 0; i < n; i++) {
        double v = std::max(-1.0, std::min(1.0, b[i]));
        switch (fmt_) {
        case SND_PCM_FORMAT_S32_LE: ((int32_t *)tmp_.data())[i] = (int32_t)lrint(v * 2147483647.0); break;
        case SND_PCM_FORMAT_S24_LE: ((int32_t *)tmp_.data())[i] = (int32_t)lrint(v * 8388607.0); break;
        case SND_PCM_FORMAT_S16_LE: ((int16_t *)tmp_.data())[i] = (int16_t)lrint(v * 32767.0); break;
        default: ((float *)tmp_.data())[i] = (float)v;
        }
    }
}

void AlsaPcm::unpack(double *b, int n) {
    for (int i = 0; i < n; i++) {
        switch (fmt_) {
        case SND_PCM_FORMAT_S32_LE: b[i] = ((int32_t *)tmp_.data())[i] / 2147483648.0; break;
        case SND_PCM_FORMAT_S24_LE: { int32_t v = ((int32_t *)tmp_.data())[i] << 8; b[i] = (v >> 8) / 8388608.0; } break;
        case SND_PCM_FORMAT_S16_LE: b[i] = ((int16_t *)tmp_.data())[i] / 32768.0; break;
        default: b[i] = ((float *)tmp_.data())[i];
        }
    }
}

// ---------------------------------------------------------------- wav
bool WavSink::open(int rate) {
    if (!(f_ = fopen(path_.c_str(), "wb"))) { LOGE("wav: cannot open %s", path_.c_str()); return false; }
    rate_ = rate; header(0); return true;
}
bool WavSink::write(const double *b, int n) {
    buf_.resize((size_t)n * 2); for (int i = 0; i < 2 * n; i++) buf_[i] = (float)b[i];
    if (fwrite(buf_.data(), sizeof(float), buf_.size(), f_) != buf_.size()) { stats.errors++; return false; }
    frames_ += n; return true;
}
void WavSink::close() { if (f_) { fseek(f_, 0, SEEK_SET); header(frames_); fclose(f_); f_ = nullptr; } }

void WavSink::header(uint64_t frames) {
    uint32_t data = (uint32_t)std::min<uint64_t>(frames * 8, 0xFFFFFFF0u), riff = data + 36, fmtLen = 16, rate = rate_, br = rate_ * 8;
    uint16_t fmt = 3, ch = 2, ba = 8, bits = 32;
    fwrite("RIFF", 1, 4, f_); fwrite(&riff, 4, 1, f_); fwrite("WAVEfmt ", 1, 8, f_); fwrite(&fmtLen, 4, 1, f_);
    fwrite(&fmt, 2, 1, f_); fwrite(&ch, 2, 1, f_); fwrite(&rate, 4, 1, f_); fwrite(&br, 4, 1, f_);
    fwrite(&ba, 2, 1, f_); fwrite(&bits, 2, 1, f_); fwrite("data", 1, 4, f_); fwrite(&data, 4, 1, f_);
}
