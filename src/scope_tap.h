// scope_tap.h: a read-only tap on the outgoing composite, for the web UI's scope and FFT.
// Threads: push() is called by the audio thread only; latest() by the main thread (the web server).
// The audio thread never waits for the reader: it stores into a ring and moves one counter. No allocation, no lock.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

class ScopeTap {
public:
    static constexpr size_t SIZE = 1u << 16;
    static constexpr size_t ENV = 1u << 15;         // envelope steps kept: 32768 x 1 ms = 32 s        // 65536 samples = 341 ms at 192 kHz; a power of two for the mask

    // Audio thread: store the left channel (the composite) of `frames` interleaved stereo frames.
    void push(const double *interleaved, int frames) {
        const uint64_t w = wr_.load(std::memory_order_relaxed);
        for (int i = 0; i < frames; i++) {
            const float v = (float)interleaved[2 * i];
            buf_[(w + (uint64_t)i) & (SIZE - 1)].store(v, std::memory_order_relaxed);
            if (v < curMin_) curMin_ = v;
            if (v > curMax_) curMax_ = v;
            if (++curCount_ >= kStepFrames) {
                const uint64_t e = ew_.load(std::memory_order_relaxed);
                emin_[e & (ENV - 1)].store(curMin_, std::memory_order_relaxed); emax_[e & (ENV - 1)].store(curMax_, std::memory_order_relaxed);
                ew_.store(e + 1, std::memory_order_release);
                curMin_ = 1e9f; curMax_ = -1e9f; curCount_ = 0;
            }
        }
        wr_.store(w + (uint64_t)frames, std::memory_order_release);
    }

    // Audio thread (same call as above): the left channel is also reduced to a min/max pair per stepFrames_ frames
    // (1 ms at 192 kHz) and kept for 32 s, so the web scope can show 5 to 15 seconds as a peak envelope.
    // Main thread: envelope(steps, mn, mx) copies the newest `steps` pairs (steps <= ENV / 2), oldest first.
    bool envelope(int steps, float *mn, float *mx) const {
        if (steps <= 0 || (size_t)steps > ENV / 2) return false;
        const uint64_t w = ew_.load(std::memory_order_acquire);
        if (w < (uint64_t)steps) return false;
        const uint64_t from = w - (uint64_t)steps;
        for (int i = 0; i < steps; i++) { const size_t k = (size_t)((from + (uint64_t)i) & (ENV - 1)); mn[i] = emin_[k].load(std::memory_order_relaxed); mx[i] = emax_[k].load(std::memory_order_relaxed); }
        return ew_.load(std::memory_order_acquire) - from <= ENV;
    }

    // Main thread: copy the newest n samples (n <= SIZE / 2), oldest first. false = not enough audio yet, or the audio
    // thread overwrote part of the copy meanwhile (skip this frame; the next one is fine).
    bool latest(float *dst, int n) const {
        if (n <= 0 || (size_t)n > SIZE / 2) return false;
        const uint64_t w = wr_.load(std::memory_order_acquire);
        if (w < (uint64_t)n) return false;
        const uint64_t from = w - (uint64_t)n;
        for (int i = 0; i < n; i++) dst[i] = buf_[(from + (uint64_t)i) & (SIZE - 1)].load(std::memory_order_relaxed);
        return wr_.load(std::memory_order_acquire) - from <= SIZE;   // no copied sample has been overwritten
    }

    static constexpr int kStepFrames = 192;          // one envelope step = 1 ms at 192 kHz

private:
    float curMin_ = 1e9f, curMax_ = -1e9f; int curCount_ = 0;     // audio thread only
    std::atomic<uint64_t> ew_{0};                    // envelope steps written
    std::atomic<float> emin_[ENV]{}, emax_[ENV]{};
    std::atomic<uint64_t> wr_{0};                    // samples written so far
    std::atomic<float> buf_[SIZE]{};
};
