// mpx.cpp: composite (MPX) generation. Wraps libJMPX's JMPXEncoder (stereo matrix, 19 kHz pilot, 38 kHz L-R, RDS
// 57 kHz, DSCA) without its sound-card layer, and adds ompxd's own analog-SCA FM modulator (ScaMod).
//
// Threads: configure() and the RDS setters (setRT/setPS/setCT/sendDscaRds) run on the main Qt thread; process()
// and ScaMod::process run on the audio thread, one 60 ms block (11 520 frames at 192 kHz) per call, real-time safe.
// Meters are atomics.
//
// Invariants (CLAUDE.md section 3, TECHSPEC sections 6 and 10):
//  - activateDspWithoutSoundCard replays JMPXEncoder::Active(true) in its original order. The pthis/pnext fix
//    must stay right after rds->reset().
//  - With [processing] enabled, libJMPX's pre-emphasis and 16.5 kHz FIR are neutralized (the chain does both).
//  - Spectrum plan (checked in Config::validate): stereo audio to 53 kHz, RDS 54.6-59.4 kHz, SCA 60.5-73.5 kHz by
//    default, DSCA 74-86 kHz by default, 500 Hz guard between neighbours, everything below 95 kHz (Nyquist is 96 kHz).
//    ScaMod's band-pass and the RDS band-pass here are what enforce those edges on the signal itself.
//  - Everything after the encoder (SCA add, NaN guard, peak/overs) works on the composite in the left channel.
#include "mpx.h"

// The access hack below needs libJMPX commit c8a3c5f of github.com/jontio/JMPX (look-alike forks exist). A different
// commit can compile and silently misbehave: layouts and member names are assumed, not checked. After any JMPX change
// re-run proc_e2e.sh (overs), rds_e2e.sh, services_e2e.sh and ps_scroll_check.sh. The private members reached are
// rds->pthis/pnext/fir/grp0A.c, stereofir.fir, ASetGen, pTDspGen, pWaveTable, pOQPSKModulator, pFMModulator, rdsbpf,
// oqpskdataformatter, callback_mutex and the SCA_* fields. Do not reorder the includes: the std/Qt headers must come
// before the #define.
//
// libJMPX's setup that JMPXEncoder::Active() does is mixed with starting RtAudio sound cards. We repeat
// the DSP part only, which needs a few private members. Pre-include std/Qt headers so the access hack
// below only affects JMPX's own classes. Upstream code is not modified.
#include <QtCore>
#include <algorithm>
#include <cmath>
#include <complex>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <opus/opus.h>
#include "RtAudio.h"
#define private public
#define protected public
#include "libJMPX.h"
#undef private
#undef protected
#include "log.h"
#include "rds_text.h"

constexpr int Mpx::RATE, Mpx::SCA_FRAMES, Mpx::BLOCK_FRAMES, Mpx::BLOCK_MS;   // C++14: out-of-line definitions for ODR use

// Filter lengths and band edges
static constexpr int kScaLpTaps = 255;               // SCA audio low-passes (twice: before and after the deviation clipper), at 48 kHz
static constexpr int kScaBpTaps = 1024 - 1;          // SCA output band-pass, at 192 kHz
static constexpr double kScaPreemphPoleHz = 12000.0; // SCA pre-emphasis pole: a realizable approximation (see ScaMod::configure)
static constexpr int kRdsHz = 57000;                 // RDS subcarrier (3 x the 19 kHz pilot)
static constexpr int kRdsHalfBw = 2400;              // half width of the RDS band-pass
static constexpr int kRdsBpTaps = 512 - 1;           // RDS band-pass, at 192 kHz

