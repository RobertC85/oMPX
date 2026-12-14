// Composite test signals for setting up a transmitter (ompxd --siggen). Writes straight to [output], without the
// encoder, the processing chain or any input, and takes one command per line on stdin:
//   off                 nothing (an unmodulated carrier)
//   pilot               the 19 kHz pilot alone
//   mono PCT            1 kHz in both channels at PCT % of full scale, plus the pilot
//   left PCT / right PCT  1 kHz in one channel only (stereo separation), plus the pilot
//   tone HZ PCT         one sine at HZ (up to 95 kHz) at PCT %, no pilot
//   gain DB             output trim, -60..0 dB (as [output] gain_db)
//   pilotlevel PCT      the pilot's level for all signals with a pilot, 0..15 % (starts at [mpx] pilot_level;
//                       8..10 % is the usual range)
//   status              print the current signal and the output's xruns
//   quit                stop (also end of input, Ctrl-C or SIGTERM)
// 100 % = digital full scale at gain 0 dB, the level ompxd's composite peaks at. Each change fades over one 60 ms
// block, so no step splatters. The signal is exact: 1 kHz and the pilot repeat every 192000 samples, and the 38 kHz
// stereo carrier is the pilot's second harmonic (as in the encoder). Answers go to stdout, one line each.
// Threads: run() is the generator loop (paced by the output sink, like the audio thread; `static` state below is
// safe only because main.cpp is the single translation unit that includes this header); a small thread reads stdin
// commands. It goes on air through [output] when that is ALSA, so only run it when the user asks.
#pragma once
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include "audio_io.h"
#include "config.h"

namespace siggen {

struct Sig {
    enum Kind { Off, Pilot, Mono, Left, Right, Tone } kind = Off;
    double pct = 0, hz = 1000, gainDb = 0, pilot = 0.09;   // pilot: fraction of full scale
    bool operator!=(const Sig &o) const { return kind != o.kind || pct != o.pct || hz != o.hz || gainDb != o.gainDb || pilot != o.pilot; }
};

static volatile sig_atomic_t g_stop = 0;
static void onStop(int) { g_stop = 1; }

inline std::string describe(const Sig &s) {
    char b[200]; const double pilot = s.pilot; const double g = pow(10.0, s.gainDb / 20);
    const double pk = s.kind == Sig::Off ? 0 : s.kind == Sig::Pilot ? pilot : s.kind == Sig::Tone ? s.pct / 100 : s.pct / 100 + pilot;
    const char *name[] = {"off (unmodulated carrier)", "pilot alone", "1 kHz mono + pilot", "1 kHz left only + pilot", "1 kHz right only + pilot", "tone"};
    if (s.kind == Sig::Off) snprintf(b, sizeof b, "%s, gain %.1f dB", name[0], s.gainDb);
    else if (s.kind == Sig::Pilot) snprintf(b, sizeof b, "%s %.1f %%, gain %.1f dB, card peak %.1f %% of full scale (%.1f dBFS)",
                                       name[1], pilot * 100, s.gainDb, pk * g * 100, 20 * log10(pk * g));
    else if (s.kind == Sig::Tone) snprintf(b, sizeof b, "tone %g Hz %.1f %%, gain %.1f dB, card peak %.1f %% of full scale (%.1f dBFS)",
                                      s.hz, s.pct, s.gainDb, pk * g * 100, 20 * log10(pk * g));
    else snprintf(b, sizeof b, "%s: audio %.1f %% + pilot %.1f %% = %.1f %% total, gain %.1f dB, card peak %.1f %% of full scale (%.1f dBFS)",
                  name[s.kind], s.pct, pilot * 100, pk * 100, s.gainDb, pk * g * 100, 20 * log10(pk * g));
    return b;
}

// one block of signal s into out (stereo), starting at sample n
inline void render(const Sig &s, long n0, int frames, int rate, double *mono) {
    const double g = pow(10.0, s.gainDb / 20), a = s.pct / 100, pilot = s.pilot;
    for (int i = 0; i < frames; i++) {
        const long n = (n0 + i) % rate;   // 1 kHz and 19 kHz both repeat exactly every second at 192 kHz
        const double t = (double)n / rate, p = sin(2 * M_PI * 19000 * t), au = sin(2 * M_PI * 1000 * t);
        double v = 0;
        switch (s.kind) {
        case Sig::Off: break;
        case Sig::Pilot: v = pilot * p; break;
        case Sig::Mono: v = a * au + pilot * p; break;
        // L only: (L+R)/2 + (L-R)/2 x 38 kHz carrier, with the carrier = the pilot's second harmonic (sin 2x, as JMPX)
        case Sig::Left: v = a * au * 0.5 * (1 + sin(2 * M_PI * 38000 * t)) + pilot * p; break;
        case Sig::Right: v = a * au * 0.5 * (1 - sin(2 * M_PI * 38000 * t)) + pilot * p; break;
        case Sig::Tone: v = a * sin(2 * M_PI * fmod(s.hz * (double)(n0 + i), rate) / rate); break;
        }
        mono[i] = g * v;
    }
}

inline bool parse1(const std::string &line, Sig &s, std::string &err);
// parse one command into s; refuses a signal whose audio + pilot would go above full scale (100 %)
inline bool parse(const std::string &line, Sig &s, std::string &err) {
    Sig t = s;
    if (!parse1(line, t, err)) return false;
    if ((t.kind == Sig::Mono || t.kind == Sig::Left || t.kind == Sig::Right) && t.pct / 100 + t.pilot > 1.0 + 1e-9) {
        char b[120]; snprintf(b, sizeof b, "audio %.1f %% + pilot %.1f %% would be above 100 %%", t.pct, t.pilot * 100); err = b; return false;
    }
    s = t; return true;
}
inline bool parse1(const std::string &line, Sig &s, std::string &err) {
    char cmd[32] = {0}; double x = 0, y = 0;
    int k = sscanf(line.c_str(), "%31s %lf %lf", cmd, &x, &y);
    if (k < 1) { err = ""; return false; }
    std::string c = cmd;
    auto pct = [&](double v) { if (v < 0 || v > 100) { err = "PCT must be 0..100"; return false; } return true; };
    if (c == "off") { s.kind = Sig::Off; return true; }
    if (c == "pilot") { s.kind = Sig::Pilot; return true; }
    if (c == "mono" || c == "left" || c == "right") {
        if (k < 2) { err = c + " needs PCT"; return false; }
        if (!pct(x)) return false;
        s.kind = c == "mono" ? Sig::Mono : c == "left" ? Sig::Left : Sig::Right; s.pct = x; return true;
    }
    if (c == "tone") {
        if (k < 3) { err = "tone needs HZ PCT"; return false; }
        if (x < 10 || x > 95000) { err = "HZ must be 10..95000"; return false; }
        if (!pct(y)) return false;
        s.kind = Sig::Tone; s.hz = x; s.pct = y; return true;
    }
    if (c == "pilotlevel") {
        if (k < 2 || x < 0 || x > 15) { err = "pilotlevel needs PCT, 0..15"; return false; }
        s.pilot = x / 100; return true;
    }
    if (c == "gain") {
        if (k < 2 || x < -60 || x > 0) { err = "gain needs DB, -60..0"; return false; }
        s.gainDb = x; return true;
    }
    err = "unknown command '" + c + "' (off, pilot, mono PCT, left PCT, right PCT, tone HZ PCT, gain DB, pilotlevel PCT, status, quit)";
    return false;
}

inline int run(const Config &cfg, Sink &sink, int rate, int frames) {
    struct sigaction sa = {}; sa.sa_handler = onStop; sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr); sigaction(SIGTERM, &sa, nullptr); sigaction(SIGHUP, &sa, nullptr);
    std::mutex m; Sig want; want.gainDb = cfg.outGainDb; want.pilot = cfg.pilotLevel; std::atomic<bool> eof{false}, askStatus{false};
    if (!sink.open(rate)) { printf("error: cannot open output %s\n", sink.desc().c_str()); fflush(stdout); return 1; }
    printf("ready: output %s, %d Hz; %s\n", sink.desc().c_str(), rate, describe(want).c_str()); fflush(stdout);
    LOGI("siggen: output %s, pilot level %g, right channel %s", sink.desc().c_str(), want.pilot, qPrintable(cfg.rightChannel));

