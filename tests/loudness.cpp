// loudness.cpp: offline loudness of processing settings on real programme audio
// Checks:   no pass/fail: prints loudness, peak, clipping and limiting per config
// Needs:    g++, qtbase5-dev, built libJMPX, IN.f32
// Runs on:  both                           Goes on air: no
// Usage:    sh tests/loudness.sh IN.f32 SKIP_S CONF [CONF ...]   (builds and runs this file)
//
// The chain is src/proc.cpp. No card, no encoder.
// IN.f32: raw float32 stereo at 192 kHz (e.g. ffmpeg -i STREAM -t 70 -ar 192000 -ac 2 -f f32le IN.f32).
// Each CONF is an ompxd.conf; its [processing]/[agc]/[eq]/[multiband]/[bandN] and [mpx] levels are used, with the
// same headroom cap as ompxd. For each config it prints, over the audio after SKIP_S (the AGC settling):
//   loudness  integrated loudness (ITU-R BS.1770, gated) of the audio as a receiver plays it: de-emphasized, with
//             0 = a 1 kHz sine at 100 % audio modulation. Higher (closer to 0) = louder on air.
//   peak      highest output sample in % of 100 % audio modulation (must stay at or below the ceiling)
//   clip      share of samples the clipper changed;  lim  average / max limiter gain reduction (dB)
//   agc       the AGC gain at the end
// With WAV_DIR=dir it also writes dir/<config>.wav: what a receiver would play (de-emphasized, 48 kHz float), for
// listening to the difference.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>
#include <string>
#include "config.h"

static const int FS = 192000, BLK = 11520;