// Analog SCA: an FM subcarrier carrying mono audio. 0 dBFS in = full deviation.
//   48 kHz: (L+R)/2 -> low-pass at audio_hz -> optional pre-emphasis -> clip at full deviation -> low-pass again
//           (removes the clipper's harmonics, so the occupied band stays carrier +/- (deviation + audio))
//   192 kHz: linear interpolation -> phase accumulator -> sin -> band-pass carrier +/- (deviation + audio)
// The filters are libJMPX's FFT FIRs (JFastFIRFilter), block-processed.
struct ScaMod {
    JFastFIRFilter lp1, lp2, bpf;
    double w0 = 0, wd = 0, level = 0, ph = 0, prev = 0;
    double b0 = 1, b1 = 0, a1 = 0, x1 = 0, y1 = 0; bool pre = false;
    std::vector<double> m, s; std::atomic<long> clipped{0}, total{0};

    void configure(const Config &c) {
        const int n48 = Mpx::SCA_FRAMES, n = Mpx::BLOCK_FRAMES;
        lp1.setKernel(JFilterDesign::LowPassHanning(c.scaAudioHz, 48000, kScaLpTaps));
        lp2.setKernel(JFilterDesign::LowPassHanning(c.scaAudioHz, 48000, kScaLpTaps));
        bpf.setKernel(JFilterDesign::BandPassHanning(c.scaLo(), c.scaHi(), Mpx::RATE, kScaBpTaps));
        w0 = 2 * M_PI * c.scaCarrier / Mpx::RATE; wd = 2 * M_PI * c.scaDeviation / Mpx::RATE; level = c.scaLevel;
        // pre-emphasis H(s) = (1 + s t1) / (1 + s t2), bilinear at 48 kHz. An ideal pre-emphasis keeps rising; t2 is a
        // pole at kScaPreemphPoleHz that stops the rise well above the 3.5 kHz audio band (a realizable approximation
        // of the ideal shelf, with no extra gain in the ultrasonic part of the 48 kHz spectrum). It is a design choice,
        // not a standard value. Measured: +0.15 dB at 400 Hz and +4.57 dB at 3 kHz (75 us; ideal 0.15 / 4.51).
        const double t1 = c.scaPreemphasis == "50us" ? 50e-6 : c.scaPreemphasis == "75us" ? 75e-6 : c.scaPreemphasis == "150us" ? 150e-6 : 0;
        pre = t1 > 0;
        const double t2 = 1 / (2 * M_PI * kScaPreemphPoleHz), K = 2 * 48000.0;
        b0 = (1 + t1 * K) / (1 + t2 * K); b1 = (1 - t1 * K) / (1 + t2 * K); a1 = (1 - t2 * K) / (1 + t2 * K);
        m.assign(n48, 0); s.assign(n, 0); ph = prev = x1 = y1 = 0;
    }
    // st48: stereo 48 kHz block of SCA_FRAMES frames (or nullptr = silence); adds the subcarrier to the left channel of
    // out (stereo, BLOCK_FRAMES frames at 192 kHz). Audio thread, real-time safe (buffers sized in configure()).
    // Counts clipped samples for the status. The up-sampling is linear (x4): the band-pass after the sine removes
    // its images, so nothing sharper is needed.
    void process(const double *st48, double *out) {
        const int n48 = (int)m.size();
        for (int i = 0; i < n48; i++) m[i] = st48 ? 0.5 * (st48[2 * i] + st48[2 * i + 1]) : 0.0;
        lp1.Update(m.data(), n48);
        long clip = 0;
        for (int i = 0; i < n48; i++) {
            double v = m[i];
            if (pre) { const double y = b0 * v + b1 * x1 - a1 * y1; x1 = v; y1 = y; v = y; }
            if (v > 1) { v = 1; clip++; } else if (v < -1) { v = -1; clip++; }
            m[i] = v;
        }
        lp2.Update(m.data(), n48);
        clipped.fetch_add(clip, std::memory_order_relaxed); total.fetch_add(n48, std::memory_order_relaxed);
        for (int i = 0; i < n48; i++) {
            const double x = std::max(-1.0, std::min(1.0, m[i])), d = (x - prev) * 0.25;   // the low-pass can overshoot slightly
            for (int j = 0; j < 4; j++) { ph += w0 + wd * (prev + d * (j + 1)); s[4 * i + j] = sin(ph); }
            prev = x;
        }
        ph = fmod(ph, 2 * M_PI);
        bpf.Update(s.data(), (int)s.size());
        for (size_t k = 0; k < s.size(); k++) out[2 * k] += level * s[k];
    }
};

