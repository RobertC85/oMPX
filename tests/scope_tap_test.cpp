// scope_tap_test.cpp: checks the scope's ring buffer and 1 ms min/max envelope without hardware.
// Build/run: g++ -std=c++14 -O2 -Isrc tests/scope_tap_test.cpp -o /tmp/scope_tap_test -lpthread && /tmp/scope_tap_test
#include "scope_tap.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>
static int fails = 0;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }
int main() {
    static ScopeTap tap;
    // known signal: step k (192 frames) holds the values k, k+0.5, then 0.25 ... so min = -k/1000, max = k/1000 (scaled to stay in range)
    std::vector<double> b(2 * 1920);
    for (int blk = 0; blk < 100; blk++) {                      // 100 blocks of 10 ms = 1000 steps
        for (int i = 0; i < 1920; i++) {
            const int step = blk * 10 + i / 192; const double a = step / 1000.0;
            b[2 * i] = (i % 192 == 0) ? -a : (i % 192 == 1) ? a : 0.0; b[2 * i + 1] = 99;     // right channel must be ignored
        }
        tap.push(b.data(), 1920);
    }
    std::vector<float> mn(1000), mx(1000);
    check(tap.envelope(1000, mn.data(), mx.data()), "envelope of 1000 steps is available");
    bool ok = true; for (int k = 0; k < 1000; k++) { const float a = k / 1000.0f; if (std::fabs(mn[k] + a) > 1e-6 || std::fabs(mx[k] - a) > 1e-6) ok = false; }
    check(ok, "every 1 ms step has the right min and max, oldest first, left channel only");
    check(tap.envelope(10, mn.data(), mx.data()) && std::fabs(mx[9] - 0.999f) < 1e-6, "the newest steps are at the end");
    check(!tap.envelope(20000, mn.data(), mx.data()), "more than half the history is refused");
    std::vector<float> d(4096); check(tap.latest(d.data(), 4096), "raw samples still work");

    // fast writer against a reader: a copy overwritten meanwhile is refused, never garbled
    static ScopeTap t2; std::atomic<bool> stop{false};
    std::thread w([&] { std::vector<double> x(2 * 1920); long n = 0; while (!stop) { for (int i = 0; i < 1920; i++) x[2 * i] = ((n + i) / 192 % 100) / 100.0; t2.push(x.data(), 1920); n += 1920; std::this_thread::sleep_for(std::chrono::microseconds(500)); } });
    while (!t2.envelope(100, mn.data(), mx.data())) {}
    long good = 0, torn = 0;
    for (int it = 0; it < 100000; it++) {
        if (!t2.envelope(100, mn.data(), mx.data())) continue;
        bool seq = true; for (int i = 1; i < 100; i++) if (std::fabs(mx[i] - std::fmod(mx[i - 1] + 0.01f, 1.0f)) > 1e-4 && std::fabs(mx[i] - (mx[i - 1] + 0.01f)) > 1e-4) seq = false;
        (seq ? good : torn)++;
    }
    stop = true; w.join();
    printf("  reads: %ld good, %ld torn\n", good, torn); check(torn == 0 && good > 1000, "no garbled envelope under a writer 20x faster than real time");
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
