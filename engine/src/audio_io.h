// Audio sources and sinks for ompxd. All buffers are interleaved stereo doubles in [-1, 1].
//   Sources: silence, tone (L/R sines), alsa capture
//   Sinks:   null (clock-paced), wav (float32, clock-paced or as fast as possible), alsa playback
// The interfaces and the trivial generators are inline here. AlsaPcm and WavSink are implemented in audio_io.cpp, which
// is the only file that includes <alsa/asoundlib.h>.
//
// Threads: open() runs on the main thread before the audio thread starts. read()/write()/xfer() run on the audio thread,
// once per 60 ms block, and must not allocate (the documented one-off first-call resize in AlsaPcm::xfer and
// WavSink::write aside). A paced() source or sink blocks on its hardware clock and so paces the whole engine: only one
// device may do that (the backup is read first, because a capture card must be drained every block).
// Latency: the ALSA buffer defaults to 150 ms with a quarter-buffer period because the ESI Juli@ (ICE1724) caps its
// buffer at 32768 frames = 170 ms at 192 kHz; asking for more is silently trimmed. Stats (xruns, errors) are atomics.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <time.h>
#include <vector>
#include "log.h"

struct _snd_pcm;   // ALSA's PCM handle (snd_pcm_t), forward-declared so this header needs no ALSA include

struct IoStats { std::atomic<long> xruns{0}, errors{0}; };

class Source {
public:
    virtual ~Source() {}
    virtual bool open(int rate) = 0;
    virtual bool read(double *buf, int frames) = 0;   // false = fatal error
    virtual bool paced() const { return false; }      // true if read() blocks on a hardware clock
    virtual std::string desc() const = 0;
    IoStats stats;
};

class Sink {
public:
    virtual ~Sink() {}
    virtual bool open(int rate) = 0;
    virtual bool write(const double *buf, int frames) = 0;
    virtual bool paced() const { return false; }
    virtual std::string desc() const = 0;
    virtual void close() {}
    IoStats stats;
};

// ---------------------------------------------------------------- generators
class SilenceSource : public Source {
public:
    bool open(int) override { return true; }
    bool read(double *b, int n) override { std::fill(b, b + 2 * n, 0.0); return true; }
    std::string desc() const override { return "silence"; }
};

class ToneSource : public Source {
public:
    ToneSource(double fl, double fr, double dbfs) : fl_(fl), fr_(fr), a_(pow(10.0, dbfs / 20.0)) {}
    bool open(int rate) override { rate_ = rate; return true; }
    bool read(double *b, int n) override {
        for (int i = 0; i < n; i++, n_++) {
            b[2 * i] = a_ * sin(2 * M_PI * fl_ * (double)n_ / rate_);
            b[2 * i + 1] = a_ * sin(2 * M_PI * fr_ * (double)n_ / rate_);
        }
        if (n_ > (int64_t)rate_ * 3600) n_ = 0;   // keep the phase argument small (integer Hz tones stay continuous)
        return true;
    }
    std::string desc() const override { char s[96]; snprintf(s, sizeof s, "tone L=%g Hz R=%g Hz %.1f dBFS", fl_, fr_, 20 * log10(a_)); return s; }
private:
    double fl_, fr_, a_; int rate_ = 48000; int64_t n_ = 0;
};

// ---------------------------------------------------------------- ALSA
// One PCM device, either direction, 2 channels, no resampling (the Juli@ takes S32_LE only; formats are tried S32, S24,
// S16, float). The audio thread calls xfer() once per block; it blocks on the card's clock.
class AlsaPcm {
public:
    enum Dir { Playback, Capture };
    ~AlsaPcm();
    bool open(const std::string &dev, Dir dir, int rate, int latencyMs);
    // returns false on unrecoverable error; counts xruns
    bool xfer(double *buf, int frames, IoStats &st);
private:
    void pack(const double *b, int n);
    void unpack(double *b, int n);
    _snd_pcm *h_ = nullptr; int fmt_ = -1 /* an snd_pcm_format_t; -1 = unknown */; Dir dir_ = Playback;
    std::string dev_; std::vector<uint8_t> tmp_;
};

class AlsaSource : public Source {
public:
    AlsaSource(std::string dev, int lat) : dev_(dev), lat_(lat) {}
    bool open(int rate) override { return pcm_.open(dev_, AlsaPcm::Capture, rate, lat_); }
    bool read(double *b, int n) override { return pcm_.xfer(b, n, stats); }
    bool paced() const override { return true; }
    std::string desc() const override { return "alsa:" + dev_; }
private:
    std::string dev_; int lat_; AlsaPcm pcm_;
};

class AlsaSink : public Sink {
public:
    AlsaSink(std::string dev, int lat) : dev_(dev), lat_(lat) {}
    bool open(int rate) override { return pcm_.open(dev_, AlsaPcm::Playback, rate, lat_); }
    bool write(const double *b, int n) override { return pcm_.xfer(const_cast<double *>(b), n, stats); }
    bool paced() const override { return true; }
    std::string desc() const override { return "alsa:" + dev_; }
private:
    std::string dev_; int lat_; AlsaPcm pcm_;
};

// ---------------------------------------------------------------- null / wav
class NullSink : public Sink {
public:
    bool open(int) override { return true; }
    bool write(const double *, int) override { return true; }
    std::string desc() const override { return "null"; }
};

class WavSink : public Sink {   // float32 stereo; header patched on close
public:
    explicit WavSink(std::string path) : path_(path) {}
    ~WavSink() { close(); }
    bool open(int rate) override;
    bool write(const double *b, int n) override;
    void close() override;
    std::string desc() const override { return "wav:" + path_; }
private:
    void header(uint64_t frames);
    std::string path_; FILE *f_ = nullptr; int rate_ = 0; uint64_t frames_ = 0; std::vector<float> buf_;
};
