// testtone_test.cpp: checks the calibration tone generator without any hardware.
// Build/run: g++ -std=c++14 -O2 -fPIC -Isrc $(pkg-config --cflags Qt5Core) tests/testtone_test.cpp -o /tmp/testtone_test $(pkg-config --libs Qt5Core) && /tmp/testtone_test
// Prints PASS/FAIL per check; exit code 1 if any fails.
#include "testtone.h"
#include <complex>
#include <cstdio>
#include <vector>
static int fails = 0;
static void check(bool ok, const char *what, double v = 0) { printf("  %s  %s", ok ? "PASS" : "FAIL", what); if (v != 0) printf(" (%.4g)", v); printf("\n"); if (!ok) fails++; }

// single-bin DFT magnitude (amplitude of a sine at hz) over n samples of channel `ch` of interleaved x
static double amp(const std::vector<double> &x, int ch, double hz, int rate, int from, int n) {
    std::complex<double> s = 0;
    for (int i = 0; i < n; i++) s += x[2 * (from + i) + ch] * std::polar(1.0, -2 * M_PI * hz * i / rate);
    return 2 * std::abs(s) / n;
}
int main() {
    const int rate = 192000, N = 1920; const double blockS = N / (double)rate;
    auto runBlocks = [&](TestTone &t, int blocks, bool composite, std::vector<double> &x, double program) {
        x.assign((size_t)blocks * N * 2, program);
        for (int b = 0; b < blocks; b++) {
            t.beginBlock();
            if (composite) t.applyComposite(&x[(size_t)b * N * 2], N, true); else t.applyAudio(&x[(size_t)b * N * 2], N, 1.645);
        }
    };
    std::vector<double> x;

    printf("composite sine at the first Bessel null of 75 kHz (31.185 kHz), 100 %% of full scale\n");
    { TestTone t(rate, blockS); check(t.start("composite", "sine", 31185, 100, "both", 10, 900) == "", "starts");
      runBlocks(t, 40, true, x, 0.0);   // 0.4 s, program (composite) = 0
      const int from = 20 * N, n = 10 * N;
      check(std::fabs(amp(x, 0, 31185, rate, from, n) - 1.0) < 0.02, "amplitude is 1.0 of full scale", amp(x, 0, 31185, rate, from, n));
      check(amp(x, 0, 19000, rate, from, n) < 0.01 && amp(x, 0, 57000, rate, from, n) < 0.01, "no pilot, no RDS: only the tone");
      check(std::fabs(x[2 * (from + 5) + 1] - x[2 * (from + 5)]) < 1e-12, "right channel carries the composite too (right_channel=mpx)"); }

    printf("fades: no click on start, no click on stop\n");
    { TestTone t(rate, blockS); t.start("composite", "sine", 1000, 100, "both", 10, 900); runBlocks(t, 10, true, x, 0.0);
      double maxStep = 0; for (size_t i = 1; i < x.size() / 2; i++) maxStep = std::max(maxStep, std::fabs(x[2 * i] - x[2 * (i - 1)]));
      check(maxStep < 2 * M_PI * 1000 / rate * 1.05, "largest sample step is the sine's own (no jump)", maxStep);
      t.stop(); std::vector<double> y; runBlocks(t, 8, true, y, 0.0);
      double last = 0; for (size_t i = 0; i < 2 * (size_t)N; i++) last = std::max(last, std::fabs(y[2 * (7 * N) + i % (2 * N)]));
      check(last < 1e-9, "silent again after the fade (programme restored)", last); }

    printf("audio tone: left only, level scale, programme replaced\n");
    { TestTone t(rate, blockS); t.start("audio", "sine", 1000, 50, "left", 10, 900); runBlocks(t, 40, false, x, 0.3);
      const int from = 20 * N, n = 10 * N;
      check(std::fabs(amp(x, 0, 1000, rate, from, n) - 0.5 * 1.645) < 0.02, "left = 50 % of 100 % audio modulation", amp(x, 0, 1000, rate, from, n));
      check(amp(x, 1, 1000, rate, from, n) < 0.01 && std::fabs(x[2 * (from + 3) + 1]) < 1e-9, "right channel is silent (programme faded out)"); }

    printf("square wave is band-limited: odd harmonics only, amplitude 4/pi\n");
    { TestTone t(rate, blockS); t.start("composite", "square", 1000, 100, "both", 10, 900); runBlocks(t, 40, true, x, 0.0);
      const int from = 20 * N, n = 10 * N;
      check(std::fabs(amp(x, 0, 1000, rate, from, n) - 4 / M_PI) < 0.03, "fundamental 4/pi", amp(x, 0, 1000, rate, from, n));
      check(std::fabs(amp(x, 0, 3000, rate, from, n) - 4 / (3 * M_PI)) < 0.03, "3rd harmonic 4/(3 pi)", amp(x, 0, 3000, rate, from, n));
      check(amp(x, 0, 2000, rate, from, n) < 0.01 && amp(x, 0, 4000, rate, from, n) < 0.01, "no even harmonics"); }

    printf("duration: stops by itself\n");
    { TestTone t(rate, blockS); t.start("composite", "sine", 1000, 100, "both", 0.5, 900);
      runBlocks(t, 80, true, x, 0.0);     // 0.8 s of blocks
      check(!t.status()["active"].toBool(), "inactive after 0.5 s"); }

    printf("limits and changes while running\n");
    { TestTone t(rate, blockS);
      check(t.start("audio", "sine", 16000, 50, "both", 10, 900) != "", "audio above 15 kHz refused");
      check(t.start("composite", "sine", 95000, 50, "both", 10, 900) != "", "composite above 0.47 x rate refused");
      check(t.start("composite", "sine", 1000, 101, "both", 10, 900) != "", "level above 100 % refused");
      check(t.start("composite", "sine", 1000, 50, "both", 1000, 900) != "", "longer than the maximum refused");
      check(t.start("composite", "triangle", 1000, 50, "both", 10, 900) != "", "unknown wave refused");
      t.start("composite", "sine", 1000, 100, "both", 10, 900); runBlocks(t, 20, true, x, 0.0);
      t.start("composite", "sine", 31185, 100, "both", 10, 900); runBlocks(t, 40, true, x, 0.0);
      check(std::fabs(amp(x, 0, 31185, rate, 30 * N, 10 * N) - 1.0) < 0.02, "frequency changed on the fly"); }

    printf("two-tone: SMPTE 60 Hz + 7 kHz at 4:1, peak = level\n");
    { TestTone t(rate, blockS); check(t.start("audio", "twotone", 60, 50, "both", 10, 900, 7000, 0.25) == "", "starts (ratio 0.25 = 4:1)");
      runBlocks(t, 60, false, x, 0.0);
      const int from = 30 * N, n = 20 * N;
      const double a60 = amp(x, 0, 60, rate, from, n), a7k = amp(x, 0, 7000, rate, from, n);
      check(std::fabs(a60 / a7k - 4.0) < 0.15, "amplitude ratio 4:1", a60 / a7k);
      double pk = 0; for (int i = from; i < from + n; i++) pk = std::max(pk, std::fabs(x[2 * i]));
      check(pk <= 0.5 * 1.645 * 1.01, "peak never exceeds the level (50 % of 100 % audio)", pk);
      check(t.start("audio", "twotone", 60, 50, "both", 10, 900, 60, 1) != "", "identical frequencies refused");
      check(t.start("audio", "twotone", 60, 50, "both", 10, 900, 7000, 50) != "", "absurd ratio refused"); }

    printf("sweep: logarithmic 1 kHz to 10 kHz in 1 s, repeating\n");
    { TestTone t(rate, blockS); check(t.start("composite", "sweep", 1000, 50, "both", 30, 900, 10000, 1, 1) == "", "starts");
      runBlocks(t, 130, true, x, 0.0);                                   // 1.3 s; the fade-in is the first 50 ms
      auto freqAt = [&](double sec) {                                    // zero crossings in a 20 ms window
          const int a = (int)(sec * rate), len = (int)(0.02 * rate); int zc = 0;
          for (int i = a + 1; i < a + len; i++) if (x[2 * (i - 1)] < 0 && x[2 * i] >= 0) zc++;
          return zc / 0.02; };
      const double f1 = freqAt(0.2), f2 = freqAt(0.5), f3 = freqAt(0.9);
      check(std::fabs(f1 / (1000 * std::pow(10, 0.2)) - 1) < 0.1, "at 0.2 s about 1.58 kHz", f1);
      check(std::fabs(f2 / (1000 * std::pow(10, 0.5)) - 1) < 0.1, "at 0.5 s about 3.16 kHz", f2);
      check(std::fabs(f3 / (1000 * std::pow(10, 0.9)) - 1) < 0.1, "at 0.9 s about 7.94 kHz", f3);
      const double again = freqAt(1.15); check(again > 1000 && again < 3000, "after 1 s it starts over from the low end", again);
      check(t.start("audio", "sweep", 20, 10, "both", 30, 900, 16000, 1, 10) != "", "audio sweep above 15 kHz refused");
      check(t.status()["cur_hz"].toDouble() > 0, "status reports the current frequency"); }
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
