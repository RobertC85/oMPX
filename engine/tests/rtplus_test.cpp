// rtplus_test.cpp: checks the libJMPX RT+ patch (patches/libJMPX-rtplus.patch): group layout against redsea's decoding
// rules, valid RDS checkwords, scheduling shares, and that nothing changes when RT+ is off.
// Needs a libJMPX source tree WITH the patch applied. Build (JMPX_SRC=the patched tree):
//   cd /tmp && moc $JMPX_SRC/libJMPX/rds.h -o moc_rds.cpp
//   g++ -std=c++14 -fPIC -DREAL_FASTFIR -Dkiss_fft_scalar=double -I$JMPX_SRC/libJMPX -I$JMPX_SRC/kiss_fft130 $(pkg-config --cflags Qt5Core) \
//       -I. <repo>/tests/rtplus_test.cpp $JMPX_SRC/libJMPX/rds.cpp moc_rds.cpp $JMPX_SRC/libJMPX/JDSP.cpp $JMPX_SRC/kiss_fft130/kiss_fft.c \
//       $(pkg-config --libs Qt5Core) -o rtplus_test && ./rtplus_test
#include "rds.h"
#include <QCoreApplication>
#include <QMetaObject>
#include <cstdio>
#include <map>
static int fails = 0;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }

// independent RDS checkword: remainder of message * x^10 modulo x^10+x^8+x^7+x^5+x^4+x^3+1, xor the offset word
static unsigned crc10(unsigned msg, unsigned offset) {
    unsigned reg = 0;
    for (int i = 15; i >= 0; i--) { reg = (reg << 1) | ((msg >> i) & 1); if (reg & 0x400) reg ^= 0x5B9; }
    for (int i = 0; i < 10; i++) { reg <<= 1; if (reg & 0x400) reg ^= 0x5B9; }
    return (reg ^ offset) & 0x3FF;
}
struct Words { unsigned w[4]; bool crcOk; };
static Words decode(const char *bits104) {          // one byte per bit, 4 blocks of 26 bits (16 data + 10 check), MSB first
    static const unsigned off[4] = {0x0FC, 0x198, 0x168, 0x1B4};
    Words r; r.crcOk = true;
    for (int b = 0; b < 4; b++) {
        unsigned m = 0, c = 0;
        for (int i = 0; i < 16; i++) m = (m << 1) | (bits104[26 * b + i] & 1);
        for (int i = 16; i < 26; i++) c = (c << 1) | (bits104[26 * b + i] & 1);
        r.w[b] = m; if (c != crc10(m, off[b])) r.crcOk = false;
    }
    return r;
}
struct TestRds : RDS {                               // exposes the output buffer so the scheduler can be observed
    void harvest(std::map<int, long> &types, QList<Words> &keep) {
        QMetaObject::invokeMethod(this, "wantmoregroups_slot", Qt::DirectConnection);
        const int n = buffer_used / 104;
        for (int g = 0; g < n; g++) {
            char bits[104]; for (int i = 0; i < 104; i++) bits[i] = buffer[(buffer_tail + g * 104 + i) % buffer_size];
            const Words w = decode(bits); if (!w.crcOk) types[-1]++;
            const int type = (w.w[1] >> 12) * 2 + ((w.w[1] >> 11) & 1);        // group type code: number*2 + (B version)
            types[type]++; if (w.w[1] >> 12 == 3 || w.w[1] >> 12 == 11) keep << w;
        }
        buffer_used = 0; buffer_head = 0; buffer_tail = 0;
    }
};
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    printf("group layout (decoded the way redsea does)\n");
    {
        RDS3AGroup g3; g3.pi = 0x1234; g3.pty = 10; g3.tp = true;
        const Words w = decode(g3.bits().constData());
        check(w.crcOk, "3A has valid checkwords");
        check(w.w[0] == 0x1234 && (w.w[1] >> 12) == 3 && !((w.w[1] >> 11) & 1), "3A: PI, group type 3A");
        check((w.w[1] & 0x1F) == 22 && w.w[3] == 0x4BD7, "3A: carried in group 11A, application id 0x4BD7");
        check(((w.w[1] >> 5) & 0x1F) == 10 && ((w.w[1] >> 10) & 1), "3A: PTY and TP kept");
        RDS11AGroup g; g.pi = 0x1234; g.pty = 10; g.tp = true;
        // "Daft Punk - One More Time": artist = 0..8 (9), title = 12..24 (13)
        g.set_tags(true, 4, 0, 9, 1, 12, 13);
        const Words t = decode(g.bits().constData());
        check(t.crcOk, "11A has valid checkwords");
        check((t.w[1] >> 12) == 11 && !((t.w[1] >> 11) & 1), "11A: group type 11A");
        const bool toggle = (t.w[1] >> 4) & 1, running = (t.w[1] >> 3) & 1;
        const unsigned ct1 = ((t.w[1] & 7) << 3) | ((t.w[2] >> 13) & 7), s1 = (t.w[2] >> 7) & 0x3F, l1 = ((t.w[2] >> 1) & 0x3F) + 1;
        const unsigned ct2 = ((t.w[2] & 1) << 5) | ((t.w[3] >> 11) & 0x1F), s2 = (t.w[3] >> 5) & 0x3F, l2 = (t.w[3] & 0x1F) + 1;
        check(running && toggle, "11A: item running, toggle set by the first item");
        check(ct1 == 4 && s1 == 0 && l1 == 9, "tag 1 = item.artist, start 0, length 9");
        check(ct2 == 1 && s2 == 12 && l2 == 13, "tag 2 = item.title, start 12, length 13");
        const QString rt = "Daft Punk - One More Time";
        check(rt.mid(s1, l1) == "Daft Punk" && rt.mid(s2, l2) == "One More Time", "the tags cut the right words out of the RadioText");
        g.set_tags(true, 1, 0, 3, 0, 0, 1);
        const Words t2 = decode(g.bits().constData());
        check((((t2.w[1] >> 4) & 1) != 0) != toggle, "a new item flips the toggle bit");
        check(((t2.w[2] >> 1) & 0x3F) + 1 == 3 && (t2.w[3] >> 11) == 0 && (t2.w[2] & 1) == 0, "an unused second tag is the dummy class (0), length 1");
        g.set_tags(true, 63, 63, 64, 63, 63, 32);
        const Words t3 = decode(g.bits().constData());
        check(t3.crcOk && ((t3.w[2] >> 1) & 0x3F) + 1 == 64 && (t3.w[3] & 0x1F) + 1 == 32, "the largest start and length values fit their fields");
    }
    printf("scheduling\n");
    {
        TestRds off; off.set_pi(0x1234); off.set_grouppercentages(0.8, 0.2, 0.0);
        std::map<int, long> a; QList<Words> k; for (int i = 0; i < 30; i++) off.harvest(a, k);
        check(a[6] == 0 && a[22] == 0, "RT+ off: no 3A and no 11A groups are sent (unchanged behaviour)");
        check(a[-1] == 0, "RT+ off: every group has valid checkwords");
        TestRds on; on.set_pi(0x1234); on.set_grouppercentages(0.8, 0.2, 0.0); on.set_rtplus_enable(true);
        std::map<int, long> b; for (int i = 0; i < 30; i++) on.harvest(b, k);
        check(b[22] == 0 && b[6] > 0, "RT+ on, no tags yet: 3A announcements only");
        on.set_rtplus_tags(true, 4, 0, 9, 1, 12, 13);
        std::map<int, long> c; k.clear(); for (int i = 0; i < 60; i++) on.harvest(c, k);
        long total = 0; for (auto &p : c) if (p.first >= 0) total += p.second;
        const double s3 = c[6] / (double)total, s11 = c[22] / (double)total, s2 = c[4] / (double)total;
        printf("        %ld groups: 0A %.1f %%  2A %.1f %%  3A %.1f %%  11A %.1f %%  (bad checkwords: %ld)\n", total, 100.0 * c[0] / total, 100 * s2, 100 * s3, 100 * s11, c[-1]);
        check(c[-1] == 0, "RT+ on: every group has valid checkwords");
        check(s3 > 0.015 && s3 < 0.05, "3A share about 3 %");
        check(s11 > 0.07 && s11 < 0.13, "11A share about 10 % (about one a second)");
        check(s2 > 0.10, "RadioText (2A) keeps a healthy share");
        on.set_rtplus_enable(false);
        std::map<int, long> d; k.clear(); for (int i = 0; i < 20; i++) on.harvest(d, k);
        check(d[6] == 0 && d[22] == 0, "switching RT+ off stops both group types");
    }
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
