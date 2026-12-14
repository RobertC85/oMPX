// Network stream input (Icecast/Shoutcast/HTTP(S), any container/codec FFmpeg decodes: Ogg FLAC, MP3, AAC, Opus...).
// A decoder thread connects, decodes, resamples to 192 kHz stereo and fills a ring buffer; it reconnects with
// back-off after any error. The audio thread pulls blocks without ever blocking.
// Files mode (settings.playlist set): the same decoder plays local or NAS files one after another into the same
// buffer, so a file change is seamless. It reads only as fast as the audio is used (the buffer is kept at its
// target), skips files it can't play, and while paused (the backup is off air) it keeps its place.
// Because the stream arrives at the sender's clock and leaves at the sound card's clock, the resampler is
// nudged (at most ±0.2 %) to hold the buffer at its target fill.
//
// Threads: start()/stop() and the status accessors from the main thread; read() from the audio thread (it never
// blocks, but takes the ring mutex rb_ for a short copy: the ring is mutex-guarded, not lock-free, and the decoder's
// push() shares that lock; see stream_input.cpp); the decoder thread owns everything FFmpeg. rate_ is 192000 for
// the main program and 48000 for SCA/DSCA services. Units: ring and fill in frames, bufferMs in ms, *S in seconds.
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "version.h"

struct StreamSettings {
    std::string url;
    int bufferMs = 3000;          // target buffer (prebuffer before playing, and drift-control set point)
    int timeoutS = 8;             // connect/read timeout
    int reconnectMinS = 2, reconnectMaxS = 30;
    std::string userAgent = "oMPX/" OMPX_VERSION;   // callers set it too; this keeps a bare StreamSettings truthful
    std::string tag = "stream";           // log prefix
    class Playlist *playlist = nullptr;   // files mode: play these files (url unused); not owned
};

class StreamInput {
public:
    enum State { Idle = 0, Connecting, Buffering, Playing, Error };
    static const char *stateName(int s) { static const char *n[] = {"idle", "connecting", "buffering", "playing", "error"}; return n[s]; }

    explicit StreamInput(int rate) : rate_(rate) {}
    ~StreamInput() { stop(); }
    void start(const StreamSettings &s);
    void stop();
    // Non-blocking. Fills `frames` stereo frames (zeros where none) and returns how many were real audio.
    // A short read while Playing is an underrun: the input goes back to Buffering.
    int read(double *out, int frames);
    // Paused: read() returns silence without using any audio, so playback resumes where it stopped. Files mode.
    void setPaused(bool p) { paused_ = p; }
    bool paused() const { return paused_; }
    // files mode: the file being played and its serial (+1 per new file). Both follow the play position, not the
    // decoder, which reads a few seconds ahead; in files mode title() is that file's title too.
    std::string item();
    long itemSerial();

    // Playing = audio is being delivered (possibly from the buffer while reconnecting); otherwise the connection state
    State state() const { return out_ ? Playing : (State)state_.load(); }
    State connectionState() const { return (State)state_.load(); }
    double fillSeconds() const { return fill_.load() / (double)rate_; }
    long reconnects() const { return reconnects_; }
    long underruns() const { return underruns_; }
    long overruns() const { return overruns_; }
    double decodedSeconds() const { return pushed_.load() / (double)rate_; }   // total audio produced since start
    std::string info();            // codec / rate / channels / bitrate of the current connection
    std::string lastError();
    std::string title();           // latest stream metadata title (ICY StreamTitle or Ogg/Vorbis comments)
    long titleSerial() const { return titleSerial_; }   // increments when title() changes

private:
    void run();
    bool session(const std::string &url);   // one connect/decode session (one file in files mode); true = audio decoded
    // session() steps, in this order. Av holds one session's FFmpeg handles and state (defined in stream_input.cpp).
    struct Av;
    bool openInput(const std::string &url, Av &av);
    bool findAudioStream(Av &av);
    void markFileStart(Av &av, const std::string &url);
    void decodeLoop(Av &av);
    void handleMetadata(Av &av);
    bool setupResampler(Av &av);
    bool resampleAndPush(Av &av);
    void applyDriftControl(Av &av, int maxOut);
    void throttleFilesMode();
    void runFiles();               // decoder thread, files mode
    void push(const float *s, int frames);
    void setInfo(const std::string &i) { std::lock_guard<std::mutex> g(meta_); info_ = i; }
    void setError(const std::string &e) { std::lock_guard<std::mutex> g(meta_); err_ = e; }
    void setTitle(const std::string &t);

    const int rate_;
    StreamSettings s_;
    std::thread th_;
    std::atomic<bool> quit_{false};
    std::atomic<int> state_{Idle};      // connection: Idle / Connecting / Buffering (= connected) / Error
    std::atomic<bool> out_{false};      // consumer side: buffer reached target and is being played
    std::atomic<bool> paused_{false};
    std::mutex wait_; std::condition_variable cv_;

    // ring buffer of interleaved stereo float at rate_
    std::mutex rb_; std::vector<float> ring_; size_t head_ = 0, tail_ = 0; std::atomic<long> fill_{0};
    std::atomic<long> pushed_{0}, reconnects_{0}, underruns_{0}, overruns_{0}, titleSerial_{0}, itemSerial_{0};
    std::mutex meta_; std::string info_, err_, title_;
    // files mode: where each file's audio starts in the buffer (frames pushed so far), to report the file on air
    struct Mark { long at; std::string item, title; };
    std::deque<Mark> marks_; std::atomic<long> consumed_{0};
    void advanceMarks();   // meta_ held
    std::atomic<double> lastIo_{0};
    const struct AVInputFormat *lastFmt_ = nullptr;   // container found on the last good connection (decoder thread only)
};