Mpx::Mpx(QObject *parent) : enc_(new JMPXEncoder(parent)), dscaPcm_(SCA_FRAMES * 2, 0) {}
Mpx::~Mpx() {}
QObject *Mpx::qobject() { return enc_; }
double Mpx::takeScaClipPct() {
    if (!scaMod_) return 0;
    const long c = scaMod_->clipped.exchange(0), t = scaMod_->total.exchange(0);
    return t ? 100.0 * c / t : 0;
}
void Mpx::sendDscaRds(const QString &ps, const QString &rt) {
    // same packet as libJMPX's DSCAsendRds ([ps_len][ps][rt_len][rt]), but with the DSCA service's own text,
    // and under the encoder's lock (the audio thread pushes Opus packets into the same formatter)
    if (!dsca_ || bypass_ || !enc_->pOQPSKModulator->isSpooling()) return;
    const QByteArray p = ps.toLatin1(), r = rt.toLatin1();
    QByteArray ba; ba.push_back((char)p.size()); ba += p; ba.push_back((char)r.size()); ba += r;
    enc_->callback_mutex.lock();
    enc_->oqpskdataformatter.pushPacket(DataFormatter::PacketType_RDS, ba);
    enc_->callback_mutex.unlock();
}

// The order below is the original configure() order: levels and RDS, DSCA, the Active(true) replica, the SCA modulator.
void Mpx::configure(const Config &c) {
    configureLevelsAndRds(c);
    configureDsca(c);
    activateDspWithoutSoundCard(c);
    configureSca(c);
}

void Mpx::configureLevelsAndRds(const Config &c) {
    enc_->pJCSound->sampleRate = RATE;
    enc_->SetEnableStereo(c.stereo);
    enc_->SetEnableRDS(c.rds);
    // The processing chain's limiter already holds the composite to its levels; the composite clipper would only
    // add distortion on peaks (into the pilot/RDS region), so "auto" uses it only without the chain.
    const QString cc = c.compositeClipper;
    compClip_ = cc == "auto" ? !c.proc.enabled : (cc == "true" || cc == "on" || cc == "yes" || cc == "1");
    enc_->SetEnableCompositeClipper(compClip_);
    enc_->SetMonoLevel(c.monoLevel); enc_->Set38kLevel(c.level38k); enc_->SetPilotLevel(c.pilotLevel); enc_->SetRDSLevel(c.rdsLevel);
    enc_->RDS_SetPI(c.pi); enc_->RDS_SetPTY(c.pty);
    enc_->RDS_SetPS(RdsText::toRds(c.ps, 8)); enc_->RDS_SetDefaultRT(RdsText::toRds(c.rt, 64));
    // group mix: RT (2A) gets rt_share of the groups, PS and flags (0A) the rest; CT (4A) goes in once a minute
    enc_->rds->set_grouppercentages(1.0 - c.rtShare, c.rtShare, 0.0);
#ifdef JMPX_HAS_RTPLUS
    enc_->rds->set_rtplus_enable(c.rtPlus && c.rds);
#endif
    enc_->RDS_Set_TP(c.tp); enc_->RDS_Set_TA(c.ta); enc_->RDS_Set_CT(c.ct); enc_->RDS_Set_RBDS(c.rbds);
    enc_->RDS_Set_DI_Stereo(c.stereo);
}

