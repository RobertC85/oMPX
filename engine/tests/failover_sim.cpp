// failover_sim.cpp: deterministic test of the failover/failback controller (src/failover.h)
// Checks:   a 130 s scenario, 11 checks, no clicks on planned switches; exit 0 = all ok
// Needs:    g++ only
// Runs on:  both                           Goes on air: no
// Usage:    g++ -O2 -std=c++14 -Isrc tests/failover_sim.cpp -o /tmp/failover_sim && /tmp/failover_sim
//
// No audio devices, no network, no real time, so it gives the same answer on any machine, including the slow emulated VM.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include "failover.h"

struct Ev { double t; std::string ev, why; };

int main() {
    const int RATE = 192000, N = 11520; const double blk = (double)N / RATE;   // 60 ms blocks
    FailoverSettings s; s.failbackDelayS = 10; s.crossfadeMs = 200; s.silenceDbfs = -50; s.silenceTimeoutS = 5;
    std::vector<Ev> evs; double t = 0;
    Failover fo(s, RATE, [&](const std::string &e, const std::string &, const std::string &, const std::string &w) { evs.push_back({t, e, w}); });
    std::vector<double> p(2 * N), b(2 * N), out(2 * N);
    long n = 0; int fails = 0;
    double lastL = 0, maxStep = 0; int prevSt = 0;   // maxStep: output must never jump (crossfade): max sample-to-sample step
    // scenario (seconds): primary audio 0-3 absent (connecting), 3-20 tone, 20-30 absent (dropped),
    // 30-33 flapping (1 s on / 0.5 s off), 33-50 tone, 50-60 silence, 60-80 tone, 80-80.12 one 120 ms glitch, 80-100 tone
    auto state = [](double t) -> int {   // 0 none, 1 tone, 2 silence
        if (t < 3) return 0; if (t < 20) return 1; if (t < 30) return 0;
        if (t < 33) return fmod(t - 30, 1.5) < 1.0 ? 1 : 0;
        if (t < 50) return 1; if (t < 60) return 2; if (t < 80) return 1; if (t < 80.12) return 0; if (t < 100) return 1; if (t < 100.12) return 0; return 1; };
    // 100.12-115 s: audio present but the stream buffer is draining (bufOk false) -> must NOT fail back; ok again from 115 s
    auto bufOk = [](double t) { return !(t >= 100.12 && t < 115); };
    std::string tl;
    for (; t < 130; t += blk) {
        int st = state(t), got = st ? N : 0;
        for (int i = 0; i < N; i++, n++) {
            double pv = st == 1 ? 0.25 * sin(2 * M_PI * 1000 * n / RATE) : st == 2 ? 1e-4 * sin(2 * M_PI * 50 * n / RATE) : 0;
            p[2 * i] = p[2 * i + 1] = pv;
            b[2 * i] = 0.25 * sin(2 * M_PI * 400 * n / RATE); b[2 * i + 1] = 0.25 * sin(2 * M_PI * 600 * n / RATE);
        }
        fo.process(p.data(), got, b.data(), out.data(), N, st != 0, bufOk(t));
        // click check only where both sources have audio: when the stream itself cuts off, the cut is in the source
        for (int i = 0; i < N; i++) { if (st && prevSt) maxStep = std::max(maxStep, fabs(out[2 * i] - lastL)); lastL = out[2 * i]; }
        prevSt = st;
        if (fmod(t, 1.0) < blk) tl += fo.active() == Failover::Primary ? 'P' : 'B';
    }
    printf("timeline (1 char = 1 s, P/B = active source at each second):\n");
    for (size_t k = 0; k < tl.size(); k += 50) printf("  %4zu  %s\n", k, tl.substr(k, 50).c_str());
    printf("events:\n"); for (auto &e : evs) printf("  t=%6.2f  %-8s %s\n", e.t, e.ev.c_str(), e.why.c_str());

    // expectations
    auto expect = [&](bool ok, const char *what) { printf("  [%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; };
    auto near = [&](size_t i, const char *ev, double t0, double t1) {   // +/- one 60 ms block of quantisation
        return i < evs.size() && evs[i].ev == ev && evs[i].t >= t0 - blk && evs[i].t <= t1 + blk; };
    printf("checks:\n");
    expect(near(0, "failback", 3.0, 3.1), "start-up: switch to primary as soon as it has audio (no failback delay)");
    expect(near(1, "failover", 20.0, 20.1), "primary drop at 20 s: failover within one block");
    expect(near(2, "failback", 43.0, 43.2), "failback 10 s after the primary is stable again (flapping 30-33 s does not count)");
    expect(near(3, "failover", 55.0, 55.1), "primary silent from 50 s: failover after the 5 s silence timeout");
    expect(near(4, "failback", 70.0, 70.2), "tone back at 60 s: failback after 10 s");
    expect(near(5, "failover", 80.0, 80.1), "120 ms glitch at 80 s: failover at once");
    expect(near(6, "failback", 90.0, 90.2), "and failback 10 s later");
    expect(near(7, "failover", 100.0, 100.1), "glitch at 100 s: failover");
    expect(near(8, "failback", 125.0, 125.2), "draining buffer 100-115 s does not count: failback only 10 s after buffer is ok (125 s)");
    expect(evs.size() == 9, "exactly 9 switches");
    expect(maxStep < 0.02, "no clicks: largest sample step at the output < 0.02 (crossfades work)");
    printf("RESULT: %s (max output step %.4f)\n", fails ? "FAIL" : "PASS", maxStep);
    return fails ? 1 : 0;
}