    std::thread in([&] {   // detached at exit: it may sit in fgets
        char buf[256];
        while (fgets(buf, sizeof buf, stdin)) {
            std::string l = buf; while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
            if (l.empty()) continue;
            if (l == "quit") break;
            if (l == "status") { askStatus = true; continue; }
            std::lock_guard<std::mutex> g(m); Sig s = want; std::string err;
            if (parse(l, s, err)) { want = s; printf("now: %s\n", describe(s).c_str()); LOGI("siggen: %s", describe(s).c_str()); }
            else printf("error: %s\n", err.c_str());
            fflush(stdout);
        }
        eof = true;
    });
    in.detach();

    const bool rightSilent = cfg.rightChannel == "silent";
    std::vector<double> a(frames), b(frames), out(2 * (size_t)frames);
    Sig cur = want; long n = 0; using C = std::chrono::steady_clock; auto next = C::now();
    const auto blk = std::chrono::duration_cast<C::duration>(std::chrono::duration<double>((double)frames / rate));
    while (!g_stop) {
        Sig w; { std::lock_guard<std::mutex> g(m); w = want; }
        if (eof) w.kind = Sig::Off;   // end of input: fade to nothing, then stop
        render(cur, n, frames, rate, a.data());
        if (w != cur) {   // crossfade over this block
            render(w, n, frames, rate, b.data());
            for (int i = 0; i < frames; i++) { double x = (double)i / frames; a[i] = a[i] * (1 - x) + b[i] * x; }
            cur = w;
        } else if (eof) break;
        for (int i = 0; i < frames; i++) { out[2 * i] = a[i]; out[2 * i + 1] = rightSilent ? 0.0 : a[i]; }
        if (!sink.write(out.data(), frames)) { printf("error: output failed\n"); fflush(stdout); LOGE("siggen: output failed"); sink.close(); return 1; }
        n = (n + frames) % ((long)rate * 1000);
        if (askStatus.exchange(false)) {
            std::lock_guard<std::mutex> g(m);
            printf("status: %s; output xruns %ld\n", describe(cur).c_str(), (long)sink.stats.xruns.load()); fflush(stdout);
        }
        if (!sink.paced()) { next += blk; std::this_thread::sleep_until(next); }
    }
    if (g_stop) {   // Ctrl-C: one block fading out, so the stop does not click
        render(cur, n, frames, rate, a.data());
        for (int i = 0; i < frames; i++) { double x = 1 - (double)i / frames; out[2 * i] = a[i] * x; out[2 * i + 1] = rightSilent ? 0.0 : a[i] * x; }
        sink.write(out.data(), frames);
    }
    std::fill(out.begin(), out.end(), 0.0); sink.write(out.data(), frames);   // end on silence
    printf("stopped: output xruns %ld\n", (long)sink.stats.xruns.load()); fflush(stdout);
    LOGI("siggen: stopped, output xruns %ld", (long)sink.stats.xruns.load());
    sink.close();
    return 0;
}

}  // namespace siggen