void Mpx::configureDsca(const Config &c) {
    bypass_ = !c.encoder;
    dsca_ = c.dsca; sca_ = c.sca; rightSilent_ = c.rightChannel == "silent";
    enc_->SetOQPSKBitrate(c.dscaBitrate); enc_->SetOQPSKCarrierFreq(c.dscaCarrier); enc_->SetOQPSKExcess(c.dscaExcess);
    enc_->SetDSCAMode(c.dscaMode); enc_->SetOpusBitRate(c.opusBitrate); enc_->SetSCALevel(c.dscaLevel);
    // libJMPX's own RDS-over-DSCA timer copies the main RDS text; ompxd sends the DSCA service's text instead (main.cpp)
    enc_->SetDSCASendRDS(false); enc_->SetEnableSCA(c.dsca);
}

// == JMPXEncoder::Active(true) without the sound cards. The order of these lines matters: the pthis/pnext fix must
// come after rds->reset().
void Mpx::activateDspWithoutSoundCard(const Config &c) {
    enc_->ASetGen.SampleRate = RATE;
    enc_->pTDspGen->ResetSettings();
    // With the processing chain, pre-emphasis and band-limiting happen there (before its limiter), so the encoder
    // gets neither: no pre-emphasis, and its 16.5 kHz FIR replaced by a single unity tap.
    if (c.proc.enabled) {
        enc_->SetPreEmphasis(NONE);
        std::vector<double> unity{1.0}; size_t nfft = 512;
        delete enc_->stereofir.fir; enc_->stereofir.fir = new FastFIRFilterInterleavedStereo(unity, nfft);
    } else enc_->SetPreEmphasis(c.preemphasis == "75us" ? USA : c.preemphasis == "50us" ? WORLD : NONE);   // WORLD = 50 us
    enc_->pWaveTable->RefreshSettings(19000.0);
    enc_->pOQPSKModulator->RefreshSettings();
    enc_->pFMModulator->RefreshSettings();
    enc_->rds->reset();
    // libJMPX bug: the RDS symbol generator never initializes pthis/pnext (rds.h), and FIRFilterImpulses copies them
    // into the RDS signal until the first symbol. Whatever the heap held then goes out as ~3000 samples of garbage
    // (seen as inf/1e129 on the PowerEdge, zeros in the VM). Clear them and the filters they may already have fed.
    // Found 2026-11-23 (composite_overs = 2994 in block 0). Ordering rule: keep it after rds->reset() and before the
    // first Update(). Keep it, together with the NaN/inf guards in guardAndMeterComposite and Processor::process.
    enc_->rds->pthis = 0; enc_->rds->pnext = 0;
    enc_->rds->fir->reset();
    enc_->RDS_SetRT(QString());   // dynamic RT empty = the default
    enc_->rdsbpf->setKernel(JFilterDesign::BandPassHanning(kRdsHz - kRdsHalfBw, kRdsHz + kRdsHalfBw, RATE, kRdsBpTaps));
    enc_->oqpskdataformatter.clearBuffer();
    enc_->SCA_buffer.clear(); enc_->SCA_ratechange = 0; enc_->SCA_rate = RATE / 48000.0;
    enc_->SCA_opus = true;
    if (dsca_) enc_->pOQPSKModulator->StartSpooling();
}

void Mpx::configureSca(const Config &c) {
    if (sca_) { scaMod_ = std::make_unique<ScaMod>(); scaMod_->configure(c); } else scaMod_.reset();
}

