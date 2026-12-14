// feedgate_test.cpp: checks the feed stop/resume gate without hardware.
// Build/run: g++ -std=c++14 -O2 -fPIC -Isrc $(pkg-config --cflags Qt5Core) tests/feedgate_test.cpp -o /tmp/feedgate_test $(pkg-config --libs Qt5Core) && /tmp/feedgate_test
#include "feedgate.h"
#include <cmath>
#include <cstdio>
#include <vector>
static int fails = 0;
static void check(bool ok, const char *what, double v = 0) { printf("  %s  %s", ok ? "PASS" : "FAIL", what); if (v != 0) printf(" (%.4g)", v); printf("\n"); if (!ok) fails++; }
int main() {
    const int rate = 192000, N = 11520;
    FeedGate g(rate, 2);
    std::vector<double> x(2 * N), all;
    auto block = [&](int blocks) { all.clear(); for (int b = 0; b < blocks; b++) { for (int i = 0; i < N; i++) x[2*i] = x[2*i+1] = 0.8 * sin(2 * M_PI * 1000 * (b * N + i) / rate); g.apply(x.data(), N); all.insert(all.end(), x.begin(), x.end()); } };
    auto maxAbs = [&](int ch, size_t fromFrame, size_t toFrame) { double m = 0; for (size_t i = fromFrame; i < toFrame; i++) m = std::max(m, std::fabs(all[2 * i + ch])); return m; };

    block(2); check(maxAbs(0, 0, 2 * N) > 0.79 && maxAbs(1, 0, 2 * N) > 0.79, "both outputs live: signal untouched");
    bool was = true; check(g.setRunning(0, false, &was) && was, "stop the main output"); 
    block(2);
    check(maxAbs(0, N, 2 * N) == 0.0, "main output is silent after the fade");
    check(maxAbs(1, 0, 2 * N) > 0.79, "second output keeps running: stopping one never stops the other");
    // fade: the first 50 ms ramp down, no jump
    double maxStep = 0; for (size_t i = 1; i < 2 * (size_t)N; i++) maxStep = std::max(maxStep, std::fabs(all[2 * i] - all[2 * (i - 1)]));
    check(maxStep < 0.8 * 2 * M_PI * 1000 / rate * 1.05 + 1e-3, "fade-out has no click (largest sample step is the sine's own)", maxStep);
    check(!g.running(0) && g.running(1) && g.anyStopped(), "state: main stopped, second running");
    g.setRunning(0, true); block(2);
    check(maxAbs(0, N, 2 * N) > 0.79, "resume: main is back at full level");
    maxStep = 0; for (size_t i = 1; i < 2 * (size_t)N; i++) maxStep = std::max(maxStep, std::fabs(all[2 * i] - all[2 * (i - 1)]));
    check(maxStep < 0.8 * 2 * M_PI * 1000 / rate * 1.05 + 1e-3, "fade-in has no click", maxStep);
    check(!g.setRunning(2, false) && !g.setRunning(-1, false), "unknown outputs are refused");
    FeedGate one(rate, 1); check(one.outputs() == 1 && !one.setRunning(1, false), "a single-output system has no second output");
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