struct Bq { double b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
    double run(double x) { double y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; } };

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: loudness IN.f32 SKIP_S CONF [CONF ...]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 1; }
    std::vector<float> raw; { float b[65536]; size_t n; while ((n = fread(b, 4, 65536, f)) > 0) raw.insert(raw.end(), b, b + n); } fclose(f);
    const long frames = (long)raw.size() / 2; const double skip = atof(argv[2]);
    printf("input: %.1f s, measured from %.1f s\n", (double)frames / FS, skip);
    printf("%-34s %9s %7s %7s %13s %7s\n", "config", "loudness", "peak", "clip", "lim avg/max", "agc");
    for (int c = 3; c < argc; c++) {
        Config cfg; if (!cfg.load(argv[c])) { printf("%s: refused\n", argv[c]); continue; }
        const double sub = (cfg.stereo ? cfg.pilotLevel : 0) + (cfg.rds ? cfg.rdsLevel : 0);
        const double aud = std::max(cfg.monoLevel, cfg.stereo ? cfg.level38k : 0.0);
        const double cap = 20 * log10(std::max(0.05, (0.999 - sub) / aud));
        if (cfg.proc.ceilingDb > cap) cfg.proc.ceilingDb = cap;
        Processor p(FS, BLK); p.configure(cfg.proc);
        // de-emphasis: the exact inverse of the chain's pre-emphasis (y = a0 x + a1 x1 + b1 y1)
        double a0 = 1, a1 = 0, b1 = 0;
        if (cfg.proc.preemphasis == "75us") { a0 = 7.681633687; a1 = -7.170926091; b1 = 0.4892924010; }
        else if (cfg.proc.preemphasis == "50us") { a0 = 5.309858008; a1 = -4.794606188; b1 = 0.4847481783; }
        double dx[2] = {0, 0}, dy[2] = {0, 0};
        // K-weighting at 48 kHz (BS.1770), on every 4th sample: the output is band-limited to 16 kHz
        Bq k1[2], k2[2];
        for (int ch = 0; ch < 2; ch++) {
            k1[ch] = {1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585};
            k2[ch] = {1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621};
        }
        std::vector<double> ms;   // mean square (L + R) per 100 ms at 48 kHz
        double acc = 0; int accN = 0; double pk = 0, limSum = 0, limMax = 0, clipSum = 0; int nb = 0;
        std::vector<double> blk(2 * BLK);
        const int lat = p.latencyFrames();
        const char *name = strrchr(argv[c], '/'); name = name ? name + 1 : argv[c];
        FILE *wav = nullptr; long wavN = 0;
        if (getenv("WAV_DIR")) {
            std::string w = std::string(getenv("WAV_DIR")) + "/" + name; if (w.size() > 5 && w.substr(w.size() - 5) == ".conf") w.resize(w.size() - 5);
            wav = fopen((w + ".wav").c_str(), "wb"); if (wav) { char h[44] = {0}; fwrite(h, 1, 44, wav); }
        }
        for (long i0 = 0; i0 + BLK <= frames; i0 += BLK) {
            for (int j = 0; j < 2 * BLK; j++) blk[j] = raw[2 * i0 + j];
            p.process(blk.data(), BLK);
            const bool meas = i0 >= (long)(skip * FS) + lat;
            const double lg = p.takeMax(p.meters.limiterGrDb, 0), cl = p.meters.clipPct.load();
            if (meas) { limSum += lg; limMax = std::max(limMax, lg); clipSum += cl; nb++; }
            for (int j = 0; j < BLK; j++) {
                double s[2];
                for (int ch = 0; ch < 2; ch++) {
                    const double y = blk[2 * j + ch] / Processor::FULL;   // 1.0 = 100 % audio modulation
                    if (meas) pk = std::max(pk, std::fabs(y));
                    const double x = (y - a1 * dx[ch] - b1 * dy[ch]) / a0; dx[ch] = x; dy[ch] = y;   // dx: input history, dy: output
                    s[ch] = x;
                }
                if (!meas || ((i0 + j) & 3)) continue;
                if (wav) { float o[2] = {(float)s[0], (float)s[1]}; fwrite(o, 4, 2, wav); wavN++; }
                for (int ch = 0; ch < 2; ch++) { double v = k2[ch].run(k1[ch].run(s[ch])); acc += v * v; }
                if (++accN == 4800) { ms.push_back(acc / accN); acc = 0; accN = 0; }
            }
        }
        // gated loudness: 400 ms blocks every 100 ms, -70 LUFS absolute gate, -10 LU relative gate
        std::vector<double> bl; for (size_t i = 3; i < ms.size(); i++) bl.push_back((ms[i] + ms[i - 1] + ms[i - 2] + ms[i - 3]) / 4);
        auto L = [](double m) { return -0.691 + 10 * log10(m + 1e-30); };
        double s1 = 0; int n1 = 0; for (double m : bl) if (L(m) > -70) { s1 += m; n1++; }
        const double rel = L(n1 ? s1 / n1 : 1e-30) - 10;
        double s2 = 0; int n2 = 0; for (double m : bl) if (L(m) > -70 && L(m) > rel) { s2 += m; n2++; }
        // 0 here = a 1 kHz sine at 100 % audio modulation in both channels (BS.1770 sums the two channels)
        const double lufs = L(n2 ? s2 / n2 : 1e-30);
        if (wav) {   // float32 stereo 48 kHz header
            auto u32 = [&](unsigned v) { fwrite(&v, 4, 1, wav); }; auto u16 = [&](unsigned short v) { fwrite(&v, 2, 1, wav); };
            fseek(wav, 0, SEEK_SET); fwrite("RIFF", 1, 4, wav); u32(36 + wavN * 8); fwrite("WAVEfmt ", 1, 8, wav); u32(16); u16(3); u16(2);
            u32(48000); u32(48000 * 8); u16(8); u16(32); fwrite("data", 1, 4, wav); u32(wavN * 8); fclose(wav);
        }
        printf("%-34s %6.1f LU %6.1f%% %6.1f%% %5.1f/%5.1f dB %+6.1f\n", name, lufs, 100 * pk, nb ? clipSum / nb : 0,
               nb ? limSum / nb : 0, limMax, p.meters.agcGainDb.load());
        fflush(stdout);
    }
    return 0;
}