void Mpx::setRT(const QString &rt) { enc_->RDS_SetRT(rt); }
void Mpx::setCT(bool on) { enc_->RDS_Set_CT(on); }
#ifdef JMPX_HAS_RTPLUS
bool Mpx::rtPlusSupported() { return true; }
void Mpx::setRtPlusTags(bool running, int ct1, int s1, int l1, int ct2, int s2, int l2) { enc_->rds->set_rtplus_tags(running, ct1, s1, l1, ct2, s2, l2); }
#else
bool Mpx::rtPlusSupported() { return false; }
void Mpx::setRtPlusTags(bool, int, int, int, int, int, int) {}   // this libJMPX has no RT+: apply patches/libJMPX-rtplus.patch and rebuild it
#endif
// libJMPX sends PS as four 2-character segments (group 0A, segment counter c = 0..3) and builds about 23 groups at a
// time, so there is no moment to wait for. Instead a new PS restarts the counter: its first group is segment 0, and the
// old PS's unfinished cycle is cut short. A receiver that takes segments 0-3 in a row never mixes two PS frames.
// The counter is set to 7 (libJMPX's c++ % 4 makes that segment 0): while it still reads 7, no group of the new PS
// has been built yet, so the next frame must wait (a batch holds about 8 PS groups, two full cycles).
// This leans on libJMPX internals (the counter's type and the c++ % 4 step), so it is covered by
// tests/ps_scroll_check.sh (whole frames only, in order, >= 90 % seen). RdsText::psTick is the caller.
void Mpx::setPS(const QString &ps) { enc_->RDS_SetPS(ps); enc_->rds->grp0A.c = 7; }
bool Mpx::psPending() const { return enc_->rds->grp0A.c == 7; }

// One block: in = program stereo, BLOCK_FRAMES frames at 192 kHz; out = composite (stereo, same length);
// dsca48/sca48 = service audio at 48 kHz, SCA_FRAMES frames, or nullptr = silence. Audio thread. Side effects: pushes
// one Opus frame into libJMPX's DSCA formatter, updates the peak/overs atomics. Bypass copies the program through.
void Mpx::process(const double *in, double *out, const double *dsca48, const double *sca48) {
    if (bypass_) { std::copy(in, in + 2 * BLOCK_FRAMES, out); return; }
    if (dsca_) {   // one 60 ms block = one Opus frame, so the service's audio always changes on a frame boundary
        for (int i = 0; i < 2 * SCA_FRAMES; i++)
            dscaPcm_[i] = dsca48 ? (short)lrint(std::max(-1.0, std::min(1.0, dsca48[i])) * 32767.0) : 0;
        enc_->Update_opusSCA(dscaPcm_.data(), nullptr, SCA_FRAMES);
    }
    double inPk = 0;
    for (int i = 0; i < 2 * BLOCK_FRAMES; i++) inPk = std::max(inPk, std::fabs(in[i]));
    enc_->Update(const_cast<double *>(in), out, BLOCK_FRAMES);
    if (scaMod_) scaMod_->process(sca48, out);
    guardAndMeterComposite(out, inPk);
}

// Last step of a block: never send NaN/inf to the card, copy the composite to the right channel (or silence it),
// track the peak and count samples above full scale. inPk = the audio peak that went in (for the diagnostic only).
void Mpx::guardAndMeterComposite(double *out, double inPk) {
    double pk = 0; long over = 0, nonFinite = 0;
    for (int i = 0; i < BLOCK_FRAMES; i++) {
        if (!std::isfinite(out[2 * i])) { out[2 * i] = 0; over++; nonFinite++; }   // never send NaN/inf to the card
        const double v = std::fabs(out[2 * i]); if (v > pk) pk = v; if (v > 1.0) over++;
        out[2 * i + 1] = rightSilent_ ? 0.0 : out[2 * i];
    }
    if (pk > peak_.load(std::memory_order_relaxed)) peak_.store(pk, std::memory_order_relaxed);
    if (over) {
        overs_.fetch_add(over, std::memory_order_relaxed);
        // diagnostics: the first few blocks with overs, with the audio peak going in (Processor::FULL = 100 % audio)
        if (overBlocks_++ < 5)
            LOGW("composite: %ld sample(s) above full scale in block %ld (t=%.2f s), %ld of them NaN/inf (sent as 0), peak %.4f; audio in peak %.4f (%.1f %% of 100 %% audio)",
                 over, blockNo_, blockNo_ * (double)BLOCK_FRAMES / RATE, nonFinite, pk, inPk, 100.0 * inPk * (1.0 / Processor::FULL));
    }
    blockNo_++;
}
