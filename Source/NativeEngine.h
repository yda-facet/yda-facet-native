// Yda Facet 01 — native sound engine (stage 2: notes, insert EQ, SEND FX board)
//
// The screen still decides everything about a note (which sample, how loud, pitch, envelope, filter …) with its own code,
// so the result keeps the same randomness and the same rules. It then hands the finished "recipe" of the note to this engine,
// which plays it on the Mac's audio output — on several cores: each track is rendered by its own worker when more than one
// track is busy, and the tracks are summed at the end.
//
// What a recipe can do in this step (the screen only sends notes that fit; anything else keeps playing in the screen):
//   sample playback (linear interpolation, like the browser), level, pan (browser StereoPanner maths), amp envelope
//   (attack ramp → decay to sustain → release, the browser's setTargetAtTime curves), DRIVE / FOLD / CRUSH shapers,
//   one LP / HP / BP filter with its envelope and RESO level compensation, the soft "velocity tone" low-pass,
//   the ORGANIC high shelf, choke (mono / same drum), per-track voice cap, and the four LFOs (PITCH / CUTOFF / AMP / PAN).
// Per track: volume (smoothed), the role low-cut, kick → bass ducking.  Master: ×0.8, the glue saturation, the soft clipper.
//
// Times arrive as "the browser clock time (performance.now, ms) when this must be heard"; the app keeps the offset between
// that clock and its own, and knows its output latency, so a note lands where the screen meant it to.

#pragma once
#include <JuceHeader.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <cstring>
#include <functional>
#include <mutex>
#include <memory>
#include <thread>
#include <vector>

namespace facet
{
//==============================================================================
struct SampleBuf
{
    juce::AudioBuffer<float> data;
    double sampleRate = 48000.0;
};

// One note, fully worked out by the screen.
struct CustomWave;
struct Recipe
{
    int track = 0;
    double whenMs = 0;            // browser clock (performance.now) when the note must be heard
    const SampleBuf* buf = nullptr;
    double startSec = 0, endSec = -1;   // part of the sample to play (endSec < 0: to the end)
    double rate = 1;              // playback rate (pitch)
    float gain = 1, pan = 0;      // level (velocity etc. already in), pan -1…1
    float slv = 1;                // sample level
    // amp envelope
    float a = 0, d = .5f, s = 1, r = .08f; double gate = 0; bool useEnv = false;
    double stopSec = -1;          // seconds after start when the voice is stopped (−1: when the sample ends)
    // CHOP / LOOP (engine 10): the sample loops between loopStart and loopEnd (seconds; loopEnd ≤ 0: no loop), like the browser's
    // buffer source with loop = true; fadeAt = seconds after start where the level falls to 0 (time constant 2 ms) — a slice's end
    double loopStart = 0, loopEnd = -1, fadeAt = -1;
    // SYNTH (engine 11): up to 8 oscillators (the browser's OscillatorNode: sine / triangle / square / saw, or the screen's free-running
    // 95-partial triangle / square / saw that starts at a 16th of its cycle), a sub sine an octave down, and the slow analog drift.
    // oscW 0 sine, 1 tri, 2 sqr, 3 saw, 4–6 the screen's tri / sqr / saw. Frequency = oscHz · 2^((detune + drift + FM + LFO) / 1200).
    int nOsc = 0, oscW = 0; float oscG = 0, subG = 0, drC = 0; double oscHz = 0, drHz = 0;
    float oDet[8] {}; float oPh[8] {};
    double sampleStop = -1;       // with oscillators: when the sample alone stops (seconds after start; −1: its end)
    // SYNTH 2 (engine 12): oscW 7 = a CustomWave (DIRT / RANDOM / USER), 8 = FM (a sine carrier, its frequency moved by a sine at
    // fmR × the note, index fmI Hz falling to 12 % with fmTau); NOISE = the screen's 2-second noise buffer looped at nzRate from nzOff;
    // DIRT's shaper (dType ≥ 0) on the oscillators (PRE) or after the filter (POST), the browser's 2× oversampled WaveShaper
    const CustomWave* cw = nullptr; float fmR = 2, fmI = 0, fmTau = .1f;
    const SampleBuf* nzBuf = nullptr; double nzRate = 1, nzOff = 0; float nzG = 0;
    int dType = -1; float dDrv = 0, dGain = 1; bool dPost = false;
    // PITCH (engine 13): GLIDE = the rate starts at glR0 × its own and moves there in a straight line over glT seconds (the browser's
    // linearRamp; the sample reads it every 128 samples, the oscillators every sample); PITCH ENV = peC cents on top of the detune that fall
    // away: peK = 0 an exponential (time constant peTau, after 1 ms), else a 48-point curve (1 − x)^peK over peT seconds
    float glR0 = 1; double glT = 0; float peC = 0, peTau = .05f, peK = 0; double peT = 0;
    // XY PAD / MOD (engine 15): pm = this note follows the track's pitch / mod bus (BEND, VIB, FILTER, TREM — the screen's pmAttach);
    // mdT = the step's own recorded modulation: 1 VIB (mdD cents), 2 TREM (+mdD on the level), 3 FILTER (+mdD cents on the filter), a sine at mdHz from the note's start
    bool pm = false; int mdT = 0; float mdD = 0, mdHz = 5.6f;
    juce::uint32 chkMask = 0;
    // ACID / LADDER (0.23.0): the screen's td-ladder worklet (zero-delay feedback, tanh in the loop); −1 = none, 0 = 4-pole, 1 = 3-pole ACID
    int ldMode = -1; float ldRes = .3f, ldDrive = 1, ldDet = 0, ldAcc = 1;
    // stacked filters (0.23.0): the other filter types switched on, in order — 1 LP, 2 HP, 3 BP (biquad + level) or 8 LADDER / 9 ACID
    struct XFilt { int type = 0; float fc = 20000, fStart = 0, fTau = .01f, q = .7f, comp = 1, res = .3f, drive = 1; };
    // CHOP SHAPE (0.31.0): the slice as 5 frequency bands inside ONE note, each read from its own start (seconds) and summed before the
    // envelope, so drive, ACID and a synth on the same note hear the whole slice (nBd 0: a plain sample)
    int nBd = 0; double bdS[5] {};
    XFilt xf[4]; int nXf = 0;   // CHOKE GROUP (0.23.0): this note cuts the last note of these other tracks
    int nid = 0;                  // KEY (engine 14): the note's id, so a key-up can release it (0: not released from outside)
    // shapers
    int drvK = 0; float drvGain = 1;     // DRIVE: tanh(K x)/tanh(K), K = 1 + 2k   (−1 = on under one step: K = 1, engine 22)
    int foldK = 0; float foldGain = 1;   // FOLD: sin(x g π/2), g = 1 + 0.35k      (−1 = on under one step: g = 1, engine 22)
    int crushBits = 0; float crushGain = 1;
    // filter
    int ftype = 0;                // 0 none, 1 LP, 2 HP, 3 BP
    float fq = .7f, fc = 20000, fStart = 0, fTau = .01f, fComp = 1;
    float vtone = 0;              // velocity-tone low-pass cutoff (0: off)
    float shelfDb = 0;            // ORGANIC high shelf 3.5 kHz gain (0: off)
    // choke
    bool chokeOld = false; float chokeTau = .006f;
    int cap = 5;
    // DRUM (kick): CLICK on top, an FM thump on the pitch in the first ms, the DECAY shape of the level
    const SampleBuf* clk = nullptr; double clkRate = 1; float clkGain = 0;
    float kfmHz = 0, kfmI = 0, kfmTau = .02f;   // detune (cents) = I(t)·sin(2π f t); I falls away after 2 ms; the browser updates it every 128 samples
    float dcv = 0; double dcvT = 0;              // level follows the DECAY curve over dcvT seconds, then 0
    // LFO (0 PITCH · 1 CUTOFF · 2 AMP · 3 PAN). Value at t seconds after the note = wave(ph + f·t), one of
    //   kind 0: the browser's OscillatorNode (band-limited sine / triangle / square / saw tables, peak-normalised)
    //   kind 1: the screen's 1-second LFO buffer (exact shapes; PHASE and FREE use it).  w 4 = S&H (the screen's random steps)
    struct Lfo { float d = 0; int w = 0, kind = 0; double f = 0, ph = 0; int r1 = 0, r2 = 0; float fac = 0; } lfo[4];   // r1 / r2 / fac: which band-limited tables (set when the note starts)
    bool anyLfo() const { return lfo[0].d > 0 || lfo[1].d > 0 || lfo[2].d > 0 || lfo[3].d > 0; }
};

//==============================================================================
// The browser's OscillatorNode (sine / triangle / square / sawtooth): 36 band-limited 4096-point tables, one per 400 cents
// (table r keeps the partials n ≤ 2048·2^(−r/3)), all scaled so the full table peaks at 1 (a square sits at about ±0.92 with
// the small Gibbs ripple). A frequency reads two neighbouring tables and blends them, as the browser does. Measured against
// the browser at 3…265 Hz: within 1e−4 (rms).
struct ChromeOsc
{
    static constexpr int N = 4096, NR = 36;
    std::vector<float> t;   // [wave 0…6][range][N + 1]; 4–6 = the screen's free-running tri / sqr / saw (its PeriodicWave of 95 partials)
    ChromeOsc()
    {
        t.assign ((size_t) 7 * NR * (N + 1), 0.f);
        std::vector<double> S ((size_t) N);
        for (int k = 0; k < N; ++k) S[(size_t) k] = std::sin (juce::MathConstants<double>::twoPi * k / N);
        const double pi = juce::MathConstants<double>::pi;
        for (int w7 = 0; w7 < 7; ++w7)
        {
            const int w = w7 < 4 ? w7 : w7 - 3, cap = w7 < 4 ? N : 95;
            std::vector<double> acc ((size_t) N, 0.0); std::vector<std::vector<double>> T ((size_t) NR);
            int done = 0;
            for (int r = NR - 1; r >= 0; --r)
            {
                const int np = juce::jmin (cap, juce::jmin (N / 2 - 1, (int) (std::pow (2.0, -r / 3.0) * (N / 2))));
                for (int n = done + 1; n <= np; ++n)
                {
                    double b = 0;
                    if (w == 0) b = n == 1 ? 1.0 : 0.0;
                    else if (w == 1) b = (n & 1) ? 8.0 / (pi * pi * n * n) * ((((n - 1) >> 1) & 1) ? -1.0 : 1.0) : 0.0;
                    else if (w == 2) b = (n & 1) ? 4.0 / (pi * n) : 0.0;
                    else b = 2.0 / (pi * n) * ((n & 1) ? 1.0 : -1.0);
                    if (b != 0) for (int k = 0; k < N; ++k) acc[(size_t) k] += b * S[(size_t) (((long long) n * k) % N)];
                }
                done = juce::jmax (done, np);
                T[(size_t) r] = acc;
            }
            double mx = 0; for (auto v : T[0]) mx = std::max (mx, std::abs (v));
            const double sc = mx > 0 ? 1.0 / mx : 1.0;
            for (int r = 0; r < NR; ++r) { float* d = tab (w7, r); for (int k = 0; k < N; ++k) d[k] = (float) (T[(size_t) r][(size_t) k] * sc); d[N] = d[0]; }
        }
    }
    float* tab (int w, int r) { return t.data() + ((size_t) w * NR + (size_t) r) * (N + 1); }
    const float* tab (int w, int r) const { return t.data() + ((size_t) w * NR + (size_t) r) * (N + 1); }
    static void prep (double f, double sr, int& r1, int& r2, float& fac)
    {
        const double low = sr / N, ratio = f > 0 ? f / low : .5;
        double pr = 1 + std::log2 (ratio) * 3.0;   // 1200 cents per octave / 400 cents per table
        pr = juce::jlimit (0.0, (double) (NR - 1), pr);
        r1 = (int) pr; r2 = juce::jmin (r1 + 1, NR - 1); fac = (float) (pr - r1);
    }
    float value (int w, int r1, int r2, float fac, double x) const   // x: phase in cycles, 0…1
    {
        const double p = x * N; const int i = juce::jlimit (0, N - 1, (int) p); const float fr = (float) (p - i);
        const float* a = tab (w, r1); const float* b = tab (w, r2);
        const float va = a[i] + (a[i + 1] - a[i]) * fr, vb = b[i] + (b[i + 1] - b[i]) * fr;
        return va + (vb - va) * fac;
    }
    static ChromeOsc& get() { static ChromeOsc O; return O; }
};

// A PeriodicWave the screen made (DIRT, RANDOM, USER): coefficients real[k] (cos) and imag[k] (sin), k < H. Built like the browser's
// own: range r keeps the partials k ≤ min(H − 1, 2048·2^(−r/3)), all scaled by the peak of range 0. Ranges that keep every partial
// share one table, so a wave holds only its distinct tables.
struct CustomWave
{
    static constexpr int N = ChromeOsc::N, NR = ChromeOsc::NR;
    std::vector<float> t; int idx[NR] {};
    CustomWave (const std::vector<float>& re, const std::vector<float>& im)
    {
        const int H = (int) juce::jmin (re.size(), im.size());
        std::vector<double> C ((size_t) N), S ((size_t) N);
        for (int k = 0; k < N; ++k) { C[(size_t) k] = std::cos (juce::MathConstants<double>::twoPi * k / N); S[(size_t) k] = std::sin (juce::MathConstants<double>::twoPi * k / N); }
        std::vector<double> acc ((size_t) N, 0.0); std::vector<std::vector<double>> T; int done = 0, last = -1;
        for (int r = NR - 1; r >= 0; --r)
        {
            const int np = juce::jmin (H - 1, juce::jmin (N / 2 - 1, (int) (std::pow (2.0, -r / 3.0) * (N / 2))));
            for (int n = done + 1; n <= np; ++n)
            {
                const double a = re[(size_t) n], b = im[(size_t) n];
                if (a != 0 || b != 0) for (int k = 0; k < N; ++k) { const size_t m = (size_t) (((long long) n * k) % N); acc[(size_t) k] += a * C[m] + b * S[m]; }
            }
            if (np != last || T.empty()) { T.push_back (acc); last = np; }
            done = juce::jmax (done, np);
            idx[r] = (int) T.size() - 1;
        }
        double mx = 0; for (auto v : T[(size_t) idx[0]]) mx = std::max (mx, std::abs (v));
        const double sc = mx > 0 ? 1.0 / mx : 1.0;
        t.assign (T.size() * (N + 1), 0.f);
        for (size_t j = 0; j < T.size(); ++j) { float* d = t.data() + j * (N + 1); for (int k = 0; k < N; ++k) d[k] = (float) (T[j][(size_t) k] * sc); d[N] = d[0]; }
    }
    float value (int r1, int r2, float fac, double x) const
    {
        const double p = x * N; const int i = juce::jlimit (0, N - 1, (int) p); const float fr = (float) (p - i);
        const float* a = t.data() + (size_t) idx[r1] * (N + 1); const float* b = t.data() + (size_t) idx[r2] * (N + 1);
        const float va = a[i] + (a[i + 1] - a[i]) * fr, vb = b[i] + (b[i + 1] - b[i]) * fr;
        return va + (vb - va) * fac;
    }
};

// DIRT's shaper curves (the screen's 2048-point WaveShaper curves): 0 SOFT, 1 DRIVE, 2 FUZZ, 3 FOLD, 4 RECT, 5 CRUSH
static inline void dirtCurve (float* cu, int type, float d)
{
    const int N = 2048; const double g = 1 + d * 14.0, pi = juce::MathConstants<double>::pi;
    for (int i = 0; i < N; ++i)
    {
        const double x = (double) i / (N - 1) * 2 - 1, y = x * g; double v;
        if (type == 0) v = std::tanh (y) / std::tanh (g);
        else if (type == 1) v = std::atan (y * 1.6) / std::atan (g * 1.6);
        else if (type == 2) v = (y > 0 ? 1 : y < 0 ? -1 : 0) * (1 - std::exp (-std::abs (y) * 2)) / (1 - std::exp (-g * 2));
        else if (type == 3) v = std::sin (x * (1 + d * 5) * pi / 2);
        else if (type == 4) v = (std::abs (std::tanh (y)) * 2 - 1) * .8 + x * .2;
        else { const double q = juce::jmax (2.0, std::floor (32 - d * 29 + .5)); v = std::floor (x * q + .5) / q; }
        cu[i] = (float) v;
    }
}
static inline float curveRead (const float* cu, float x)   // the browser's WaveShaper lookup (2048 points over −1…1, linear)
{
    const float v = 1023.5f * (x + 1.f);
    if (! (v > 0)) return cu[0];
    if (v >= 2047.f) return cu[2047];
    const int k = (int) v; const float f = v - (float) k;
    return cu[k] + (cu[k + 1] - cu[k]) * f;
}

// LFO shapes: kind 0 = the browser's oscillator (above), kind 1 = the screen's 1-second LFO buffer, w 4 = S&H.
struct LfoTables
{
    float sh[64] {}; std::atomic<int> shCount { 0 }; int shN = 44100, shSt = 2756;   // S&H steps as the screen drew them
    LfoTables() { ChromeOsc::get(); }
    float value (const Recipe::Lfo& L, double sec) const
    {
        double x = L.ph + L.f * sec; x -= std::floor (x);
        if (L.w == 4)
        {
            const int n = shCount.load (std::memory_order_acquire); if (n <= 0) return 0.f;
            const int k = juce::jlimit (0, n - 1, (int) ((int) (x * shN) / juce::jmax (1, shSt)));
            return sh[k];
        }
        if (L.kind == 0) return ChromeOsc::get().value (L.w, L.r1, L.r2, L.fac, x);
        switch (L.w)
        {
            case 1: return (float) (x < .25 ? 4 * x : x < .75 ? 2 - 4 * x : 4 * x - 4);
            case 2: return x < .5 ? 1.f : -1.f;
            case 3: return (float) (x < .5 ? 2 * x : 2 * x - 2);
            default: return (float) std::sin (juce::MathConstants<double>::twoPi * x);
        }
    }
    static LfoTables& get() { static LfoTables T; return T; }
};

struct Duck { int track; double whenMs; float depth; };
struct RelEv { int track; double whenMs; int nid; };
struct PmEv { int track; double whenMs; float b, vd, vhz, vtau, td, cd; };   // XY PAD: the bus's targets (cents, cents, Hz, s, level, cents)   // KEY: a key-up releases note nid at whenMs (like the screen's voiceRelease)

//==============================================================================
// The browser's biquad (Web Audio spec, Audio EQ Cookbook). LP/HP take Q in dB, BP takes it as a plain number.
struct Biquad
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double x1[2] {}, x2[2] {}, y1[2] {}, y2[2] {};

    void set (int type, double f, double q, double sr, double shelfDb = 0)
    {
        if ((type == 1 || type == 2) && f >= sr * 0.5)   // at or above Nyquist the browser's LP passes everything and its HP nothing (an LFO can push it there)
        {
            b0 = type == 1 ? 1 : 0; b1 = b2 = a1 = a2 = 0; return;
        }
        if (type == 7 && f >= sr * 0.5) { b0 = 1; b1 = b2 = a1 = a2 = 0; return; }   // allpass at Nyquist: a wire
        f = juce::jlimit (10.0, sr * 0.5 - 1.0, f);
        const double w0 = juce::MathConstants<double>::twoPi * f / sr, cw = std::cos (w0), sw = std::sin (w0);
        double B0, B1, B2, A0, A1, A2;
        if (type == 1 || type == 2)   // LP / HP: Q in dB
        {
            const double alpha = sw / (2.0 * std::pow (10.0, q / 20.0));
            if (type == 1) { B0 = (1 - cw) / 2; B1 = 1 - cw; B2 = (1 - cw) / 2; }
            else           { B0 = (1 + cw) / 2; B1 = -(1 + cw); B2 = (1 + cw) / 2; }
            A0 = 1 + alpha; A1 = -2 * cw; A2 = 1 - alpha;
        }
        else if (type == 3)           // BP (constant 0 dB peak), Q plain
        {
            const double alpha = sw / (2.0 * juce::jmax (1.0e-4, q));
            B0 = alpha; B1 = 0; B2 = -alpha; A0 = 1 + alpha; A1 = -2 * cw; A2 = 1 - alpha;
        }
        else if (type == 7)           // allpass, Q plain (the master filter's resting state: 20 kHz, Q 0.0001)
        {
            const double alpha = sw / (2.0 * juce::jmax (1.0e-6, q));
            B0 = 1 - alpha; B1 = -2 * cw; B2 = 1 + alpha; A0 = 1 + alpha; A1 = -2 * cw; A2 = 1 - alpha;
        }
        else if (type == 5)           // low shelf (S = 1)
        {
            const double A = std::pow (10.0, shelfDb / 40.0), alpha = sw / 2.0 * std::sqrt (2.0), sa = 2 * std::sqrt (A) * alpha;
            B0 = A * ((A + 1) - (A - 1) * cw + sa); B1 = 2 * A * ((A - 1) - (A + 1) * cw); B2 = A * ((A + 1) - (A - 1) * cw - sa);
            A0 = (A + 1) + (A - 1) * cw + sa; A1 = -2 * ((A - 1) + (A + 1) * cw); A2 = (A + 1) + (A - 1) * cw - sa;
        }
        else if (type == 6)           // peaking, Q plain
        {
            const double A = std::pow (10.0, shelfDb / 40.0), alpha = sw / (2.0 * juce::jmax (1.0e-4, q));
            B0 = 1 + alpha * A; B1 = -2 * cw; B2 = 1 - alpha * A; A0 = 1 + alpha / A; A1 = -2 * cw; A2 = 1 - alpha / A;
        }
        else                          // 4: high shelf (S = 1)
        {
            const double A = std::pow (10.0, shelfDb / 40.0), alpha = sw / 2.0 * std::sqrt ((A + 1 / A) * (1 / 1.0 - 1) + 2), sa = 2 * std::sqrt (A) * alpha;
            B0 = A * ((A + 1) + (A - 1) * cw + sa); B1 = -2 * A * ((A - 1) + (A + 1) * cw); B2 = A * ((A + 1) + (A - 1) * cw - sa);
            A0 = (A + 1) - (A - 1) * cw + sa; A1 = 2 * ((A - 1) - (A + 1) * cw); A2 = (A + 1) - (A - 1) * cw - sa;
        }
        b0 = B0 / A0; b1 = B1 / A0; b2 = B2 / A0; a1 = A1 / A0; a2 = A2 / A0;
    }

    inline float run (int ch, float x)
    {
        const double y = b0 * x + b1 * x1[ch] + b2 * x2[ch] - a1 * y1[ch] - a2 * y2[ch];
        x2[ch] = x1[ch]; x1[ch] = x; y2[ch] = y1[ch]; y1[ch] = y;
        return (float) y;
    }
};

} // namespace facet

// Yda Facet 01 — the SEND FX board in the app (stage 2, step 3)
//
// The screen still owns the board: which effects sit in which slot, their knobs, how the cables run. It sends a "plan" of
// the board (already in engine units: seconds, Hz, gains) and, for the REVERB, the very room (impulse response) it made, so
// the app sounds like the screen. This file plays that plan, node for node like the browser builds it:
//   track ─ fader ─ low-cut ─ insert ─┬─ ×(1−SEND) ─────────────────────────────────────────────┐
//                                     └─ ×SEND → board IN → slots (dry ×(1−MIX) + effect ×MIX) → OUT ┴ → return clip → master
// Effects in this step: DELAY (feedback loop with the tape-style limiter), REVERB (pre-delay → convolution with the screen's
// room, normalised like the browser → tone low-pass), FILTER (LP / HP with its LFO). Any other effect keeps the track in the screen.
// Like the screen: an effect switched off lets its tail ring and then sleeps; FX OFF (bypass) closes the way in and keeps the
// tails ("trails"); a quiet board stops computing until something is sent again.
namespace facet
{
//==============================================================================
// A plain radix-2 FFT on split real / imaginary arrays.
struct Fft
{
    int n = 0;
    std::vector<int> rev;
    std::vector<float> cs, sn;

    void init (int N)
    {
        n = N; int lg = 0; while ((1 << lg) < N) ++lg;
        rev.assign ((size_t) N, 0);
        for (int i = 0; i < N; ++i) { int r = 0; for (int b = 0; b < lg; ++b) if (i & (1 << b)) r |= 1 << (lg - 1 - b); rev[(size_t) i] = r; }
        cs.resize ((size_t) N / 2); sn.resize ((size_t) N / 2);
        for (int k = 0; k < N / 2; ++k) { const double a = -2.0 * juce::MathConstants<double>::pi * k / N; cs[(size_t) k] = (float) std::cos (a); sn[(size_t) k] = (float) std::sin (a); }
    }

    void run (float* re, float* im, bool inverse) const
    {
        for (int i = 0; i < n; ++i) { const int r = rev[(size_t) i]; if (i < r) { std::swap (re[i], re[r]); std::swap (im[i], im[r]); } }
        for (int len = 2; len <= n; len <<= 1)
        {
            const int half = len / 2, step = n / len;
            for (int i = 0; i < n; i += len)
                for (int j = 0; j < half; ++j)
                {
                    const float wr = cs[(size_t) (j * step)], wi = inverse ? -sn[(size_t) (j * step)] : sn[(size_t) (j * step)];
                    const int a = i + j, b = a + half;
                    const float xr = re[b] * wr - im[b] * wi, xi = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
                }
        }
        if (inverse) { const float s = 1.f / (float) n; for (int i = 0; i < n; ++i) { re[i] *= s; im[i] *= s; } }
    }
};

//==============================================================================
// Zero-latency convolution of a stereo signal with a stereo room (left with left, right with right — the browser's
// ConvolverNode for a 2-channel response). Three parts: the first 128 taps directly, taps 128…4095 in 128-sample FFT
// blocks, the rest in 2048-sample FFT blocks. 0.33.0: that last part starts two blocks in, so each block's work has 2048 samples to
// get done and is dealt out in 16 small pieces (before, one 4096-sample block was computed at once every 0.09 s — a spike that could
// miss the deadline and crackle, although the average load was low). Left and right share one complex FFT (left real, right imaginary).
// Built on the message thread (it allocates); the audio thread only runs process().
struct ConvInst
{
    static constexpr int H = 128, B1 = 128, N1 = 256, T1 = 4096, B2 = 2048, N2 = 4096, M1 = N1 / 2 + 1, M2 = N2 / 2 + 1;

    const Fft* f1 = nullptr; const Fft* f2 = nullptr;
    int K1 = 0, K2 = 0;
    std::vector<float> headRev[2];                 // first H taps, reversed
    std::vector<float> h1r[2], h1i[2], h2r[2], h2i[2];
    // state
    std::vector<float> hist[2]; int hpos = 0;
    std::vector<float> in1[2], in2[2];             // [previous block, current block]
    std::vector<float> x1r[2], x1i[2], x2r[2], x2i[2]; int r1 = 0, r2 = 0;
    std::vector<float> o1[2], o2[2];
    std::vector<float> wr, wi;                     // scratch (N1)
    std::vector<float> vr, vi, a2[4], n2[2];       // the long part's own scratch, sums and finished block
    int job = 0; bool jobLive = false;
    int p1 = 0, p2 = 0;
    bool any1 = false, any2 = false;

    // `ir`: the room at `rate` (already resampled), `scale`: the browser's normalisation
    void build (const std::vector<float> ir[2], float scale, const Fft& F1, const Fft& F2)
    {
        f1 = &F1; f2 = &F2;
        const int len = (int) ir[0].size();
        K1 = juce::jlimit (0, (T1 - H) / B1, (len - H + B1 - 1) / B1);
        K2 = len > T1 ? (len - T1 + B2 - 1) / B2 : 0;
        wr.assign ((size_t) N2, 0.f); wi.assign ((size_t) N2, 0.f);
        vr.assign ((size_t) N2, 0.f); vi.assign ((size_t) N2, 0.f);
        for (auto& a : a2) a.assign ((size_t) M2, 0.f);
        for (auto& a : n2) a.assign ((size_t) B2, 0.f);
        for (auto& a : acc) a.assign ((size_t) M1, 0.f);
        for (int c = 0; c < 2; ++c)
        {
            auto tap = [&] (int k) { return k < len ? ir[c][(size_t) k] * scale : 0.f; };
            headRev[c].assign ((size_t) H, 0.f);
            for (int j = 0; j < H; ++j) headRev[c][(size_t) (H - 1 - j)] = tap (j);
            h1r[c].assign ((size_t) (K1 * M1), 0.f); h1i[c].assign ((size_t) (K1 * M1), 0.f);
            for (int k = 0; k < K1; ++k)
            {
                std::fill (wr.begin(), wr.begin() + N1, 0.f); std::fill (wi.begin(), wi.begin() + N1, 0.f);
                for (int j = 0; j < B1; ++j) wr[(size_t) j] = tap (H + k * B1 + j);
                F1.run (wr.data(), wi.data(), false);
                for (int b = 0; b < M1; ++b) { h1r[c][(size_t) (k * M1 + b)] = wr[(size_t) b]; h1i[c][(size_t) (k * M1 + b)] = wi[(size_t) b]; }
            }
            h2r[c].assign ((size_t) (K2 * M2), 0.f); h2i[c].assign ((size_t) (K2 * M2), 0.f);
            for (int k = 0; k < K2; ++k)
            {
                std::fill (wr.begin(), wr.end(), 0.f); std::fill (wi.begin(), wi.end(), 0.f);
                for (int j = 0; j < B2; ++j) wr[(size_t) j] = tap (T1 + k * B2 + j);
                F2.run (wr.data(), wi.data(), false);
                for (int b = 0; b < M2; ++b) { h2r[c][(size_t) (k * M2 + b)] = wr[(size_t) b]; h2i[c][(size_t) (k * M2 + b)] = wi[(size_t) b]; }
            }
            hist[c].assign ((size_t) (2 * H), 0.f);
            in1[c].assign ((size_t) (2 * B1), 0.f); in2[c].assign ((size_t) (2 * B2), 0.f);
            x1r[c].assign ((size_t) (juce::jmax (1, K1) * M1), 0.f); x1i[c].assign ((size_t) (juce::jmax (1, K1) * M1), 0.f);
            x2r[c].assign ((size_t) (juce::jmax (1, K2) * M2), 0.f); x2i[c].assign ((size_t) (juce::jmax (1, K2) * M2), 0.f);
            o1[c].assign ((size_t) B1, 0.f); o2[c].assign ((size_t) B2, 0.f);
        }
    }

    // adds g × (x ⊛ room) to outL/outR
    void process (const float* inL, const float* inR, float* outL, float* outR, int n, const float* gain)
    {
        for (int i = 0; i < n; ++i)
        {
            const float x[2] = { inL[i], inR[i] };
            float y[2];
            for (int c = 0; c < 2; ++c)
            {
                float* h = hist[c].data();
                h[hpos] = x[c]; h[hpos + H] = x[c];
                const float* w = h + hpos + 1; const float* k = headRev[c].data();
                float s = 0;
                for (int j = 0; j < H; ++j) s += k[j] * w[j];
                y[c] = s + o1[c][(size_t) p1] + o2[c][(size_t) p2];
                in1[c][(size_t) (B1 + p1)] = x[c]; in2[c][(size_t) (B2 + p2)] = x[c];
            }
            hpos = (hpos + 1) % H;
            outL[i] += y[0] * gain[i]; outR[i] += y[1] * gain[i];
            ++p2;
            if (++p1 == B1)
            {
                p1 = 0; stage1();
                if (p2 == B2) { p2 = 0; if (K2 > 0) kick(); }
                else if (K2 > 0) piece (++job);
            }
        }
    }

private:
    void stage1()
    {
        const int B = B1, N = N1, M = M1, K = K1;
        const Fft& F = *f1;
        auto* in = in1; auto* xr = x1r; auto* xi = x1i; auto* hr = h1r; auto* hi = h1i; auto* o = o1;
        int& r = r1;
        bool& any = any1;
        if (K == 0) { for (int c = 0; c < 2; ++c) std::copy (in[c].begin() + B, in[c].end(), in[c].begin()); return; }
        // is there anything in the frame (skip the work while silent)?
        bool live = false;
        for (int c = 0; c < 2 && ! live; ++c) for (int j = 0; j < 2 * B; ++j) if (in[c][(size_t) j] != 0.f) { live = true; break; }
        r = (r + 1) % K;
        if (live)
        {
            for (int j = 0; j < N; ++j) { wr[(size_t) j] = in[0][(size_t) j]; wi[(size_t) j] = in[1][(size_t) j]; }
            F.run (wr.data(), wi.data(), false);
            for (int b = 0; b < M; ++b)
            {
                const int nb = (N - b) % N;
                const float zr = wr[(size_t) b], zi = wi[(size_t) b], cr = wr[(size_t) nb], ci = -wi[(size_t) nb];   // conj(Z[N−b])
                xr[0][(size_t) (r * M + b)] = .5f * (zr + cr); xi[0][(size_t) (r * M + b)] = .5f * (zi + ci);
                // −0.5i (Z − conj Z')
                const float dr = zr - cr, di = zi - ci;
                xr[1][(size_t) (r * M + b)] = .5f * di; xi[1][(size_t) (r * M + b)] = -.5f * dr;
            }
            any = true;
        }
        else
            for (int c = 0; c < 2; ++c) { std::fill_n (xr[c].begin() + r * M, M, 0.f); std::fill_n (xi[c].begin() + r * M, M, 0.f); }
        for (int c = 0; c < 2; ++c) std::copy (in[c].begin() + B, in[c].end(), in[c].begin());
        if (! any) return;
        // Y = Σ X(newest − k) · H(k)
        std::fill (wr.begin(), wr.begin() + N, 0.f); std::fill (wi.begin(), wi.begin() + N, 0.f);
        std::vector<float>& accL = accBuf (0, M); std::vector<float>& accLi = accBuf (1, M);
        std::vector<float>& accR = accBuf (2, M); std::vector<float>& accRi = accBuf (3, M);
        std::fill_n (accL.begin(), M, 0.f); std::fill_n (accLi.begin(), M, 0.f); std::fill_n (accR.begin(), M, 0.f); std::fill_n (accRi.begin(), M, 0.f);
        bool nonzero = false;
        for (int k = 0; k < K; ++k)
        {
            const int xs = ((r - k + K) % K) * M, hs = k * M;
            for (int c = 0; c < 2; ++c)
            {
                const float* ar = xr[c].data() + xs; const float* ai = xi[c].data() + xs;
                const float* br = hr[c].data() + hs; const float* bi = hi[c].data() + hs;
                float* yR = (c == 0 ? accL : accR).data(); float* yI = (c == 0 ? accLi : accRi).data();
                for (int b = 0; b < M; ++b) { yR[b] += ar[b] * br[b] - ai[b] * bi[b]; yI[b] += ar[b] * bi[b] + ai[b] * br[b]; }
            }
        }
        for (int b = 0; b < M; ++b) if (accL[(size_t) b] != 0.f || accR[(size_t) b] != 0.f || accLi[(size_t) b] != 0.f || accRi[(size_t) b] != 0.f) { nonzero = true; break; }
        if (! nonzero) { any = false; for (int c = 0; c < 2; ++c) std::fill (o[c].begin(), o[c].end(), 0.f); return; }
        // W = YL + i·YR over the full spectrum, then one inverse FFT: real = left, imaginary = right
        for (int b = 0; b < M; ++b)
        {
            const float lr = accL[(size_t) b], li = accLi[(size_t) b], rr = accR[(size_t) b], ri = accRi[(size_t) b];
            wr[(size_t) b] = lr - ri; wi[(size_t) b] = li + rr;
            if (b > 0 && b < N / 2) { wr[(size_t) (N - b)] = lr + ri; wi[(size_t) (N - b)] = -li + rr; }   // conj(YL) + i·conj(YR)
        }
        F.run (wr.data(), wi.data(), true);
        for (int j = 0; j < B; ++j) { o[0][(size_t) j] = wr[(size_t) (B + j)]; o[1][(size_t) j] = wi[(size_t) (B + j)]; }
    }

    std::vector<float> acc[4];
    std::vector<float>& accBuf (int k, int) { return acc[k]; }

    // the long part: a 2048-sample block is complete → take the block finished in the meantime, set up the next one
    void kick()
    {
        for (int c = 0; c < 2; ++c) std::swap (o2[c], n2[c]);
        jobLive = false;
        for (int c = 0; c < 2 && ! jobLive; ++c) for (int j = 0; j < N2; ++j) if (in2[c][(size_t) j] != 0.f) { jobLive = true; break; }
        if (jobLive) { std::copy (in2[0].begin(), in2[0].end(), vr.begin()); std::copy (in2[1].begin(), in2[1].end(), vi.begin()); }
        for (int c = 0; c < 2; ++c) std::copy (in2[c].begin() + B2, in2[c].end(), in2[c].begin());
        r2 = (r2 + 1) % K2; job = 0;
    }

    // … and its work in 15 pieces, one every 128 samples: 1 forward FFT, 2–14 the products, 15 inverse FFT
    void piece (int q)
    {
        constexpr int M = M2, N = N2;
        if (q == 1)
        {
            float* X[4] = { x2r[0].data() + r2 * M, x2i[0].data() + r2 * M, x2r[1].data() + r2 * M, x2i[1].data() + r2 * M };
            if (jobLive)
            {
                f2->run (vr.data(), vi.data(), false);
                for (int b = 0; b < M; ++b)
                {
                    const int nb = (N - b) % N;
                    const float zr = vr[(size_t) b], zi = vi[(size_t) b], cr = vr[(size_t) nb], ci = -vi[(size_t) nb], dr = zr - cr, di = zi - ci;
                    X[0][b] = .5f * (zr + cr); X[1][b] = .5f * (zi + ci); X[2][b] = .5f * di; X[3][b] = -.5f * dr;
                }
                any2 = true;
            }
            else for (auto* x : X) std::fill_n (x, M, 0.f);
            for (auto& a : a2) std::fill (a.begin(), a.end(), 0.f);
            return;
        }
        if (! any2) { if (q == 15) for (auto& a : n2) std::fill (a.begin(), a.end(), 0.f); return; }
        if (q <= 14)
        {
            for (int k = K2 * (q - 2) / 13; k < K2 * (q - 1) / 13; ++k)
            {
                const int xs = ((r2 - k + K2) % K2) * M, hs = k * M;
                for (int c = 0; c < 2; ++c)
                {
                    const float* ar = x2r[c].data() + xs; const float* ai = x2i[c].data() + xs;
                    const float* br = h2r[c].data() + hs; const float* bi = h2i[c].data() + hs;
                    float* yR = a2[2 * c].data(); float* yI = a2[2 * c + 1].data();
                    for (int b = 0; b < M; ++b) { yR[b] += ar[b] * br[b] - ai[b] * bi[b]; yI[b] += ar[b] * bi[b] + ai[b] * br[b]; }
                }
            }
            return;
        }
        bool nonzero = false;
        for (int b = 0; b < M && ! nonzero; ++b) for (auto& a : a2) if (a[(size_t) b] != 0.f) { nonzero = true; break; }
        if (! nonzero) { any2 = false; for (auto& a : n2) std::fill (a.begin(), a.end(), 0.f); return; }
        std::fill (vr.begin(), vr.end(), 0.f); std::fill (vi.begin(), vi.end(), 0.f);
        for (int b = 0; b < M; ++b)
        {
            const float lr = a2[0][(size_t) b], li = a2[1][(size_t) b], rr = a2[2][(size_t) b], ri = a2[3][(size_t) b];
            vr[(size_t) b] = lr - ri; vi[(size_t) b] = li + rr;
            if (b > 0 && b < N / 2) { vr[(size_t) (N - b)] = lr + ri; vi[(size_t) (N - b)] = -li + rr; }
        }
        f2->run (vr.data(), vi.data(), true);
        std::copy (vr.begin() + B2, vr.end(), n2[0].begin()); std::copy (vi.begin() + B2, vi.end(), n2[1].begin());
    }
};

// The browser's WaveShaper with oversample '2x' (Chromium's UpSampler / DownSampler: a 128-tap Blackman-windowed sinc for the
// in-between samples, a 256-tap half-band filter on the way down; 128 samples of delay in all). Measured against the browser
// with the SHRED curve at high drive: within 2e−5.
// (v0.19.0: the same maths with the kernels reversed and the odd samples kept apart, so each filter is one contiguous dot
// product the compiler can vectorise — about 4× faster; differences ~1e−7)
struct OsK
{
    float up[128] {}, dn[128] {}, upR[128] {}, dnR[128] {};
    OsK()
    {
        const double a = .16, a0 = .5 * (1 - a), a1 = .5, a2 = .5 * a, pi = juce::MathConstants<double>::pi;
        for (int i = 0; i < 128; ++i)
        {
            const double sx = pi * (i - 64 + .5), sinc = sx == 0 ? 1.0 : std::sin (sx) / sx, x = (i + .5) / 128;
            up[i] = (float) (sinc * (a0 - a1 * std::cos (2 * pi * x) + a2 * std::cos (4 * pi * x)));
        }
        for (int i = 1; i < 256; i += 2)
        {
            const double sx = .5 * pi * (i - 128); double sinc = sx == 0 ? 1.0 : std::sin (sx) / sx; sinc *= .5; const double x = i / 256.0;
            dn[(i - 1) / 2] = (float) (sinc * (a0 - a1 * std::cos (2 * pi * x) + a2 * std::cos (4 * pi * x)));
        }
        for (int m = 0; m < 128; ++m) { upR[m] = up[127 - m]; dnR[m] = dn[127 - m]; }
    }
    static const OsK& get() { static OsK k; return k; }
    static inline float dot128 (const float* a, const float* b)
    {
        float s[8] {};
        for (int j = 0; j < 128; j += 8)
            for (int k = 0; k < 8; ++k) s[k] += a[j + k] * b[j + k];
        return ((s[0] + s[1]) + (s[2] + s[3])) + ((s[4] + s[5]) + (s[6] + s[7]));
    }
};
// the up-sampler: each input sample → the even (the input, 64 samples late) and the odd (128-tap sinc) sample
struct Up2
{
    float xb[256] {}; int xw = 0;
    inline void run (float x, float& ev, float& od)
    {
        xb[xw] = x; xb[xw + 128] = x;
        ev = xb[xw + 64];
        od = OsK::dot128 (OsK::get().upR, xb + xw + 1);
        xw = (xw + 1) & 127;
    }
};
// the down-sampler: a pair (even, odd) of 2× samples → one sample: ½ × the even 64 pairs back + the half-band filter on the odd ones
struct Dn2
{
    float ob[256] {}; int ow = 0; float eb[64] {}; int ew = 0;
    inline float run (float a, float b)
    {
        const float y = .5f * eb[ew] + OsK::dot128 (OsK::get().dnR, ob + ow);
        eb[ew] = a; ew = (ew + 1) & 63;
        ob[ow] = b; ob[ow + 128] = b; ow = (ow + 1) & 127;
        return y;
    }
};
struct Os2xShaper
{
    Up2 u; Dn2 d;
    template <typename Curve> float run (float x, Curve&& curve)
    {
        float e, o; u.run (x, e, o);
        return d.run (curve (e), curve (o));
    }
};
// DRIVE / FOLD curves as the screen makes them: 21 steps each, 1024 / 2048 points over −1…1, read with straight lines between (0.32.0)
struct ShapeTab
{
    std::vector<float> dr[21], fo[21];
    ShapeTab()
    {
        for (int k = 0; k <= 20; ++k)
        {
            dr[k].resize (1024); fo[k].resize (2048); const double K = 1 + k * 2, g = 1 + k * .35;
            for (int i = 0; i < 1024; ++i) dr[k][(size_t) i] = (float) (std::tanh (K * (i / 1023.0 * 2 - 1)) / std::tanh (K));
            for (int i = 0; i < 2048; ++i) fo[k][(size_t) i] = (float) std::sin ((i / 2047.0 * 2 - 1) * g * juce::MathConstants<double>::halfPi);
        }
    }
    static const ShapeTab& get() { static ShapeTab t; return t; }
    static inline float at (const std::vector<float>& c, float x)
    {
        const int N = (int) c.size(); const float v = (x + 1.f) * .5f * (float) (N - 1);
        if (! (v > 0)) return c[0]; if (v >= (float) (N - 1)) return c[(size_t) N - 1];
        const int k = (int) v; return c[(size_t) k] + (c[(size_t) k + 1] - c[(size_t) k]) * (v - (float) k);
    }
};
// WaveShaper oversample '4x': up 2× → up 2× → curve → down 2× → down 2×
struct Os4xShaper
{
    Up2 u1, u2; Dn2 d2, d1;
    template <typename Curve> float run (float x, Curve&& curve)
    {
        float e, o, a0, a1, b0, b1;
        u1.run (x, e, o);
        u2.run (e, a0, a1); u2.run (o, b0, b1);
        const float y0 = d2.run (curve (a0), curve (a1)), y1 = d2.run (curve (b0), curve (b1));
        return d1.run (y0, y1);
    }
};

//==============================================================================
// The browser's DynamicsCompressorNode (the Web Audio "dynamics compressor kernel"): 6 ms look-ahead, a static curve with a
// soft knee (k found by bisection), a detector with fast saturation release, attack / adaptive release computed every 32
// samples, a sine warp of the gain and the automatic make-up gain (full range gain ^ −0.6). Stereo shares one detector.
struct CompKernel
{
    static constexpr int kDiv = 32, kBuf = 1024, kMask = kBuf - 1;
    float buf[2][kBuf] {};
    int rd = 0, wr = 0, preFrames = -1, divPos = 0;
    float detectorAverage = 1, compressorGain = 1, maxAttackDiffDb = -1;   // at rest (the screen's compressor has been running in silence long before the first note)
    // per-division values
    float envelopeRate = 1, scaledDesired = 1, totalMul = 1, satReleaseFrames = 1;
    // static curve
    float dbThreshold = -1000, dbKnee = -1, ratio = -1, linearThreshold = 0, slope = 1, kneeThresholdDb = 0, kneeThreshold = 0, ykneeThresholdDb = 0, K = 1;

    static float d2l (float db) { return std::pow (10.f, .05f * db); }
    static float l2d (float x) { return 20.f * std::log10 (x); }
    float kneeCurve (float x, float k) const { if (x < linearThreshold) return x; return linearThreshold + (1 - std::exp (-k * (x - linearThreshold))) / k; }
    float saturate (float x, float k) const
    {
        if (x < kneeThreshold) return kneeCurve (x, k);
        const float xDb = l2d (x), yDb = ykneeThresholdDb + slope * (xDb - kneeThresholdDb);
        return d2l (yDb);
    }
    float slopeAt (float x, float k) const
    {
        if (x < linearThreshold) return 1;
        const float x2 = x * 1.001f, xDb = l2d (x), x2Db = l2d (x2), yDb = l2d (kneeCurve (x, k)), y2Db = l2d (kneeCurve (x2, k));
        return (y2Db - yDb) / (x2Db - xDb);
    }
    float kAtSlope (float desired) const
    {
        const float x = d2l (dbThreshold + dbKnee);
        float minK = .1f, maxK = 10000, k = 5;
        for (int i = 0; i < 15; ++i) { const float s = slopeAt (x, k); if (s < desired) maxK = k; else minK = k; k = std::sqrt (minK * maxK); }
        return k;
    }
    float curve (float th, float kn, float ra)
    {
        if (th != dbThreshold || kn != dbKnee || ra != ratio)
        {
            dbThreshold = th; linearThreshold = d2l (th); dbKnee = kn; ratio = ra; slope = 1 / ra;
            const float k = kAtSlope (1 / ra);
            kneeThresholdDb = th + kn; kneeThreshold = d2l (kneeThresholdDb); ykneeThresholdDb = l2d (kneeCurve (kneeThreshold, k));
            K = k;
        }
        return K;
    }

    // one division's envelope (the kernel's outer loop)
    void division (double sr, float th, float ra, float attack, float release, float post, float kn = 6.f)
    {
        const float k = curve (th, kn, ra);
        const float fullRangeGain = saturate (1, k);
        const float makeup = std::pow (1 / fullRangeGain, .6f);
        totalMul = post * makeup;   // dB post gain 0, effect blend 1
        const float attackFrames = juce::jmax (.001f, attack) * (float) sr, releaseFrames = (float) sr * release;
        satReleaseFrames = .0025f * (float) sr;
        const float y1 = releaseFrames * .09f, y2 = releaseFrames * .16f, y3 = releaseFrames * .42f, y4 = releaseFrames * .98f;
        const float kA = .9999999999999998f * y1 + 1.8432219684323923e-16f * y2 - 1.9373394351676423e-16f * y3 + 8.824516011816245e-18f * y4;
        const float kB = -1.5788320352845888f * y1 + 2.3305837032074286f * y2 - .9141194204840429f * y3 + .1623677525612032f * y4;
        const float kC = .5334142869106424f * y1 - 1.272736789213631f * y2 + .9258856042207512f * y3 - .18656310191776226f * y4;
        const float kD = .08783463138207234f * y1 - .1694162967925622f * y2 + .08588057951595272f * y3 - .00429891410546283f * y4;
        const float kE = -.042416883008123074f * y1 + .1115693827987602f * y2 - .09764676325265872f * y3 + .03218336823883186f * y4;
        if (! std::isfinite (detectorAverage)) detectorAverage = 1;
        const float desired = detectorAverage;
        scaledDesired = std::asin (desired) / juce::MathConstants<float>::halfPi;
        const bool releasing = scaledDesired > compressorGain;
        float diffDb = l2d (compressorGain / scaledDesired);
        if (releasing)
        {
            maxAttackDiffDb = -1;
            if (! std::isfinite (diffDb)) diffDb = -1;
            float x = juce::jlimit (-12.f, 0.f, diffDb); x = .25f * (x + 12);
            const float x2 = x * x, x3 = x2 * x, x4 = x2 * x2;
            const float rf = kA + kB * x + kC * x2 + kD * x3 + kE * x4;
            envelopeRate = d2l (5.f / rf);
        }
        else
        {
            if (! std::isfinite (diffDb)) diffDb = 1;
            if (maxAttackDiffDb == -1 || maxAttackDiffDb < diffDb) maxAttackDiffDb = diffDb;
            const float eff = juce::jmax (.5f, maxAttackDiffDb);
            envelopeRate = 1 - std::pow (.25f / eff, 1 / attackFrames);
        }
    }

    // th dB, ratio, attack s, release s, post (linear make-up after the node)
    void process (float* L, float* R, int n, double sr, float th, float ra, float attack, float release, float post, float kn = 6.f)
    {
        const int pf = juce::jmin (kBuf - 1, (int) (.006 * sr));
        if (pf != preFrames) { preFrames = pf; std::memset (buf, 0, sizeof (buf)); rd = 0; wr = pf; }
        const float k = curve (th, kn, ra);
        for (int i = 0; i < n; ++i)
        {
            if (divPos == 0) division (sr, th, ra, attack, release, post, kn);
            const float l = L[i], r = R[i];
            buf[0][wr] = l; buf[1][wr] = r;
            const float in = juce::jmax (std::abs (l), std::abs (r));
            const float shaped = saturate (in, k);
            const float att = in <= .0001f ? 1.f : shaped / in;
            float attDb = -l2d (att); attDb = juce::jmax (2.f, attDb);
            const float satRate = d2l (attDb / satReleaseFrames) - 1;
            const float rate = att > detectorAverage ? satRate : 1;
            detectorAverage += (att - detectorAverage) * rate;
            detectorAverage = juce::jmin (1.f, detectorAverage);
            if (! std::isfinite (detectorAverage)) detectorAverage = 1;
            if (envelopeRate < 1) compressorGain += (scaledDesired - compressorGain) * envelopeRate;
            else { compressorGain *= envelopeRate; compressorGain = juce::jmin (1.f, compressorGain); }
            const float g = std::sin (juce::MathConstants<float>::halfPi * compressorGain) * totalMul;
            L[i] = buf[0][rd] * g; R[i] = buf[1][rd] * g;
            rd = (rd + 1) & kMask; wr = (wr + 1) & kMask;
            if (++divPos == kDiv) divPos = 0;
        }
    }
};

//==============================================================================
// One effect in one slot of one board — its own state (delay lines, room, filter) and the slot's dry / wet levels.
struct FxProc
{
    enum { none = 0, delay = 1, reverb = 2, filter = 3, drive = 4, crush = 5, spring = 6, grain = 7, flanger = 8, multi = 9, tremolo = 10, comp = 11, graph = 12 };
    int type = none; double sr = 48000;
    // DRIVE / CRUSH: gain → 2× oversampled curve → low-pass → level;  SPRING: high-pass 180 → soft curve → the screen's tank → low-pass
    std::vector<float> curve; float curveKey = -1; Os2xShaper os[2]; float preG = 1, preGT = 1, outG = .6f, outGT = .6f; Biquad hp; bool shInit = false;
    // slot
    float dry = 1, wet = 0, dryT = 1, wetT = 0; bool inOn = false; juce::int64 tailEnd = -1; float wetTau = .02f;
    // DELAY
    std::vector<float> dl[2]; int dlN = 0, dlW = 0; float dlS = 0, dlST = 0, fb = 0, fbT = 0, lpF = 4500, lpFT = 4500; bool dlInit = false;
    float fbq[2][128] {}; int fbW = 0;   // the loop re-enters one browser render block (128 samples) late
    // REVERB
    std::vector<float> pd[2]; int pdN = 0, pdW = 0; float pre = 0, preT = 0; float tone = 12000, toneT = 12000;
    ConvInst* cv[2] { nullptr, nullptr }; float cg[2] { 0, 0 }, cgT[2] { 0, 0 }, cTau[2] { .05f, .35f }; juce::int64 oldUntil = -1; int cur = 0;
    // FILTER
    int ft = 1; float fF = 20000, fFT = 20000, fQ = 4, fQT = 4, lfoC = 0, lfoCT = 0, lfoHz = .5f; double ph = 0;
    Biquad bq; bool bqInit = false;
    // GRAIN (the screen's td-grain worklet): a 3 s ring, up to 40 grains (sine window, pan, slight pitch spread); FREEZE stops the writing
    struct Grain { double p = 0; int i = 0, len = 0; float pan = 0, r = 1; };
    std::vector<float> gb[2]; int gN = 0, gW = 0; Grain gr[40]; int nG = 0; juce::uint32 rng = 0x9e3779b9u;
    float gSize = .5f, gSizeT = .5f, gDens = .5f, gDensT = .5f, gSpr = .4f, gSprT = .4f, gPos = 0, gPosT = 0; bool gFz = false, gInit = false;
    inline float rnd() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (float) ((rng >> 8) * (1.0 / 16777216.0)); }
    // FLANGER: delay 5 ms ± (LFO × depth) with feedback, dry + delayed (in the browser's feedback cycle the delay is at least 128 samples)
    std::vector<float> fl[2]; float flq[2][128] {}; int flQw = 0; int flN = 0, flW = 0; double flPh = 0; float flHz = .5f, flHzT = .5f, flD = 0, flDT = 0, flFb = 0, flFbT = 0; bool flInit = false;

    // LPF / HPF / BPF: up to 4 cascaded biquads (the last one resonant), frequency and Q glide like setTargetAtTime(·, .02)
    Biquad mb[4]; int mbMode = 1, mbN = 0; float mbF = 350, mbFT = 1000, mbQ[4] { 1, 1, 1, 1 }, mbQT[4] { 1, 1, 1, 1 }; bool mbInit = false;
    // TREMOLO: level (1 − depth/2) + LFO × depth/2; the LFO is the browser's band-limited square / triangle / sine
    double trPh = 0; float trHz = 440, trHzT = 2, trD = .5f, trDT = 0; int trW = 2; bool trInit = false;
    // COMP: the browser's compressor (attack 5 ms, knee 6) and its make-up
    CompKernel ck; float ckTh = -24, ckThT = -24, ckRa = 12, ckRaT = 12, ckRl = .25f, ckRlT = .25f, ckMk = 1, ckMkT = 1; bool ckInit = false;

    // GRAPH (the circuit models TUBE AMP, 不死鳥ブルース, Poko-chin): the screen describes its own node graph — gains, biquads,
    // wave shapers (4× oversampled, their curves sent once), a DC offset and a compressor — and this plays it node for node
    struct GNode
    {
        int kind = 0, bt = 0, os = 4, pOff = 0, nP = 0; std::vector<int> ins; float cur[5] {}; bool init = false, bqInit = false;
        Biquad bq; std::shared_ptr<const std::vector<float>> cu; Os4xShaper o4[2]; Os2xShaper o2[2]; CompKernel ck; std::vector<float> buf;
    };
    std::vector<GNode> gn; std::vector<int> gOut, gMap; std::unique_ptr<std::atomic<float>[]> gT; int gTn = 0; Biquad gDc; bool gNoDc = false; std::vector<float> gIn;

    void init (int t, double rate)
    {
        type = t; sr = rate;
        if (t == delay) { dlN = (int) std::ceil (4.0 * rate) + 4; for (auto& d : dl) d.assign ((size_t) dlN, 0.f); }
        if (t == reverb) { pdN = (int) std::ceil (.5 * rate) + 4; for (auto& d : pd) d.assign ((size_t) pdN, 0.f); }
        if (t == drive || t == crush) curve.assign (2048, 0.f);
        if (t == spring) curve.assign (1024, 0.f);
        if (t == grain) { gN = (int) (rate * 3); for (auto& b : gb) b.assign ((size_t) gN, 0.f); }
        if (t == flanger) { flN = (int) std::ceil (.05 * rate) + 8; for (auto& b : fl) b.assign ((size_t) flN, 0.f); }
    }
};

//==============================================================================
// XY FX in the app (0.29.0, engine 26): the screen's XY pads put up to four effects each on a bus — the SEND return (b 0) or the
// FORGE bus between the master EQ and the master filter (b 1). Node for node like the browser's xuBuild / xpSet / busDuck:
//   bus in ─┬─ ×dry ─────────────────────────────────────────── (b 1: → master filter …)
//           └─ ×in → effect → ×out ──────────────────────────── (b 1: joins after the master filter, before MASTER FX)
// ECHO (delay ↔ low-pass −3.5 dB ↔ high-pass −3.5 dB ↔ feedback), REVERB (high-pass → low-pass → the screen's 2.6 s room),
// LPF / HPF, FLANGER (4 ms delay swept by a sine, fed back), CRUSH (the screen's curve, then a low-pass), GATE (a square LFO
// through a 160 Hz low-pass moves the level). The screen sends each param's target and time constant (its setTargetAtTime)
// whenever a pad moves; the app glides there from the moment the screen meant. What a loop
// feeds back comes one render block (128 samples) late, as measured in the browser.
struct XyUnit
{
    int key = -1, type = -1;
    float inT = 0, inTau = .01f, outT = 0, outTau = .03f, in = 0, out = 0;
    float pT[4] {}, pTau[4] { .03f, .03f, .03f, .03f }; double p[4] {};   // double: a float stops short of a slow glide's end
    float crushA = 12; double crushL = 0;
    Biquad b1, b2; double gf1 = -1, gq1 = -1, gf2 = -1, gq2 = -1;
    std::vector<float> dl[2]; int dw = 0;
    float zPrev[2] {};
    double ph = 0;
    ConvInst* room = nullptr;
};
struct XyBusDesc
{
    static constexpr int maxU = 12;
    float dryT = 1, dryTau = .01f; int nU = 0;
    struct U { int key = -1, type = -1; float inT = 0, inTau = .01f, outT = 0, outTau = .03f, pT[4] {}, pTau[4] { .03f, .03f, .03f, .03f }; float crushA = 12; ConvInst* room = nullptr; XyUnit* unit = nullptr; } u[maxU];
    double whenMs = 0;
};
struct XyBus
{
    static constexpr int maxU = XyBusDesc::maxU;
    XyUnit* u[maxU] {}; int nU = 0;                       // the units on the bus now
    std::map<int, std::unique_ptr<XyUnit>> own;   // every unit ever used (made on the message thread, kept: the audio thread never allocates)
    float dry = 1, dryT = 1, dryTau = .01f;
    double sr = 48000; bool live = false;
    std::vector<float> wL, wR, xL, xR, cL, cR, one;
    // pending desc from the message thread
    juce::SpinLock lock; XyBusDesc next; std::atomic<bool> dirty { false }; bool havePend = false; XyBusDesc pend; juce::int64 pendAt = 0;

    void prepare (double rate, int maxN)
    {
        sr = rate;
        for (auto* v : { &wL, &wR, &xL, &xR, &cL, &cR }) v->assign ((size_t) maxN, 0.f);
        one.assign ((size_t) maxN, 1.f);
        for (auto& o : own) size (*o.second);
        nU = 0; dry = dryT = 1; live = false; havePend = false;
    }
    void grow (int maxN) { for (auto* v : { &wL, &wR, &xL, &xR, &cL, &cR }) v->assign ((size_t) maxN, 0.f); one.assign ((size_t) maxN, 1.f); }
    void size (XyUnit& x) { for (auto& d : x.dl) d.assign ((size_t) (x.type == 0 || x.type == 4 ? (int) std::ceil (sr * (x.type == 0 ? 4.0 : .05)) + 136 : 1), 0.f); }
    // message thread: the unit (pad corner + effect) with its delay lines
    XyUnit* unitFor (int key, int type)
    {
        auto& p = own[key * 8 + type];
        if (p == nullptr) { p = std::make_unique<XyUnit>(); p->key = key; p->type = type; size (*p); }
        return p.get();
    }
    static float kf (double tau, double sr) { return (float) (1.0 - std::exp (-1.0 / (juce::jmax (1.0e-5, tau) * sr))); }
    static void defaults (XyUnit& x)
    {
        static const float D[7][4] = { { 0, .5f, 20000, 20 }, { 20000, 20, 0, 0 }, { 20000, .7f, 0, 0 }, { 10, .7f, 0, 0 }, { .5f, .002f, .5f, 0 }, { 20000, 0, 0, 0 }, { 440, 1, 0, 0 } };
        for (int k = 0; k < 4; ++k) x.p[k] = D[x.type][k];
        x.in = 0; x.out = 0; x.gf1 = x.gq1 = x.gf2 = x.gq2 = -1; x.b1 = Biquad(); x.b2 = Biquad(); x.zPrev[0] = x.zPrev[1] = 0; x.ph = 0; x.dw = 0;
        for (auto& d : x.dl) std::fill (d.begin(), d.end(), 0.f);
        x.crushA = 12; x.crushL = 0;
    }
    // message thread: the latest settings (applied at whenMs)
    void setNext (XyBusDesc d) { for (int k = 0; k < d.nU; ++k) d.u[k].unit = unitFor (d.u[k].key, d.u[k].type); const juce::SpinLock::ScopedLockType sl (lock); next = d; dirty.store (true); }

    void apply (const XyBusDesc& d)
    {
        XyUnit* old[maxU]; const int nOld = nU;
        for (int k = 0; k < nOld; ++k) old[k] = u[k];
        nU = 0;
        for (int k = 0; k < d.nU && nU < maxU; ++k)
        {
            const auto& D = d.u[k]; if (D.unit == nullptr) continue;
            auto& x = *D.unit;
            bool was = false; for (int j = 0; j < nOld; ++j) was |= old[j] == D.unit;
            if (! was) defaults (x);   // plugged in anew: starts from the node defaults, like a freshly built one
            x.inT = D.inT; x.inTau = D.inTau; x.outT = D.outT; x.outTau = D.outTau;
            for (int j = 0; j < 4; ++j) { x.pT[j] = D.pT[j]; x.pTau[j] = D.pTau[j]; }
            if (x.type == 5) x.crushL = std::pow (2.0, (double) std::lround (16.0 - D.crushA * 14.0) - 1);
            x.room = D.room;
            u[nU++] = D.unit;
        }
        dryT = d.dryT; dryTau = d.dryTau;
        live = true;
    }

    // audio thread: take a new desc (when it is due) — call at the block start with the block's sample span
    template <typename TS> void poll (juce::int64 now, int n, TS&& toSample)
    {
        if (dirty.load())
        {
            const juce::SpinLock::ScopedTryLockType sl (lock);
            if (sl.isLocked()) { pend = next; havePend = true; pendAt = toSample (next.whenMs); dirty.store (false); }
        }
        (void) now; (void) n;
    }

    static inline float rd (const std::vector<float>& d, int w, double delay)   // linear interpolation `delay` samples back from w
    {
        const int N = (int) d.size(); double r = w - delay; while (r < 0) r += N;
        const int i0 = (int) r; const float f = (float) (r - i0); const int i1 = (i0 + 1) % N;
        return d[(size_t) i0] + (d[(size_t) i1] - d[(size_t) i0]) * f;
    }

    // in place: L/R = dry × in; W (wet) gets the effects. Returns false when the bus is idle (L/R untouched, W zero).
    bool process (float* L, float* R, float* WL, float* WR, int n, juce::int64 now)
    {
        std::fill_n (WL, n, 0.f); std::fill_n (WR, n, 0.f);
        if (! live && ! havePend) return false;
        if (nU == 0 && ! havePend && dry == 1.f && dryT == 1.f) return false;
        int i0 = 0;
        while (i0 < n)
        {
            int e = n;
            if (havePend) { const juce::int64 at = pendAt - now; if (at <= i0) { apply (pend); havePend = false; continue; } if (at < n) e = (int) at; }
            seg (L + i0, R + i0, WL + i0, WR + i0, e - i0);
            i0 = e;
        }
        return true;
    }

    void seg (float* L, float* R, float* WL, float* WR, int n)
    {
        if (n <= 0) return;
        const double rate = sr;
        float* xl = xL.data(); float* xr = xR.data();
        std::copy_n (L, n, xl); std::copy_n (R, n, xr);
        // dry
        { const float k = kf (dryTau, rate); for (int i = 0; i < n; ++i) { L[i] *= dry; R[i] *= dry; dry += (dryT - dry) * k; } if (std::abs (dry - dryT) < 1.0e-6f) dry = dryT; }
        auto& O = ChromeOsc::get();
        for (int q = 0; q < nU; ++q)
        {
            auto& x = *u[q]; if (x.type < 0) continue;
            const float ki = kf (x.inTau, rate), ko = kf (x.outTau, rate);
            double kp[4]; for (int j = 0; j < 4; ++j) kp[j] = 1.0 - std::exp (-1.0 / (juce::jmax (1.0e-5, (double) x.pTau[j]) * rate));
            if (x.in == 0 && x.inT == 0 && x.out == 0 && x.outT == 0 && x.type != 0 && x.type != 1 && x.type != 4) continue;
            float* yl = wL.data(); float* yr = wR.data();
            for (int i = 0; i < n; ++i)
            {
                const float a = xl[i] * x.in, b = xr[i] * x.in;
                float oa = 0, ob = 0;
                // biquad coefficients follow their params every 32 samples (k-rate-like)
                const bool up = (i & 31) == 0;
                switch (x.type)
                {
                    case 0: {   // ECHO: p0 delay s, p1 feedback, p2 low-pass Hz, p3 high-pass Hz
                        if (up) { if (x.gf1 != x.p[2]) { x.gf1 = x.p[2]; x.b1.set (1, x.p[2], -3.5, rate); } if (x.gf2 != x.p[3]) { x.gf2 = x.p[3]; x.b2.set (2, x.p[3], -3.5, rate); } }
                        const double dS = juce::jlimit (0.0, (double) x.dl[0].size() - 132, (double) x.p[0] * rate);
                        const float d0 = rd (x.dl[0], x.dw, dS), d1 = rd (x.dl[1], x.dw, dS);
                        const float z0 = x.b2.run (0, x.b1.run (0, d0)), z1 = x.b2.run (1, x.b1.run (1, d1));
                        // the browser feeds a loop back one render block (128 samples) late: measured
                        { const int S2 = (x.dw + 128) % (int) x.dl[0].size(); x.dl[0][(size_t) x.dw] += a; x.dl[1][(size_t) x.dw] += b; x.dl[0][(size_t) S2] = z0 * (float) x.p[1]; x.dl[1][(size_t) S2] = z1 * (float) x.p[1]; }
                        x.dw = (x.dw + 1) % (int) x.dl[0].size();
                        oa = z0; ob = z1; break; }
                    case 1: {   // REVERB: p0 low-pass, p1 high-pass (Q 1 dB) → room (after the loop)
                        if (up) { if (x.gf1 != x.p[0]) { x.gf1 = x.p[0]; x.b1.set (1, x.p[0], 1, rate); } if (x.gf2 != x.p[1]) { x.gf2 = x.p[1]; x.b2.set (2, x.p[1], 1, rate); } }
                        oa = x.b1.run (0, x.b2.run (0, a)); ob = x.b1.run (1, x.b2.run (1, b)); break; }
                    case 2: case 3: {   // LPF / HPF: p0 Hz, p1 Q (dB)
                        if (up && (x.gf1 != x.p[0] || x.gq1 != x.p[1])) { x.gf1 = x.p[0]; x.gq1 = x.p[1]; x.b1.set (x.type == 2 ? 1 : 2, x.p[0], x.p[1], rate); }
                        oa = x.b1.run (0, a); ob = x.b1.run (1, b); break; }
                    case 4: {   // FLANGER: p0 LFO Hz, p1 depth s, p2 feedback; 4 ms + depth × sine
                        const double dS = juce::jlimit (0.0, (double) x.dl[0].size() - 132, (.004 + x.p[1] * std::sin (juce::MathConstants<double>::twoPi * x.ph)) * rate);
                        x.ph += x.p[0] / rate; x.ph -= std::floor (x.ph);
                        const float d0 = rd (x.dl[0], x.dw, dS), d1 = rd (x.dl[1], x.dw, dS);
                        { const int S2 = (x.dw + 128) % (int) x.dl[0].size(); x.dl[0][(size_t) x.dw] += a; x.dl[1][(size_t) x.dw] += b; x.dl[0][(size_t) S2] = d0 * (float) x.p[2]; x.dl[1][(size_t) S2] = d1 * (float) x.p[2]; }
                        x.dw = (x.dw + 1) % (int) x.dl[0].size();
                        oa = d0; ob = d1; break; }
                    case 5: {   // CRUSH: curve, then low-pass p0 (Q 1 dB)
                        if (up && x.gf1 != x.p[0]) { x.gf1 = x.p[0]; x.b1.set (1, x.p[0], 1, rate); }
                        const int N = 8192; const double cl = x.crushL;   // the screen's crushCurve (8192 points), read like a WaveShaper
                        auto pt = [cl] (int k) { const double v = k / 8191.0 * 2 - 1; return (float) juce::jlimit (-1.0, 1.0, (std::floor (v * cl) + .5) / cl); };
                        auto cv = [&] (float v) { const float t = (v + 1.f) * .5f * (float) (N - 1); if (t <= 0) return pt (0); if (t >= (float) (N - 1)) return pt (N - 1); const int k = (int) t; const float c0 = pt (k); return c0 + (pt (k + 1) - c0) * (t - (float) k); };
                        oa = x.b1.run (0, cv (a)); ob = x.b1.run (1, cv (b)); break; }
                    case 6: {   // GATE: level p1 + p2 × lowpass160(square at p0 Hz)
                        if (x.gf1 < 0) { x.gf1 = 1; x.b1.set (1, 160, 1, rate); }
                        int r1, r2; float fac; ChromeOsc::prep (x.p[0], rate, r1, r2, fac);
                        const float sq = O.value (2, r1, r2, fac, x.ph); x.ph += x.p[0] / rate; x.ph -= std::floor (x.ph);
                        const float g = (float) (x.p[1] + x.p[2] * x.b1.run (0, sq));
                        oa = a * g; ob = b * g; break; }
                    default: break;
                }
                yl[i] = oa; yr[i] = ob;
                x.in += (x.inT - x.in) * ki;   // after use: at the event itself the browser still has the old value
                for (int j = 0; j < 4; ++j) x.p[j] += (x.pT[j] - x.p[j]) * kp[j];
            }
            if (x.type == 1)   // the room, then × out
            {
                std::fill_n (cL.data(), n, 0.f); std::fill_n (cR.data(), n, 0.f);
                if (x.room != nullptr) x.room->process (yl, yr, cL.data(), cR.data(), n, one.data());
                std::copy_n (cL.data(), n, yl); std::copy_n (cR.data(), n, yr);
            }
            for (int i = 0; i < n; ++i) { WL[i] += yl[i] * x.out; WR[i] += yr[i] * x.out; x.out += (x.outT - x.out) * ko; }
        }
    }
};

struct FxSlotPlan { FxProc* proc = nullptr; int type = 0; bool on = false; float m = 0, tail = 0; float p[5] {}; ConvInst* ir = nullptr; int src[33] {}; int nSrc = 0; };
struct FxBoardRt
{
    float inG = 1; juce::int64 quiet = 0; bool asleep = false;
    // v0.30.0 a cable back into the strip's IN (SI): ×0.45 → 12 ms → low-pass 6 k → the board's IN; the browser feeds a loop back one render block (128) late
    std::vector<float> fb[2]; int fw = 0; Biquad fq; double fsr = 0; bool fOn = false;
    void fbPrep (double sr) { if (fb[0].empty()) for (auto& x : fb) x.assign (16384, 0.f); if (fsr != sr) { fsr = sr; fq.set (1, 6000, 1, sr); } }
    void fbAdd (float* L, float* R, int n) { const int D = juce::jmax (n, (int) std::lround (.012 * fsr) + 128); for (int i = 0; i < n; ++i) { const size_t r = (size_t) ((fw + i - D) & 16383); L[i] += fq.run (0, fb[0][r]); R[i] += fq.run (1, fb[1][r]); } }
    void fbPut (const float* L, const float* R, int n) { for (int i = 0; i < n; ++i) { fb[0][(size_t) fw] = L[i] * .45f; fb[1][(size_t) fw] = R[i] * .45f; fw = (fw + 1) & 16383; } }
};
struct FxBoardPlan { int id = -1; FxBoardRt* rt = nullptr; int nSlots = 0; FxSlotPlan s[32]; int nBays = 0; int bay[8][33] {}; int bayN[8] {}; float bayG = 1; int fs[33] {}; int nF = 0; };   // fs: what goes back into the strip
struct FxPlan { bool on = true, kill = false; int nBoards = 0; FxBoardPlan b[8]; int gen = 0; bool hasM = false; FxBoardPlan m; };   // m: the MASTER FX board (app 0.19.0)

//==============================================================================
class FxHost
{
public:
    static constexpr int maxBoards = 8, maxSlots = 32;   // 16 since 0.24.0 (a coloured cable is a slot of its own), 32 since 0.29.0

    FxHost() { F1.init (ConvInst::N1); F2.init (ConvInst::N2); resetTrackBoards(); }

    // message thread (or before the device starts)
    void prepare (double rate, int maxBlock)
    {
        {
            const std::lock_guard<std::mutex> bl (buildMx);
            if (rate != sr) { procs.clear(); rooms.clear(); boardsRt.clear(); }
            sr = rate; mb = juce::jmax (64, maxBlock);
            for (auto& b : bufs) b.assign ((size_t) (2 * mb), 0.f);
            for (auto& b : sbuf) b.assign ((size_t) (2 * mb), 0.f);
            gainBuf.assign ((size_t) mb, 0.f);
            clipDl[0].assign (512, 0.f); clipDl[1].assign (512, 0.f);
            act = FxPlan(); actOk = false; ret = 1; byp = 0; retPeak = 0; offSince = -1; retClosed = false;
        }
        if (lastVar.isObject() && getBuf) build (lastVar);
    }

    // facetNatFx {on, kill, b:[{id, g, s:[{k, t, on, m, tail, src:[…], p:[…], ir}], o:[[src…]…]}]}
    //   t: 1 DELAY p=[seconds, feedback, toneHz] · 2 REVERB p=[preDelaySec, toneHz] + ir (sample id) · 3 FILTER p=[1 LP | 2 HP, Hz, Q dB, LFO cents, LFO Hz] · 0 pass
    //      4 DRIVE · 5 CRUSH · 6 SPRING (0.12.0) · 7 GRAIN p=[size, density, spray, freeze, position] · 8 FLANGER p=[LFO Hz, depth s, feedback] (0.21.0)
    //      9 LPF/HPF/BPF p=[mode, stages, Hz, Q last, Q others] · 10 TREMOLO p=[Hz, depth, wave] · 11 COMP p=[threshold, ratio, release s, make-up] (0.22.0)
    //      12 GRAPH (the circuit models) g={sig, n, e} — see makeGraph (0.23.0)
    //   src: −1 = the board's IN, j = the j-th slot of this list (slots come in signal order)
    void setPlan (const juce::var& v, std::function<const SampleBuf* (int)> buf)
    {
        getBuf = std::move (buf); lastVar = v;
        build (v);
    }

    int boardOf (int t) const { return t >= 0 && t < 128 ? trackBoard[t].load() : -1; }
    void setTrackBoard (int t, int id) { if (t >= 0 && t < 128) trackBoard[t].store (id); }

    // audio thread: sends[t] (stereo, n) for each track that sent something this block; L/R: the mix before the master
    void render (const float* const* sendL, const float* const* sendR, const int* sendBoard, int nSend, float* L, float* R, int n, juce::int64 now, XyBus* xyS = nullptr)
    {
        if (dirty.load())
        {
            const juce::SpinLock::ScopedTryLockType sl (lock);
            if (sl.isLocked()) { apply (next, now); act = next; actOk = true; dirty.store (false); }
        }
        if (! actOk) return;
        n = juce::jmin (n, mb);
        const double rate = sr;
        const float k02 = cf (.02, rate);
        float* cL = bufs[0].data(); float* cR = cL + mb;   // chain (all boards)
        float* yL = bufs[1].data(); float* yR = yL + mb;   // bypass (all sends)
        std::fill_n (cL, n, 0.f); std::fill_n (cR, n, 0.f); std::fill_n (yL, n, 0.f); std::fill_n (yR, n, 0.f);
        bool anySend = false;
        for (int k = 0; k < nSend; ++k) { juce::FloatVectorOperations::add (yL, sendL[k], n); juce::FloatVectorOperations::add (yR, sendR[k], n); anySend = true; }

        for (int bi = 0; bi < act.nBoards; ++bi)
        {
            auto& B = act.b[bi]; auto* rt = B.rt; if (rt == nullptr) continue;
            float* iL = bufs[2].data(); float* iR = iL + mb;
            std::fill_n (iL, n, 0.f); std::fill_n (iR, n, 0.f);
            bool in = false;
            for (int k = 0; k < nSend; ++k) if (sendBoard[k] == B.id) { juce::FloatVectorOperations::add (iL, sendL[k], n); juce::FloatVectorOperations::add (iR, sendR[k], n); in = true; }
            if (B.nF > 0 && ! rt->asleep) { rt->fbAdd (iL, iR, n); in = in || rt->quiet < (juce::int64) rate; }
            const float inT = act.on ? 1.f : 0.f;
            if (in) for (int i = 0; i < n; ++i) { rt->inG += (inT - rt->inG) * k02; iL[i] *= rt->inG; iR[i] *= rt->inG; }
            else rt->inG = rt->inG + (inT - rt->inG) * (1.f - std::pow (1.f - k02, (float) n));
            if (! in && rt->asleep) continue;
            if (in) { rt->asleep = false; if (B.nF == 0) rt->quiet = 0; }
            // slots in signal order
            for (int si = 0; si < B.nSlots; ++si)
            {
                auto& P = B.s[si];
                float* sL = sbuf[si].data(); float* sR = sL + mb;
                std::fill_n (sL, n, 0.f); std::fill_n (sR, n, 0.f);
                for (int q = 0; q < P.nSrc; ++q)
                {
                    const int s = P.src[q];
                    const float* a = s < 0 ? iL : (s < si ? sbuf[s].data() : nullptr);
                    if (a == nullptr) continue;
                    juce::FloatVectorOperations::add (sL, a, n); juce::FloatVectorOperations::add (sR, a + mb, n);
                }
                runSlot (P, sL, sR, n, now);
            }
            // bays → board out
            float* oL = bufs[11].data(); float* oR = oL + mb;
            std::fill_n (oL, n, 0.f); std::fill_n (oR, n, 0.f);
            for (int o = 0; o < B.nBays; ++o)
                for (int q = 0; q < B.bayN[o]; ++q)
                {
                    const int s = B.bay[o][q];
                    const float* a = s < 0 ? iL : (s < B.nSlots ? sbuf[s].data() : nullptr);
                    if (a == nullptr) continue;
                    juce::FloatVectorOperations::addWithMultiply (oL, a, B.bayG, n); juce::FloatVectorOperations::addWithMultiply (oR, a + mb, B.bayG, n);
                }
            float pk = 0;
            for (int i = 0; i < n; ++i) pk = juce::jmax (pk, std::abs (oL[i]), std::abs (oR[i]));
            if (B.nF > 0) fbSum (B, *rt, iL, n);
            if ((! in || B.nF > 0) && pk < 1.0e-5f) { rt->quiet += n; if (rt->quiet > (juce::int64) (2 * rate)) rt->asleep = true; }
            else rt->quiet = 0;
            juce::FloatVectorOperations::add (cL, oL, n); juce::FloatVectorOperations::add (cR, oR, n);
        }

        // return: level (trails / kill) → soft safety clip (the browser oversamples it 2×: 128 samples later) ; bypass path
        float chainPk = 0;
        for (int i = 0; i < n; ++i) chainPk = juce::jmax (chainPk, std::abs (cL[i]), std::abs (cR[i]));
        retPeak = juce::jmax (retPeak * (float) std::pow (.5, n / (.05 * rate)), chainPk);
        float retT = 1, retTau = .02f;
        if (! act.on)
        {
            if (act.kill) { retT = 0; retTau = .008f; }
            else
            {
                if (offSince < 0) offSince = now;
                if (retClosed || retPeak < 1.0e-3f || now - offSince > (juce::int64) (15 * rate)) { if (! retClosed) { retClosed = true; closeTau = now - offSince > (juce::int64) (15 * rate) ? .4f : .05f; } retT = 0; retTau = closeTau; }
            }
        }
        else { offSince = -1; retClosed = false; }
        const float kr = cf (retTau, rate);
        if (chainPk > 0 || ret > 1.0e-6f) retQuiet = 0;
        retLive = chainPk > 0 || retQuiet < 512;
        retQuiet += n;
        const float bypT = act.on ? 0.f : 1.f;
        float* rL = bufs[12].data(); float* rR = rL + mb;   // v0.29.0 the return, then the XY FX on it (the screen's busSFX)
        for (int i = 0; i < n; ++i)
        {
            ret += (retT - ret) * kr; byp += (bypT - byp) * k02;
            for (int c = 0; c < 2; ++c)
            {
                const float x = (c == 0 ? cL[i] : cR[i]) * ret;
                float* d = clipDl[c].data();
                d[clipW] = x; d[clipW + 256] = x;
                // v0.12.0 the browser's 2× oversampled safety curve, done the way the browser does it (up-sample → curve → down-sample):
                // the old single filter was only right below 0.7, and a loud return (DRIVE, SPRING) goes past it
                const float z = retLive ? retOs[c].run (x, [] (float v) { return clip (v); }) : 0.f;
                float o = z + byp * (c == 0 ? yL[i] : yR[i]);
                (c == 0 ? rL : rR)[i] = o;
            }
            clipW = (clipW + 1) & 255;
        }
        if (xyS != nullptr)
        {
            float* wL = bufs[13].data(); float* wR = wL + mb;
            if (xyS->process (rL, rR, wL, wR, n, now)) { juce::FloatVectorOperations::add (rL, wL, n); juce::FloatVectorOperations::add (rR, wR, n); }
        }
        juce::FloatVectorOperations::add (L, rL, n); juce::FloatVectorOperations::add (R, rR, n);
        (void) anySend;
    }

    // what the board sends back into its strip, for the next blocks
    void fbSum (const FxBoardPlan& B, FxBoardRt& rt, const float* iL, int n)
    {
        float* a = bufs[12].data(); float* b = a + mb; std::fill_n (a, n, 0.f); std::fill_n (b, n, 0.f);
        for (int q = 0; q < B.nF; ++q) { const int s = B.fs[q]; const float* x = s < 0 ? iL : (s < B.nSlots ? sbuf[s].data() : nullptr); if (x != nullptr) { juce::FloatVectorOperations::add (a, x, n); juce::FloatVectorOperations::add (b, x + mb, n); } }
        rt.fbPut (a, b, n);
    }

    // audio thread, after render(): the MASTER FX board in place on the mix (IN = the mix after the master filter, OUT replaces it)
    bool renderMaster (float* L, float* R, int n, juce::int64 now)
    {
        if (! actOk || ! act.hasM || R == nullptr || n > mb) return false;
        auto& B = act.m;
        float* iL = bufs[2].data(); float* iR = iL + mb;
        std::copy_n (L, n, iL); std::copy_n (R, n, iR);
        if (B.nF > 0 && B.rt != nullptr) B.rt->fbAdd (iL, iR, n);
        for (int si = 0; si < B.nSlots; ++si)
        {
            auto& P = B.s[si];
            float* sL = sbuf[si].data(); float* sR = sL + mb;
            std::fill_n (sL, n, 0.f); std::fill_n (sR, n, 0.f);
            for (int q = 0; q < P.nSrc; ++q)
            {
                const int s = P.src[q];
                const float* a = s < 0 ? iL : (s < si ? sbuf[s].data() : nullptr);
                if (a == nullptr) continue;
                juce::FloatVectorOperations::add (sL, a, n); juce::FloatVectorOperations::add (sR, a + mb, n);
            }
            runSlot (P, sL, sR, n, now);
        }
        if (B.nF > 0 && B.rt != nullptr) fbSum (B, *B.rt, iL, n);
        std::fill_n (L, n, 0.f); std::fill_n (R, n, 0.f);
        for (int o = 0; o < B.nBays; ++o)
            for (int q = 0; q < B.bayN[o]; ++q)
            {
                const int s = B.bay[o][q];
                const float* a = s < 0 ? iL : (s < B.nSlots ? sbuf[s].data() : nullptr);
                if (a == nullptr) continue;
                juce::FloatVectorOperations::addWithMultiply (L, a, B.bayG, n); juce::FloatVectorOperations::addWithMultiply (R, a + mb, B.bayG, n);
            }
        return true;
    }

    // message thread: a wave-shaper curve for the circuit models (kept for the session; a few KB each)
    void setCurve (const juce::String& k, std::vector<float> d)
    {
        const std::lock_guard<std::mutex> bl (buildMx);
        curves[k] = std::make_shared<const std::vector<float>> (std::move (d));
    }

    // the glue's room (sample id) on the message thread: built once like a REVERB room
    ConvInst* masterRoom (int id, std::function<const SampleBuf* (int)> buf)
    {
        const std::lock_guard<std::mutex> bl (buildMx);
        if (! getBuf) getBuf = std::move (buf);
        return room (999, id, juce::Time::getMillisecondCounterHiRes());
    }

    // v0.29.0 an XY REVERB's room (one per XY unit: each keeps its own state; kept while the screen lists the unit)
    ConvInst* xyRoom (int unitKey, int id, std::function<const SampleBuf* (int)> buf)
    {
        const std::lock_guard<std::mutex> bl (buildMx);
        if (! getBuf) getBuf = std::move (buf);
        return roomK ("xy" + juce::String (unitKey) + ":" + juce::String (id), id, juce::Time::getMillisecondCounterHiRes());
    }

    static inline bool browserStart = false;   // tests: an effect starts from the browser's node defaults (as if just made) and eases to its knobs

private:
    static float cf (double tau, double rate) { return (float) (1.0 - std::exp (-1.0 / (juce::jmax (1.0e-4, tau) * rate))); }

    // the browser's 2× oversampled WaveShaper, in its clean region: one fixed filter (measured from the browser, centre tap at 128)
    static const float* os2x()
    {
        static const float h[240] = {
        0.000000000e+00f, 0.000000000e+00f, -3.240434654e-13f, 3.940333032e-12f, -1.925693112e-11f, 6.311225414e-11f,
        -1.641630061e-10f, 3.673865032e-10f, -7.383078870e-10f, 1.368616886e-09f, -2.383298281e-09f, 3.947750182e-09f,
        -6.276584252e-09f, 9.644254284e-09f, -1.439601993e-08f, 2.096104623e-08f, -2.986830117e-08f, 4.176393453e-08f,
        -5.743157505e-08f, 7.781449263e-08f, -1.040412645e-07f, 1.374545899e-07f, -1.796435534e-07f, 2.324801684e-07f,
        -2.981604652e-07f, 3.792494141e-07f, -4.787316499e-07f, 6.000676223e-07f, -7.472577579e-07f, 9.249101396e-07f,
        -1.138319732e-06f, 1.393551798e-06f, -1.697536476e-06f, 2.058175568e-06f, -2.484453887e-06f, 2.986570564e-06f,
        -3.576076608e-06f, 4.266031794e-06f, -5.071174769e-06f, 6.008121431e-06f, -7.095560477e-06f, 8.354500665e-06f,
        -9.808528603e-06f, 1.148409183e-05f, -1.341082793e-05f, 1.562193006e-05f, -1.815454766e-05f, 2.105026624e-05f,
        -2.435561328e-05f, 2.812266302e-05f, -3.240975730e-05f, 3.728228648e-05f, -4.281364454e-05f, 4.908635219e-05f,
        -5.619344847e-05f, 6.424009371e-05f, -7.334580005e-05f, 8.364688256e-05f, -9.530030184e-05f, 1.084883934e-04f,
        -1.234262345e-04f, 1.403730766e-04f, -1.596526272e-04f, 1.816977601e-04f, -2.072023744e-04f, 2.375977238e-04f,
        -2.719191252e-04f, 3.099150126e-04f, -3.516233846e-04f, 3.974166248e-04f, -4.467863255e-04f, 5.005787898e-04f,
        -5.589469220e-04f, 6.213569577e-04f, -6.886541087e-04f, 7.610043394e-04f, -8.378995699e-04f, 9.202458023e-04f,
        -1.008417094e-03f, 1.101862363e-03f, -1.201252016e-03f, 1.306079066e-03f, -1.417068270e-03f, 1.533980394e-03f,
        -1.656838140e-03f, 1.785955974e-03f, -1.920923387e-03f, 2.061647538e-03f, -2.208376536e-03f, 2.360716753e-03f,
        -2.519038389e-03f, 2.682102204e-03f, -2.850414312e-03f, 3.023456666e-03f, -3.201255167e-03f, 3.382492869e-03f,
        -3.568138345e-03f, 3.756476799e-03f, -3.947890073e-03f, 4.141545505e-03f, -4.336940183e-03f, 4.533452156e-03f,
        -4.730841320e-03f, 4.927965929e-03f, -5.124224699e-03f, 5.319741904e-03f, -5.512822536e-03f, 5.703757051e-03f,
        -5.891586188e-03f, 6.075054989e-03f, -6.254515611e-03f, 6.428310298e-03f, -6.595985615e-03f, 6.757605006e-03f,
        -6.912254030e-03f, 7.058815681e-03f, -7.196982042e-03f, 7.326377090e-03f, -7.446303498e-03f, 7.556414348e-03f,
        -7.656115340e-03f, 7.745317998e-03f, -7.823439664e-03f, 7.889824337e-03f, -7.944378885e-03f, 7.987177232e-03f,
        -8.018277003e-03f, 8.036777726e-03f, 9.919574857e-01f, 8.036777726e-03f, -8.018278750e-03f, 7.987169083e-03f,
        -7.944373647e-03f, 7.889826666e-03f, -7.823440246e-03f, 7.745315670e-03f, -7.656113594e-03f, 7.556417841e-03f,
        -7.446304662e-03f, 7.326375926e-03f, -7.196982042e-03f, 7.058813353e-03f, -6.912255776e-03f, 6.757606752e-03f,
        -6.595990271e-03f, 6.428312627e-03f, -6.254515611e-03f, 6.075059646e-03f, -5.891587352e-03f, 5.703755887e-03f,
        -5.512820208e-03f, 5.319739575e-03f, -5.124225281e-03f, 4.927964183e-03f, -4.730841029e-03f, 4.533452156e-03f,
        -4.336937855e-03f, 4.141545214e-03f, -3.947890655e-03f, 3.756476508e-03f, -3.568137472e-03f, 3.382493451e-03f,
        -3.201255167e-03f, 3.023456666e-03f, -2.850414312e-03f, 2.682101913e-03f, -2.519037807e-03f, 2.360716899e-03f,
        -2.208376245e-03f, 2.061647974e-03f, -1.920922950e-03f, 1.785956556e-03f, -1.656837994e-03f, 1.533980540e-03f,
        -1.417068270e-03f, 1.306079212e-03f, -1.201251944e-03f, 1.101862508e-03f, -1.008417239e-03f, 9.202458750e-04f,
        -8.378994971e-04f, 7.610041212e-04f, -6.886541087e-04f, 6.213568122e-04f, -5.589469583e-04f, 5.005786079e-04f,
        -4.467863982e-04f, 3.974166975e-04f, -3.516233483e-04f, 3.099149762e-04f, -2.719191616e-04f, 2.375977419e-04f,
        -2.072023563e-04f, 1.816976692e-04f, -1.596526272e-04f, 1.403730585e-04f, -1.234262436e-04f, 1.084883934e-04f,
        -9.530030184e-05f, 8.364691894e-05f, -7.334579550e-05f, 6.424011644e-05f, -5.619343483e-05f, 4.908634764e-05f,
        -4.281364454e-05f, 3.728228648e-05f, -3.240976184e-05f, 2.812266302e-05f, -2.435561100e-05f, 2.105026624e-05f,
        -1.815455107e-05f, 1.562193120e-05f, -1.341082793e-05f, 1.148409069e-05f, -9.808527466e-06f, 8.354501233e-06f,
        -7.095558772e-06f, 6.008120863e-06f, -5.071175906e-06f, 4.266031510e-06f, -3.576076324e-06f, 2.986570848e-06f,
        -2.484453887e-06f, 2.058175426e-06f, -1.697536618e-06f, 1.393551230e-06f, -1.138319732e-06f, 9.249103528e-07f,
        -7.472576868e-07f, 6.000676223e-07f, -4.787316144e-07f, 3.792493075e-07f, -2.981604652e-07f, 2.324801507e-07f,
        -1.796435356e-07f, 1.374545899e-07f, -1.040412734e-07f, 7.781448375e-08f, -5.743157061e-08f, 4.176393453e-08f };
        return h;
    }

    // the return's safety curve (clean up to 0.7, never past 1), sampled like the browser's 2049-point WaveShaper
    static float clip (float x)
    {
        if (std::abs (x) < .7f) return x;
        constexpr int N = 2049;
        auto C = [] (int i) { const float u = (float) i / (N - 1) * 2.f - 1.f, au = std::abs (u); return std::copysign (au < .7f ? au : .7f + .3f * std::tanh ((au - .7f) / .3f), u); };
        const float v = (x + 1.f) * .5f * (N - 1);
        if (v <= 0) return C (0);
        if (v >= N - 1) return C (N - 1);
        const int k = (int) v; const float f = v - (float) k;
        return C (k) * (1.f - f) + C (k + 1) * f;
    }

    // the DELAY's in-loop limiter: 0.4·tanh(x/0.4) on a 2049-point curve
    static float dlsat (float x)
    {
        constexpr int N = 2049;
        const float v = (x + 1.f) * .5f * (N - 1);
        auto C = [] (int i) { const float u = (float) i / (N - 1) * 2.f - 1.f; return .4f * std::tanh (u / .4f); };
        if (v <= 0) return C (0);
        if (v >= N - 1) return C (N - 1);
        const int k = (int) v; const float f = v - (float) k;
        return C (k) * (1.f - f) + C (k + 1) * f;
    }

    void runSlot (FxSlotPlan& P, float* sL, float* sR, int n, juce::int64 now)
    {
        FxProc* f = P.proc;
        if (f == nullptr) return;   // pass: dry = 1
        const double rate = sr;
        const float k02 = cf (.02, rate);
        if (f->tailEnd >= 0 && now + n > f->tailEnd) { f->wetT = 0; f->wetTau = .05f; f->tailEnd = -1; }
        const float kw = cf (f->wetTau, rate);
        float* wL = bufs[12].data(); float* wR = wL + mb;
        std::fill_n (wL, n, 0.f); std::fill_n (wR, n, 0.f);
        const bool run = f->inOn || f->tailEnd >= 0 || f->wet > 1.0e-6f || f->wetT > 0;
        if (run)
        {
            float* xL = bufs[13].data(); float* xR = xL + mb;
            if (f->inOn) { std::copy_n (sL, n, xL); std::copy_n (sR, n, xR); }
            else { std::fill_n (xL, n, 0.f); std::fill_n (xR, n, 0.f); }
            if (f->type == FxProc::delay) runDelay (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::reverb) runReverb (*f, xL, xR, wL, wR, n, now);
            else if (f->type == FxProc::filter) runFilter (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::drive || f->type == FxProc::crush) runShaper (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::spring) runSpring (*f, xL, xR, wL, wR, n, now);
            else if (f->type == FxProc::grain) runGrain (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::flanger) runFlanger (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::multi) runMulti (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::tremolo) runTremolo (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::comp) runComp (*f, xL, xR, wL, wR, n);
            else if (f->type == FxProc::graph && f->gT != nullptr) runGraph (*f, xL, xR, wL, wR, n);
        }
        for (int i = 0; i < n; ++i)
        {
            f->dry += (f->dryT - f->dry) * k02; f->wet += (f->wetT - f->wet) * kw;
            sL[i] = sL[i] * f->dry + wL[i] * f->wet;
            sR[i] = sR[i] * f->dry + wR[i] * f->wet;
        }
    }

    void runDelay (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr;
        const float k05 = cf (.05, rate), k04 = cf (.04, rate);
        for (int i = 0; i < n; ++i)
        {
            f.dlS += (f.dlST - f.dlS) * k05; f.fb += (f.fbT - f.fb) * k04;
            const float lpPrev = f.lpF; f.lpF += (f.lpFT - f.lpF) * k04;
            if (! f.bqInit || std::abs (f.lpF - lpPrev) > 1.0e-3f) { f.bq.set (1, f.lpF, -3.5, rate); f.bqInit = true; }
            double rp = (double) f.dlW - (double) f.dlS; while (rp < 0) rp += f.dlN;
            const int i1 = (int) rp; const float fr = (float) (rp - i1); const int i2 = (i1 + 1) % f.dlN;
            for (int c = 0; c < 2; ++c)
            {
                auto& d = f.dl[c];
                const float y = d[(size_t) i1] * (1.f - fr) + d[(size_t) i2] * fr;
                const float l = f.bq.run (c, y);
                (c == 0 ? yL : yR)[i] = l;
                d[(size_t) f.dlW] = (c == 0 ? xL : xR)[i] + f.fbq[c][f.fbW];
                f.fbq[c][f.fbW] = f.fb * dlsat (l);
            }
            f.dlW = (f.dlW + 1) % f.dlN; f.fbW = (f.fbW + 1) & 127;
        }
    }

    void runReverb (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n, juce::int64 now)
    {
        const double rate = sr;
        const float k04 = cf (.04, rate);
        float* pL = bufs[14].data(); float* pR = pL + mb;
        for (int i = 0; i < n; ++i)
        {
            f.pre += (f.preT - f.pre) * k04;
            f.pd[0][(size_t) f.pdW] = xL[i]; f.pd[1][(size_t) f.pdW] = xR[i];
            double rp = (double) f.pdW - (double) f.pre; while (rp < 0) rp += f.pdN;
            const int i1 = (int) rp; const float fr = (float) (rp - i1); const int i2 = (i1 + 1) % f.pdN;
            pL[i] = f.pd[0][(size_t) i1] * (1.f - fr) + f.pd[0][(size_t) i2] * fr;
            pR[i] = f.pd[1][(size_t) i1] * (1.f - fr) + f.pd[1][(size_t) i2] * fr;
            f.pdW = (f.pdW + 1) % f.pdN;
        }
        float* cL = bufs[15].data(); float* cR = cL + mb;
        std::fill_n (cL, n, 0.f); std::fill_n (cR, n, 0.f);
        if (f.oldUntil >= 0 && now > f.oldUntil) { f.cv[1 - f.cur] = nullptr; f.oldUntil = -1; }
        for (int k = 0; k < 2; ++k)
        {
            float* g = gainBuf.data();
            const float kk = cf (f.cTau[k], rate);
            for (int i = 0; i < n; ++i) { f.cg[k] += (f.cgT[k] - f.cg[k]) * kk; g[i] = f.cg[k]; }
            if (f.cv[k] != nullptr) f.cv[k]->process (pL, pR, cL, cR, n, g);
        }
        for (int i = 0; i < n; ++i)
        {
            const float tPrev = f.tone; f.tone += (f.toneT - f.tone) * k04;
            if (! f.bqInit || std::abs (f.tone - tPrev) > 1.0e-3f) { f.bq.set (1, f.tone, 1.0, rate); f.bqInit = true; }
            yL[i] = f.bq.run (0, cL[i]); yR[i] = f.bq.run (1, cR[i]);
        }
    }

    static float curveAt (const std::vector<float>& c, float x)   // the browser's WaveShaper lookup
    {
        const int N = (int) c.size(); if (N < 2) return x;
        const float v = (x + 1.f) * .5f * (float) (N - 1);
        if (v <= 0) return c[0];
        if (v >= (float) (N - 1)) return c[(size_t) N - 1];
        const int k = (int) v; return c[(size_t) k] + (c[(size_t) k + 1] - c[(size_t) k]) * (v - (float) k);
    }

    // DRIVE / CRUSH (the screen's makeFx): pre gain → WaveShaper (2× oversampled) → low-pass (Q 1 dB) → level, values eased like setTargetAtTime(·, .04)
    void runShaper (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k04 = cf (.04, rate);
        if (f.curveKey < 0) { std::fill_n (yL, n, 0.f); std::fill_n (yR, n, 0.f); return; }
        const auto& C = f.curve; auto cv = [&C] (float x) { return curveAt (C, x); };
        for (int i = 0; i < n; ++i)
        {
            f.preG += (f.preGT - f.preG) * k04; f.outG += (f.outGT - f.outG) * k04;
            const float a = f.lpF; f.lpF += (f.lpFT - f.lpF) * k04;
            if (! f.bqInit || std::abs (f.lpF - a) > 1.0e-3f) { f.bq.set (1, f.lpF, 1.0, rate); f.bqInit = true; }
            yL[i] = f.bq.run (0, f.os[0].run (xL[i] * f.preG, cv)) * f.outG;
            yR[i] = f.bq.run (1, f.os[1].run (xR[i] * f.preG, cv)) * f.outG;
        }
    }

    // SPRING (the screen's makeFx): high-pass 180 → drvCurve(.12) (no oversampling) → the screen's spring tank (convolution) → low-pass
    void runSpring (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n, juce::int64 now)
    {
        const double rate = sr; const float k04 = cf (.04, rate);
        if (! f.shInit) { f.hp.set (2, 180, 1.0, rate); f.shInit = true; for (int i = 0; i < 1024; ++i) { const double x = i / 1023.0 * 2 - 1; f.curve[(size_t) i] = (float) (std::tanh (5 * x) / std::tanh (5.0)); } }
        float* pL = bufs[14].data(); float* pR = pL + mb;
        for (int i = 0; i < n; ++i) { pL[i] = curveAt (f.curve, f.hp.run (0, xL[i])); pR[i] = curveAt (f.curve, f.hp.run (1, xR[i])); }
        float* cL = bufs[15].data(); float* cR = cL + mb;
        std::fill_n (cL, n, 0.f); std::fill_n (cR, n, 0.f);
        if (f.oldUntil >= 0 && now > f.oldUntil) { f.cv[1 - f.cur] = nullptr; f.oldUntil = -1; }
        for (int k = 0; k < 2; ++k)
        {
            float* g = gainBuf.data(); const float kk = cf (f.cTau[k], rate);
            for (int i = 0; i < n; ++i) { f.cg[k] += (f.cgT[k] - f.cg[k]) * kk; g[i] = f.cg[k]; }
            if (f.cv[k] != nullptr) f.cv[k]->process (pL, pR, cL, cR, n, g);
        }
        for (int i = 0; i < n; ++i)
        {
            const float a = f.tone; f.tone += (f.toneT - f.tone) * k04;
            if (! f.bqInit || std::abs (f.tone - a) > 1.0e-3f) { f.bq.set (1, f.tone, 1.0, rate); f.bqInit = true; }
            yL[i] = f.bq.run (0, cL[i]); yR[i] = f.bq.run (1, cR[i]);
        }
    }

    // GRAIN: the worklet line for line (its parameters are read once per 128 samples; the screen eases them with setTargetAtTime(·, .04))
    void runGrain (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const int N = f.gN;
        const float kb = (float) (1.0 - std::exp (-128.0 / (.04 * rate)));
        if (! f.gInit) { f.gSize = f.gSizeT; f.gDens = f.gDensT; f.gSpr = f.gSprT; f.gPos = f.gPosT; f.gInit = true; }
        for (int i0 = 0; i0 < n; i0 += 128)
        {
            f.gSize += (f.gSizeT - f.gSize) * kb; f.gDens += (f.gDensT - f.gDens) * kb; f.gSpr += (f.gSprT - f.gSpr) * kb; f.gPos += (f.gPosT - f.gPos) * kb;
            const float sz = f.gSize, dn = f.gDens, sp = f.gSpr;
            const int gl = juce::jmax (256, (int) ((.02 + sz * .28) * rate));
            const double prob = (2 + dn * 38) / rate;
            const bool fz = f.gFz;
            const int e = juce::jmin (n, i0 + 128);
            for (int k = i0; k < e; ++k)
            {
                if (! fz) { f.gb[0][(size_t) f.gW] = xL[k]; f.gb[1][(size_t) f.gW] = xR[k]; f.gW = (f.gW + 1) % N; }
                if (f.rnd() < prob && f.nG < 40)
                {
                    const double back = std::floor (gl * 1.02 + (fz ? f.gPos * (N - gl * 1.1 - rate * .25) + sp * .2 * rate * f.rnd() : (.03 + sp * 1.4) * rate * f.rnd()));
                    auto& G = f.gr[f.nG++];
                    G.p = std::fmod ((double) f.gW - back + (double) N * 4, (double) N); G.i = 0; G.len = gl;
                    G.pan = (f.rnd() * 2 - 1) * sp; G.r = 1 + (f.rnd() * 2 - 1) * sp * .012f;
                }
                float a = 0, c = 0;
                for (int j = f.nG - 1; j >= 0; --j)
                {
                    auto& G = f.gr[j];
                    const float x = (float) G.i / (float) G.len, env = std::sin (juce::MathConstants<float>::pi * x);
                    const double pos = G.p + G.i * (double) G.r; const double f0 = std::floor (pos);
                    const int i0_ = (int) std::fmod (f0, (double) N), i1 = (i0_ + 1) % N; const float fr = (float) (pos - f0);
                    a += (f.gb[0][(size_t) i0_] * (1 - fr) + f.gb[0][(size_t) i1] * fr) * env * (1 - G.pan * .6f);
                    c += (f.gb[1][(size_t) i0_] * (1 - fr) + f.gb[1][(size_t) i1] * fr) * env * (1 + G.pan * .6f);
                    if (++G.i >= G.len) { for (int q = j; q < f.nG - 1; ++q) f.gr[q] = f.gr[q + 1]; --f.nG; }
                }
                const float nm = 1.f / std::sqrt (1.f + f.nG * .45f);
                yL[k] = a * nm; yR[k] = c * nm;
            }
        }
    }

    // FLANGER: the screen's DelayNode (linear read) in a feedback cycle, its delay 5 ms + sine LFO × depth (it may go under 128 samples:
    // measured), the feedback re-entering one render block late like the browser's cycle
    void runFlanger (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k04 = cf (.04, rate);
        // (tests: .05 rad is where the browser's LFO ends up after its 440 Hz start, measured)
        if (! f.flInit) { if (browserStart) { f.flHz = 440; f.flD = .0025f; f.flFb = .55f; f.flPh = .05; } else { f.flHz = f.flHzT; f.flD = f.flDT; f.flFb = f.flFbT; } f.flInit = true; }
        const double maxD = .05 * rate; const int N = f.flN;
        for (int i = 0; i < n; ++i)
        {
            f.flHz += (f.flHzT - f.flHz) * k04; f.flD += (f.flDT - f.flD) * k04; f.flFb += (f.flFbT - f.flFb) * k04;
            const double dSec = .005 + std::sin (f.flPh) * f.flD;
            f.flPh += juce::MathConstants<double>::twoPi * f.flHz / rate; if (f.flPh > juce::MathConstants<double>::twoPi) f.flPh -= juce::MathConstants<double>::twoPi;
            const double D = juce::jlimit (0.0, maxD, dSec * rate);
            double rp = (double) f.flW - D; while (rp < 0) rp += N;
            const int i1 = (int) rp; const float fr = (float) (rp - i1); const int i2 = (i1 + 1) % N;
            for (int c = 0; c < 2; ++c)
            {
                auto& b = f.fl[c];
                b[(size_t) f.flW] = (c ? xR : xL)[i] + f.flq[c][f.flQw];   // the loop re-enters one browser render block (128 samples) late
                const float y = b[(size_t) i1] * (1 - fr) + b[(size_t) i2] * fr;
                f.flq[c][f.flQw] = f.flFb * y;
                (c ? yR : yL)[i] = (c ? xR : xL)[i] + y;   // the effect's own output: dry + delayed
            }
            f.flW = (f.flW + 1) % N; f.flQw = (f.flQw + 1) & 127;
        }
    }

    void runMulti (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k02 = cf (.02, rate);
        if (! f.mbInit) { if (browserStart) { f.mbF = 350; for (auto& q : f.mbQ) q = 1; } else { f.mbF = f.mbFT; for (int i = 0; i < 4; ++i) f.mbQ[i] = f.mbQT[i]; } f.mbInit = true; }
        std::copy_n (xL, n, yL); std::copy_n (xR, n, yR);
        for (int i = 0; i < n; ++i)
        {
            const float f0 = f.mbF; f.mbF += (f.mbFT - f.mbF) * k02;
            for (int s2 = 0; s2 < f.mbN; ++s2)
            {
                const float q0 = f.mbQ[s2]; f.mbQ[s2] += (f.mbQT[s2] - f.mbQ[s2]) * k02;
                if (i == 0 || f.mbF != f0 || f.mbQ[s2] != q0) f.mb[s2].set (f.mbMode, f.mbF, f.mbQ[s2], rate);
                yL[i] = f.mb[s2].run (0, yL[i]); yR[i] = f.mb[s2].run (1, yR[i]);
            }
        }
    }

    void runTremolo (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k04 = cf (.04, rate);
        if (! f.trInit) { if (browserStart) { f.trHz = 440; f.trD = 1; f.trPh = .05 / juce::MathConstants<double>::twoPi; } else { f.trHz = f.trHzT; f.trD = f.trDT; } f.trInit = true; }
        const auto& O = ChromeOsc::get(); const int w = f.trW == 0 ? 2 : f.trW == 1 ? 1 : 0;
        for (int i = 0; i < n; ++i)
        {
            f.trHz += (f.trHzT - f.trHz) * k04; f.trD += (f.trDT - f.trD) * k04;
            int r1, r2; float fac; ChromeOsc::prep (f.trHz, rate, r1, r2, fac);
            const float l = O.value (w, r1, r2, fac, f.trPh);
            f.trPh += f.trHz / rate; f.trPh -= std::floor (f.trPh);
            const float g = (1 - f.trD * .5f) + l * f.trD * .5f;
            yL[i] = xL[i] * g; yR[i] = xR[i] * g;
        }
    }

    void runComp (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k04 = cf (.04, rate), kb = 1.f - std::pow (1.f - k04, (float) n);
        if (! f.ckInit) { if (! browserStart) { f.ckTh = f.ckThT; f.ckRa = f.ckRaT; f.ckRl = f.ckRlT; f.ckMk = f.ckMkT; } f.ckInit = true; }
        f.ckTh += (f.ckThT - f.ckTh) * kb; f.ckRa += (f.ckRaT - f.ckRa) * kb; f.ckRl += (f.ckRlT - f.ckRl) * kb;
        std::copy_n (xL, n, yL); std::copy_n (xR, n, yR);
        f.ck.process (yL, yR, n, rate, f.ckTh, f.ckRa, .005f, f.ckRl, 1.f, 6.f);
        for (int i = 0; i < n; ++i) { f.ckMk += (f.ckMkT - f.ckMk) * k04; yL[i] *= f.ckMk; yR[i] *= f.ckMk; }
    }

    // message thread: the node list {sig, n:[[kind, …]], e:[[from, to]]} (from / to: node index, −1 = the effect's input, −2 = its output)
    //   kinds: "g" gain [g] · "b" biquad [type, Hz, Q, gain dB] · "w" shaper [curve key, oversample] · "c" constant [offset] · "k" compressor [threshold, knee, ratio, attack, release]
    bool makeGraph (FxProc& f, const juce::var& g)
    {
        auto* ns = g["n"].getArray(); auto* es = g["e"].getArray();
        if (ns == nullptr || es == nullptr || ns->size() > 64) return false;
        const int N = ns->size(); f.gn.clear(); f.gn.resize ((size_t) N); f.gOut.clear(); int off = 0;
        for (int i = 0; i < N; ++i)
        {
            const juce::var d = (*ns)[i]; auto& G = f.gn[(size_t) i]; const juce::String k = d[0].toString();
            G.kind = k == "g" ? 1 : k == "b" ? 2 : k == "w" ? 3 : k == "c" ? 4 : k == "k" ? 5 : 0;
            if (G.kind == 0) return false;
            G.nP = G.kind == 1 ? 1 : G.kind == 2 ? 3 : G.kind == 3 ? 0 : G.kind == 4 ? 1 : 5;
            if (G.kind == 2) G.bt = (int) d[1];
            if (G.kind == 3)
            {
                const auto it = curves.find (d[1].toString()); if (it == curves.end()) return false;
                G.cu = it->second; G.os = (int) d[2];
            }
            G.pOff = off; off += G.nP; G.buf.assign ((size_t) (2 * mb), 0.f);
        }
        for (auto& e : *es)
        {
            const int a = (int) e[0], b = (int) e[1];
            if (b == -2) f.gOut.push_back (a); else if (b >= 0 && b < N) f.gn[(size_t) b].ins.push_back (a); else return false;
        }
        // the nodes in signal order (inputs first)
        std::vector<int> order, state ((size_t) N, 0); bool bad = false;
        std::function<void (int)> visit = [&] (int i) { if (state[(size_t) i] == 2) return; if (state[(size_t) i] == 1) { bad = true; return; } state[(size_t) i] = 1; for (int s2 : f.gn[(size_t) i].ins) if (s2 >= 0) visit (s2); state[(size_t) i] = 2; order.push_back (i); };
        for (int i = 0; i < N; ++i) visit (i);
        if (bad) return false;
        std::vector<FxProc::GNode> sorted; std::vector<int> pos ((size_t) N);
        for (int j = 0; j < N; ++j) pos[(size_t) order[(size_t) j]] = j;
        for (int j = 0; j < N; ++j) { sorted.push_back (std::move (f.gn[(size_t) order[(size_t) j]])); for (auto& s2 : sorted.back().ins) if (s2 >= 0) s2 = pos[(size_t) s2]; }
        for (auto& o : f.gOut) if (o >= 0) o = pos[(size_t) o];
        f.gn = std::move (sorted);
        f.gTn = off; f.gT.reset (new std::atomic<float>[(size_t) juce::jmax (1, off)]);
        for (int i = 0; i < off; ++i) f.gT[(size_t) i].store (0.f);
        f.gIn.assign ((size_t) (2 * mb), 0.f);
        f.gDc.set (2, 8, .5, sr);
        f.gNoDc = g.hasProperty ("dc") && ! (bool) g["dc"];   // 0.24.0 a cable's chain has no DC blocker on the screen
        // remember where each node's targets come from (the description's order)
        f.gMap.assign ((size_t) N, 0); for (int j = 0; j < N; ++j) f.gMap[(size_t) j] = order[(size_t) j];
        return true;
    }
    // message thread: this plan's knob targets (the gliding happens on the audio thread)
    void setGraph (FxProc& f, const juce::var& g)
    {
        auto* ns = g["n"].getArray(); if (ns == nullptr || f.gT == nullptr) return;
        for (int j = 0; j < (int) f.gn.size(); ++j)
        {
            auto& G = f.gn[(size_t) j]; const int i = f.gMap[(size_t) j]; if (i >= ns->size()) continue;
            const juce::var d = (*ns)[i];
            const int first = G.kind == 2 ? 2 : 1;
            for (int k = 0; k < G.nP; ++k) f.gT[(size_t) (G.pOff + k)].store ((float) (double) d[first + k]);
        }
    }

    void runGraph (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr; const float k04 = cf (.04, rate), kb = 1.f - std::pow (1.f - k04, (float) n);
        const int M = mb; float* iL = f.gIn.data(); float* iR = iL + M;
        for (auto& G : f.gn)
        {
            float t[5]; for (int k = 0; k < G.nP; ++k) t[k] = f.gT[(size_t) (G.pOff + k)].load (std::memory_order_relaxed);
            if (! G.init) { for (int k = 0; k < G.nP; ++k) G.cur[k] = t[k]; G.init = true; }
            float* oL = G.buf.data(); float* oR = oL + M;
            if (G.kind != 4)
            {
                std::fill_n (iL, n, 0.f); std::fill_n (iR, n, 0.f);
                for (int s2 : G.ins)
                {
                    const float* aL = s2 < 0 ? xL : f.gn[(size_t) s2].buf.data(); const float* aR = s2 < 0 ? xR : aL + M;
                    juce::FloatVectorOperations::add (iL, aL, n); juce::FloatVectorOperations::add (iR, aR, n);
                }
            }
            if (G.kind == 1)
                for (int i = 0; i < n; ++i) { G.cur[0] += (t[0] - G.cur[0]) * k04; oL[i] = iL[i] * G.cur[0]; oR[i] = iR[i] * G.cur[0]; }
            else if (G.kind == 2)
                for (int i = 0; i < n; ++i)
                {
                    const float a = G.cur[0], b = G.cur[1], c = G.cur[2];
                    for (int k = 0; k < 3; ++k) G.cur[k] += (t[k] - G.cur[k]) * k04;
                    if (! G.bqInit || a != G.cur[0] || b != G.cur[1] || c != G.cur[2]) { G.bq.set (G.bt, G.cur[0], G.cur[1], rate, G.cur[2]); G.bqInit = true; }
                    oL[i] = G.bq.run (0, iL[i]); oR[i] = G.bq.run (1, iR[i]);
                }
            else if (G.kind == 3)
            {
                const auto& C = *G.cu; const int CN = (int) C.size();
                auto cv = [&C, CN] (float v) { if (CN < 2) return v; const float p = (v + 1.f) * .5f * (float) (CN - 1); if (p <= 0) return C[0]; if (p >= (float) (CN - 1)) return C[(size_t) CN - 1]; const int k = (int) p; return C[(size_t) k] + (C[(size_t) k + 1] - C[(size_t) k]) * (p - (float) k); };
                for (int i = 0; i < n; ++i)
                {
                    if (G.os == 4) { oL[i] = G.o4[0].run (iL[i], cv); oR[i] = G.o4[1].run (iR[i], cv); }
                    else if (G.os == 2) { oL[i] = G.o2[0].run (iL[i], cv); oR[i] = G.o2[1].run (iR[i], cv); }
                    else { oL[i] = cv (iL[i]); oR[i] = cv (iR[i]); }
                }
            }
            else if (G.kind == 4)
                for (int i = 0; i < n; ++i) { G.cur[0] += (t[0] - G.cur[0]) * k04; oL[i] = oR[i] = G.cur[0]; }
            else if (G.kind == 5)
            {
                for (int k = 0; k < 5; ++k) G.cur[k] += (t[k] - G.cur[k]) * kb;
                std::copy_n (iL, n, oL); std::copy_n (iR, n, oR);
                G.ck.process (oL, oR, n, rate, G.cur[0], G.cur[2], G.cur[3], G.cur[4], 1.f, G.cur[1]);
            }
        }
        std::fill_n (yL, n, 0.f); std::fill_n (yR, n, 0.f);
        for (int s2 : f.gOut)
        {
            const float* aL = s2 < 0 ? xL : f.gn[(size_t) s2].buf.data(); const float* aR = s2 < 0 ? xR : aL + M;
            juce::FloatVectorOperations::add (yL, aL, n); juce::FloatVectorOperations::add (yR, aR, n);
        }
        if (! f.gNoDc) for (int i = 0; i < n; ++i) { yL[i] = f.gDc.run (0, yL[i]); yR[i] = f.gDc.run (1, yR[i]); }   // the screen's DC blocker after every circuit model (not after a cable)
    }

    void runFilter (FxProc& f, const float* xL, const float* xR, float* yL, float* yR, int n)
    {
        const double rate = sr;
        const float k02 = cf (.02, rate), k04 = cf (.04, rate);
        for (int i = 0; i < n; ++i)
        {
            const float a = f.fF, b = f.fQ, c0 = f.lfoC;
            f.fF += (f.fFT - f.fF) * k02; f.fQ += (f.fQT - f.fQ) * k04; f.lfoC += (f.lfoCT - f.lfoC) * k04;
            float cents = 0;
            if (std::abs (f.lfoC) > 1.0e-4f) { cents = f.lfoC * (float) std::sin (f.ph); f.ph += juce::MathConstants<double>::twoPi * f.lfoHz / rate; if (f.ph > juce::MathConstants<double>::twoPi) f.ph -= juce::MathConstants<double>::twoPi; }
            if (! f.bqInit || cents != 0 || std::abs (f.fF - a) > 1.0e-3f || std::abs (f.fQ - b) > 1.0e-5f || f.lfoC != c0)
            {
                const double hz = juce::jmin (rate * .5, (double) f.fF * std::pow (2.0, cents / 1200.0));
                if (f.ft == 1 && hz >= rate * .5) { f.bq.b0 = 1; f.bq.b1 = f.bq.b2 = f.bq.a1 = f.bq.a2 = 0; }
                else f.bq.set (f.ft, hz, f.fQ, rate);
                f.bqInit = true;
            }
            yL[i] = f.bq.run (0, xL[i]); yR[i] = f.bq.run (1, xR[i]);
        }
    }

    // a new plan arrives on the audio thread: set the targets of every slot it names
    void apply (FxPlan& P, juce::int64 now)
    {
        for (int bi = 0; bi < P.nBoards + (P.hasM ? 1 : 0); ++bi)
            for (int si = 0; si < (bi < P.nBoards ? P.b[bi] : P.m).nSlots; ++si)
            {
                auto& s = (bi < P.nBoards ? P.b[bi] : P.m).s[si]; auto* f = s.proc; if (f == nullptr) continue;
                if (s.on)
                {
                    f->inOn = true; f->tailEnd = -1; f->dryT = 1.f - s.m; f->wetT = s.m; f->wetTau = .02f;
                }
                else
                {
                    f->dryT = 1; f->wetTau = .02f;
                    if (f->inOn) { f->inOn = false; f->tailEnd = now + (juce::int64) (s.tail * sr); }
                    else if (f->wet < 1.0e-6f && f->tailEnd < 0) f->wetT = 0;
                }
                if (f->type == FxProc::delay)
                {
                    f->dlST = (float) (s.p[0] * sr); f->fbT = s.p[1]; f->lpFT = s.p[2];
                    if (! f->dlInit) { f->dlS = f->dlST; f->fb = f->fbT; f->lpF = f->lpFT; f->dlInit = true; }
                }
                else if (f->type == FxProc::reverb || f->type == FxProc::spring)
                {
                    if (f->type == FxProc::reverb) { f->preT = (float) (s.p[0] * sr); f->toneT = s.p[1]; }
                    else f->toneT = s.p[0];
                    if (f->cv[f->cur] == nullptr && f->cv[1 - f->cur] == nullptr) { f->pre = f->preT; f->tone = f->toneT; }
                    if (s.ir != nullptr && s.ir != f->cv[f->cur])
                    {
                        if (f->cv[f->cur] == nullptr) { f->cv[f->cur] = s.ir; f->cg[f->cur] = 1; f->cgT[f->cur] = 1; }
                        else
                        {
                            const int nx = 1 - f->cur, old = f->cur;
                            f->cv[nx] = s.ir; f->cg[nx] = 0; f->cgT[nx] = 1; f->cTau[nx] = .05f;
                            f->cgT[old] = 0; f->cTau[old] = .35f; f->cur = nx; f->oldUntil = now + (juce::int64) (2.5 * sr);
                        }
                    }
                }
                else if (f->type == FxProc::drive || f->type == FxProc::crush)
                {
                    // DRIVE p = [K, low-pass Hz, level];  CRUSH p = [steps, low-pass Hz, pre gain, level]
                    const float key = s.p[0];
                    if (key != f->curveKey)   // the curve is rebuilt on the message thread's plan, swapped here (2048 floats, already sized)
                    {
                        if (f->curve.size() != 2048) f->curve.assign (2048, 0.f);
                        for (int i = 0; i < 2048; ++i)
                        {
                            const double x = i / 1023.5 - 1;
                            f->curve[(size_t) i] = f->type == FxProc::drive ? (float) (std::tanh (key * x) / std::tanh ((double) key)) : (float) (std::floor (x * key + .5) / key);
                        }
                        f->curveKey = key;
                    }
                    f->lpFT = s.p[1];
                    if (f->type == FxProc::drive) { f->preGT = 1; f->outGT = s.p[2]; } else { f->preGT = s.p[2]; f->outGT = s.p[3]; }
                    if (! f->bqInit) { f->lpF = f->lpFT; f->preG = f->preGT; f->outG = f->outGT; }
                }
                else if (f->type == FxProc::grain)   // p = [size, density, spray, freeze, freeze position]
                {
                    const bool fz = s.p[3] > .5f; if (fz && ! f->gFz) f->gPos = s.p[4];   // the screen jumps the position when FREEZE starts
                    f->gSizeT = s.p[0]; f->gDensT = s.p[1]; f->gSprT = s.p[2]; f->gFz = fz; f->gPosT = s.p[4];
                }
                else if (f->type == FxProc::flanger)   // p = [LFO Hz, depth s, feedback]
                {
                    f->flHzT = s.p[0]; f->flDT = s.p[1]; f->flFbT = s.p[2];
                }
                else if (f->type == FxProc::multi)   // p = [1 LP | 2 HP | 3 BP, stages, Hz, Q of the last stage, Q of the others]
                {
                    const int mode = (int) s.p[0], nn = juce::jlimit (1, 4, (int) s.p[1]);
                    if (mode != f->mbMode || nn != f->mbN) { f->mbMode = mode; f->mbN = nn; }
                    f->mbFT = s.p[2]; for (int k = 0; k < 4; ++k) f->mbQT[k] = k == nn - 1 ? s.p[3] : s.p[4];
                }
                else if (f->type == FxProc::tremolo)   // p = [LFO Hz, depth, 0 square | 1 triangle | 2 sine]
                {
                    f->trHzT = s.p[0]; f->trDT = s.p[1]; f->trW = (int) s.p[2];
                }
                else if (f->type == FxProc::comp)   // p = [threshold dB, ratio, release s, make-up]
                {
                    f->ckThT = s.p[0]; f->ckRaT = s.p[1]; f->ckRlT = s.p[2]; f->ckMkT = s.p[3];
                }
                else if (f->type == FxProc::filter)
                {
                    f->ft = (int) s.p[0] == 2 ? 2 : 1; f->fFT = s.p[1]; f->fQT = s.p[2]; f->lfoCT = s.p[3]; f->lfoHz = s.p[4];
                    if (! f->bqInit) { f->fF = f->fFT; f->fQ = f->fQT; f->lfoC = f->lfoCT; }
                }
            }
    }

    void build (const juce::var& v)
    {
        const std::lock_guard<std::mutex> bl (buildMx);
        FxPlan P; P.on = v.hasProperty ("on") ? (bool) v["on"] : true; P.kill = (bool) v["kill"];
        const double now = juce::Time::getMillisecondCounterHiRes();
        std::map<juce::String, bool> used;
        auto parseBoard = [&] (const juce::var& bv, FxBoardPlan& B)
            {
                B.id = (int) bv["id"]; B.bayG = bv.hasProperty ("g") ? (float) (double) bv["g"] : 1.f;
                auto& rt = boardsRt[B.id]; if (rt == nullptr) rt = std::make_unique<FxBoardRt>(); B.rt = rt.get();
                if (auto* ss = bv["s"].getArray())
                    for (auto& sv : *ss)
                    {
                        if (B.nSlots >= maxSlots) break;
                        auto& S = B.s[B.nSlots];
                        S.type = (int) sv["t"]; S.on = (bool) sv["on"]; S.m = (float) (double) sv["m"]; S.tail = (float) (double) sv["tail"];
                        if (auto* p = sv["p"].getArray()) for (int k = 0; k < juce::jmin (5, p->size()); ++k) S.p[k] = (float) (double) (*p)[k];
                        if (auto* src = sv["src"].getArray()) for (auto& x : *src) if (S.nSrc < 33) S.src[S.nSrc++] = (int) x;
                        if (S.type >= 1 && S.type <= 12)
                        {
                            juce::String key = juce::String (B.id) + ":" + sv["k"].toString() + ":" + juce::String (S.type);
                            if (S.type == 12) key += ":" + sv["g"]["sig"].toString();   // a different circuit is a different effect
                            if (S.type == 12 && procs.count (key) == 0)
                            {
                                auto fp = std::make_unique<FxProc>(); fp->init (S.type, sr);
                                if (! makeGraph (*fp, sv["g"])) { ++B.nSlots; continue; }   // a curve not here yet: pass for now
                                procs[key].p = std::move (fp);
                            }
                            auto& pp = procs[key];
                            if (pp.p == nullptr) { pp.p = std::make_unique<FxProc>(); pp.p->init (S.type, sr); }
                            if (S.type == 12) setGraph (*pp.p, sv["g"]);
                            pp.seen = now; used[key] = true; S.proc = pp.p.get();
                            if (S.type == 2 || S.type == 6) S.ir = room (B.id, (int) sv["ir"], now);
                            if ((S.type == 2 || S.type == 6) && S.ir == nullptr) S.proc = nullptr;   // no room / tank yet: pass
                        }
                        ++B.nSlots;
                    }
                if (auto* fv = bv["f"].getArray()) { for (auto& x : *fv) if (B.nF < 33) B.fs[B.nF++] = (int) x; if (B.nF > 0) rt->fbPrep (sr); }
                if (auto* os = bv["o"].getArray())
                    for (auto& ov : *os)
                    {
                        if (B.nBays >= 8) break;
                        if (auto* a = ov.getArray()) for (auto& x : *a) if (B.bayN[B.nBays] < 33) B.bay[B.nBays][B.bayN[B.nBays]++] = (int) x;
                        ++B.nBays;
                    }
            };
        if (auto* bs = v["b"].getArray())
            for (auto& bv : *bs)
            {
                if (P.nBoards >= maxBoards) break;
                parseBoard (bv, P.b[P.nBoards]);
                ++P.nBoards;
            }
        if (v["m"].isObject()) { parseBoard (v["m"], P.m); P.hasM = true; }
        // procs and rooms no longer named are kept for 10 s (the audio thread may still hold them until it takes this plan)
        for (auto it = procs.begin(); it != procs.end();) { if (! used.count (it->first) && now - it->second.seen > 10000) it = procs.erase (it); else ++it; }
        for (auto it = rooms.begin(); it != rooms.end();) { if (now - it->second.seen > 10000 && ! roomUsed (P, it->second.c.get()) && ! it->first.startsWith ("999:") && ! it->first.startsWith ("xy")) it = rooms.erase (it); else ++it; }   // 999: the glue room (held by the master)
        const juce::SpinLock::ScopedLockType sl (lock);
        P.gen = ++gen; next = P; dirty.store (true);
    }

    static bool roomUsed (const FxPlan& P, const ConvInst* c)
    {
        for (int b = 0; b < P.nBoards; ++b) for (int s = 0; s < P.b[b].nSlots; ++s) if (P.b[b].s[s].ir == c) return true;
        if (P.hasM) for (int s = 0; s < P.m.nSlots; ++s) if (P.m.s[s].ir == c) return true;
        return false;
    }

    // the screen's room (sample `id`) for one board: resampled to the engine rate, normalised like the browser's ConvolverNode
    // (1 / RMS power, −58 dB calibration, × 44100 / rate), built once — the audio thread then only runs it
    ConvInst* room (int board, int id, double now) { return roomK (juce::String (board) + ":" + juce::String (id), id, now); }
    ConvInst* roomK (const juce::String& key, int id, double now)
    {
        if (id <= 0 || ! getBuf) return nullptr;
        if (auto it = rooms.find (key); it != rooms.end()) { it->second.seen = now; return it->second.c.get(); }
        const SampleBuf* b = getBuf (id);
        if (b == nullptr || b->data.getNumSamples() < 1) return nullptr;
        const int ch = b->data.getNumChannels(), len0 = b->data.getNumSamples();
        const double ratio = b->sampleRate / sr;
        const int len = juce::jmax (1, (int) std::llround (len0 / ratio));
        std::vector<float> ir[2];
        for (int c = 0; c < 2; ++c)
        {
            const float* d = b->data.getReadPointer (juce::jmin (c, ch - 1));
            ir[c].resize ((size_t) len);
            if (std::abs (ratio - 1.0) < 1.0e-9) std::copy (d, d + len0, ir[c].begin());
            else for (int i = 0; i < len; ++i) { const double x = i * ratio; const int k = (int) x; const float f = (float) (x - k); ir[c][(size_t) i] = k + 1 < len0 ? d[k] * (1.f - f) + d[k + 1] * f : (k < len0 ? d[k] : 0.f); }
        }
        double pw = 0;
        for (int c = 0; c < 2; ++c) for (float x : ir[c]) pw += (double) x * x;
        pw = std::sqrt (pw / (2.0 * len));
        if (! std::isfinite (pw) || pw < .000125) pw = .000125;
        const float scale = (float) (1.0 / pw * std::pow (10.0, -58.0 / 20.0) * 44100.0 / sr);
        auto c = std::make_unique<ConvInst>();
        c->build (ir, scale, F1, F2);
        auto* raw = c.get();
        rooms[key] = { std::move (c), now };
        return raw;
    }

    struct ProcE { std::unique_ptr<FxProc> p; double seen = 0; };
    struct RoomE { std::unique_ptr<ConvInst> c; double seen = 0; };
    std::map<juce::String, ProcE> procs;
    std::map<juce::String, std::shared_ptr<const std::vector<float>>> curves;   // wave-shaper curves the screen sent (facetNatCurve)
    std::map<juce::String, RoomE> rooms;
    std::map<int, std::unique_ptr<FxBoardRt>> boardsRt;
    std::function<const SampleBuf* (int)> getBuf;
    juce::var lastVar;
    Fft F1, F2;
    std::mutex buildMx;
    juce::SpinLock lock; FxPlan next; std::atomic<bool> dirty { false }; int gen = 0;
    FxPlan act; bool actOk = false;
    double sr = 48000; int mb = 512;
    std::vector<float> bufs[16];
    std::vector<float> sbuf[maxSlots];   // one per slot of a board (0.24.0: own array, up to 16; 0.29.0: 32)
    std::vector<float> gainBuf = std::vector<float> (8192, 0.f);
    std::vector<float> clipDl[2]; int clipW = 0; Os2xShaper retOs[2];
    juce::int64 retQuiet = 0; bool retLive = true;
    float ret = 1, byp = 0, retPeak = 0, closeTau = .05f; juce::int64 offSince = -1; bool retClosed = false;
    std::atomic<int> trackBoard[128] {};   // 0.28.0: 32–63 are the tracks' FX-lock lanes
public:
    void resetTrackBoards() { for (auto& t : trackBoard) t.store (-1); }
};
} // namespace facet

namespace facet
{
//==============================================================================
// the td-ladder worklet's state for one node: 2 channels × 4 poles, and its silence watch
struct LadderState { double s[2][4] {}; float fade = 1, pk = 0; int sil = 0; };

struct Voice
{
    bool active = false;
    Recipe rc;
    juce::int64 startSample = 0;  // absolute engine sample where it begins
    double pos = 0;               // read position in source samples
    double srcEnd = 0;
    double lE = 0, lD = 0;        // loop: end frame and length in source frames (lE = 0: not looping)
    juce::int64 relAbs = -1;      // KEY: absolute sample where a key-up released it (−1: none)
    double oPhase[8] {}, mPhase[8] {}, subPhase = 0, drPhase = 0, nzPos = 0; int slot = 0; bool sDone = false; int dr1 = 0, dr2 = 0; float drFac = 0;   // oscillators (cycles) and whether the sample has stopped
    juce::int64 age = 0;          // samples since start
    float env = 1;
    float killGain = 1, killCoef = 0; juce::int64 killAt = -1;
    int shLat = 0, tailN = 0;     // DRIVE / FOLD delay the sound by 128 samples each; a note that ends still lets them ring out
    int lat = 0;                  // the browser's 2x-oversampled shaper is heard 128 samples later; matched so timing is the same
    Biquad filt, vt, shelf;
    double fcur = 0, fCoef = 0, clkPos = 0, fmMul = 1;
    double bp[5] {}; Biquad bLo[5], bHi[5];   // CHOP SHAPE bands: read positions and filters
    LadderState ld, xld[4]; Biquad xbq[4]; double xfc[4] {};   // ladder states (main + stacked), stacked biquads and their cutoffs
    float pan0 = 0;                 // the note's own pan (the PAN LFO moves around it)
    float gl = 1, gr = 1, xl = 0, xr = 0;   // StereoPanner gains (gl/gr) and cross terms for stereo sources
    bool stereo = false;
};

// A track's insert EQ (the screen's graphic EQ, as the browser builds it: a chain of biquads + output level) and the
// frequency ducker (a peaking band that dips when another track hits).
struct InsertEq
{
    static constexpr int maxBands = 24;
    int n = 0;
    int type[maxBands] {}; float f[maxBands] {}, q[maxBands] {}, g[maxBands] {};
    float out = 1;
    bool dk = false; float dkF = 55, dkQ = .7f;
    bool cmp = false; float cth = -24, cra = 4, cat = .003f, cre = .25f, cmk = 1;   // the insert compressor (threshold dB, ratio, attack s, release s, make-up linear)
};

//==============================================================================
// TRACK STRIP CHAOS (stage 2, step 4; SHRED and WARP since 0.11.0) — the screen's CHAOS worklet, line for line (METAL / NATURE / AMBIENT; the screen measured
// it sample-identical to its node version, which is what plays there). The screen draws the random values (WILD included) and
// sends each stage's numbers, so the app builds the very same stage. Each stage ends in the soft limiter; the last one can delay
// the right channel (CHAOS width).
struct CxDL
{
    std::vector<float> b[2]; int n = 0, w = 0;
    void init (double sec, double sr) { n = (int) std::ceil (sec * sr) + 4; b[0].assign ((size_t) n, 0.f); b[1].assign ((size_t) n, 0.f); w = 0; }
    inline float rd (int ch, double d) const { double p = w - d; while (p < 0) p += n; const int i = (int) p; const float f = (float) (p - i); const int j = i + 1 >= n ? 0 : i + 1; const auto& B = b[ch]; return B[(size_t) i] + (B[(size_t) j] - B[(size_t) i]) * f; }
    inline void wr (int ch, float x) { b[ch][(size_t) w] = x; }
    inline void adv() { if (++w >= n) w = 0; }
};
struct CxFQ
{
    float b[2][128] {}; int i = 0, n = 128;   // n = 127 where the loop's value re-enters one sample later anyway (WARP)
    inline float fx (int ch, float v) { const float o = b[ch][i]; b[ch][i] = v; return o; }
    inline void fa() { if (++i >= n) i = 0; }
};
struct CxBQ   // the worklet's own biquad: lp / hp (Q in dB), bp (Q plain), pk
{
    int type = 0; double f = 1000, Q = .7, G = 0, b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; double z[2][4] {};
    void set (int ty, double fr, double q, double sr, double g = 0) { type = ty; G = g; setF (fr, q, sr); }
    void setF (double fr, double q, double sr)
    {
        const double ny = sr / 2; fr = juce::jmax (10.0, juce::jmin (ny * .999, fr)); f = fr; Q = q;
        const double w = 2 * juce::MathConstants<double>::pi * fr / sr, cs = std::cos (w), sn = std::sin (w);
        double B0, B1, B2, A0, A1, A2, al;
        if (type == 0 || type == 1) { al = sn / (2 * std::pow (10.0, q / 20)); if (type == 0) { B0 = (1 - cs) / 2; B1 = 1 - cs; B2 = B0; } else { B0 = (1 + cs) / 2; B1 = -(1 + cs); B2 = B0; } A0 = 1 + al; A1 = -2 * cs; A2 = 1 - al; }
        else if (type == 2) { al = sn / (2 * q); B0 = al; B1 = 0; B2 = -al; A0 = 1 + al; A1 = -2 * cs; A2 = 1 - al; }
        else { const double A = std::pow (10.0, G / 40); al = sn / (2 * q); B0 = 1 + al * A; B1 = -2 * cs; B2 = 1 - al * A; A0 = 1 + al / A; A1 = -2 * cs; A2 = 1 - al / A; }
        b0 = B0 / A0; b1 = B1 / A0; b2 = B2 / A0; a1 = A1 / A0; a2 = A2 / A0;
    }
    inline float run (int ch, double x) { double* zz = z[ch]; const double y = b0 * x + b1 * zz[0] + b2 * zz[1] - a1 * zz[2] - a2 * zz[3]; zz[1] = zz[0]; zz[0] = x; zz[3] = zz[2]; zz[2] = y; return (float) y; }
};

struct CxStage
{
    enum { metal = 0, nature = 1, ambient = 2, shred = 3, warp = 4 };
    int m = ambient; double A = 0, fb = 0, ph = 0;
    // METAL
    struct Comb { CxDL D; double d = 1; CxBQ lp; CxFQ F; };
    std::vector<Comb> combs; CxBQ hp; double rf = 0;
    // NATURE
    struct Band { double f = 0, Q = 1, dep = 0, r = 0; bool sine = false; CxBQ q; double ph = 0; };
    std::vector<Band> bands; CxDL D; double dd = 1; int cnt = 0; CxFQ F;
    // AMBIENT
    struct Line { CxDL D; double d = 1, r = 0, ph = 0, pan = 0; CxBQ f; CxFQ F; };
    std::vector<Line> lines; CxBQ lp;
    // SHRED: drive ×(1+28A) → the SHRED curve (2× oversampled) → square gate → a short delay swept by a saw → peaking boost
    double lr = 0, sr2 = 0, ph2 = 0; int gr1 = 0, gr2 = 0, sr1_ = 0, sr2_ = 0; float gfac = 0, sfac = 0; Os2xShaper os[2]; CxBQ pk;
    // WARP: a delay wobbled by S&H steps and a triangle → band-pass with a short negative feedback loop
    float sh[64] {}; int shC = 16, shN = 48000, shSt = 3000; double shInc = 0;
    double shr = 0, tr = 0, sp = 0, tp = 0, r2d = 1; int tr1 = 0, tr2 = 0; float tfac = 0; CxDL R; float fv[2] {}; CxBQ bp;
    inline float shAt (int i) const { i %= shN; return sh[juce::jmin (shC - 1, i / shSt)]; }
    static float shredCurve (float x)   // SHRC: 2048 points of round(clamp(sin 7u·.6 + tanh 9u·.7)·10)/10
    {
        struct T { float c[2048]; T() { for (int i = 0; i < 2048; ++i) { const double u = i / 1023.5 - 1, f = std::sin (u * 7) * .6 + std::tanh (u * 9) * .7; c[i] = (float) (std::round (juce::jlimit (-1.0, 1.0, f) * 10) / 10); } } };
        static const T t; const float v = (x + 1.f) / 2.f * 2047.f;
        if (v <= 0) return t.c[0];
        if (v >= 2047) return t.c[2047];
        const int i = (int) v; return t.c[i] + (t.c[i + 1] - t.c[i]) * (v - (float) i);
    }
};

struct CxChain
{
    std::vector<CxStage> st;
    double chp = 0; CxDL cpb;   // CHAOS width: the right channel later by chp samples (fractional, like the browser's DelayNode)
    float ig = 0, g = 1, gT = 1, gTau = .2f; juce::int64 fadeAt = -1; bool fast = false;
    std::atomic<bool> done { false };

    static float lim (float x)   // LIMC: 1024 points of tanh(1.6x)/tanh(1.6)
    {
        constexpr int N = 1024;
        auto C = [] (int i) { const double u = i / 511.5 - 1; return (float) (std::tanh (u * 1.6) / std::tanh (1.6)); };
        const float v = (x + 1.f) / 2.f * (N - 1);
        if (v <= 0) return C (0);
        if (v >= N - 1) return C (N - 1);
        const int i = (int) v; const float f = v - (float) i; const float a = C (i);
        return a + (C (i + 1) - a) * f;
    }
    static void pan (double p, float L, float R, float& oL, float& oR)
    {
        if (p <= 0) { const double x = p + 1, gl = std::cos (x * juce::MathConstants<double>::pi / 2), gr = std::sin (x * juce::MathConstants<double>::pi / 2); oL = (float) (L + R * gl); oR = (float) (R * gr); return; }
        const double gl = std::cos (p * juce::MathConstants<double>::pi / 2), gr = std::sin (p * juce::MathConstants<double>::pi / 2); oL = (float) (L * gl); oR = (float) (R + L * gr);
    }

    // one sample through every stage (the worklet's process loop)
    void run (float& L, float& R, double sr)
    {
        for (size_t si = 0; si < st.size(); ++si)
        {
            auto& s = st[si]; const double A = s.A; const bool last = si + 1 == st.size();
            float wL = 0, wR = 0, dL = L, dR = R;
            if (s.m == CxStage::metal)
            {
                float bL = 0, bR = 0;
                for (auto& k : s.combs)
                {
                    for (int ch = 0; ch < 2; ++ch) { const float x = ch ? R : L, o = k.D.rd (ch, k.d), f = k.lp.run (ch, o); k.D.wr (ch, x + k.F.fx (ch, (float) (f * s.fb))); if (ch) bR += f; else bL += f; }
                    k.D.adv(); k.F.fa();
                }
                const double rm = std::sin (2 * juce::MathConstants<double>::pi * s.ph) * .7 * A; s.ph += s.rf / sr; if (s.ph >= 1) s.ph -= 1;
                bL += (float) (L * rm); bR += (float) (R * rm); bL *= .32f; bR *= .32f;
                wL = (float) (s.hp.run (0, bL) * A * 1.2); wR = (float) (s.hp.run (1, bR) * A * 1.2);
                dL = (float) (L * (1 - A * .8)); dR = (float) (R * (1 - A * .8));
            }
            else if (s.m == CxStage::nature)
            {
                if ((s.cnt++ & 7) == 0)
                    for (auto& b : s.bands)
                    {
                        const double lv = b.sine ? std::sin (2 * juce::MathConstants<double>::pi * b.ph) : (b.ph < .25 ? 4 * b.ph : b.ph < .75 ? 2 - 4 * b.ph : 4 * b.ph - 4);
                        b.q.setF (b.f + lv * b.dep, b.q.Q, sr);
                    }
                for (auto& b : s.bands) { b.ph += b.r / sr; if (b.ph >= 1) b.ph -= 1; }
                for (int ch = 0; ch < 2; ++ch)
                {
                    const float x = ch ? R : L; float bus = 0;
                    for (auto& b : s.bands) bus += b.q.run (ch, x);
                    bus *= 1.8f;
                    const float o = s.D.rd (ch, s.dd), h = s.hp.run (ch, o);
                    s.D.wr (ch, bus + s.F.fx (ch, (float) (h * s.fb)));
                    const float w = (float) ((bus + h * .6) * A); if (ch) wR = w; else wL = w;
                }
                s.D.adv(); s.F.fa();
                dL = (float) (L * (1 - A * .7)); dR = (float) (R * (1 - A * .7));
            }
            else if (s.m == CxStage::shred)
            {
                const auto& O = ChromeOsc::get();
                const double g = .5 + .5 * juce::jmin (1.0, A * 1.3) * O.value (2, s.gr1, s.gr2, s.gfac, s.ph);
                s.ph += s.lr / sr; if (s.ph >= 1) s.ph -= 1;
                const double sw = O.value (3, s.sr1_, s.sr2_, s.sfac, s.ph2); s.ph2 += s.sr2 / sr; if (s.ph2 >= 1) s.ph2 -= 1;
                const double dd = juce::jlimit (0.0, .05, .006 + sw * .004 * A) * sr;
                for (int ch = 0; ch < 2; ++ch)
                {
                    const float x = (float) ((ch ? R : L) * (1 + A * 28));
                    const float y = (float) (s.os[ch].run (x, CxStage::shredCurve) * g);
                    s.D.wr (ch, y);
                    const float pk = (float) (s.pk.run (ch, s.D.rd (ch, dd)) * .32 * A);
                    if (ch) wR = pk; else wL = pk;
                }
                s.D.adv();
                dL = (float) (L * (1 - A)); dR = (float) (R * (1 - A));
            }
            else if (s.m == CxStage::warp)
            {
                // the screen's S&H buffer played back like the browser's buffer source (float rate, linear interpolation, looped)
                const int i0 = (int) s.sp; const float fr = (float) (s.sp - i0);
                const double shv = s.shAt (i0) + (s.shAt (i0 + 1) - s.shAt (i0)) * fr;
                s.sp += s.shInc; if (s.sp >= s.shN) s.sp -= s.shN;
                const double tr = ChromeOsc::get().value (1, s.tr1, s.tr2, s.tfac, s.tp); s.tp += s.tr / sr; if (s.tp >= 1) s.tp -= 1;
                const double dd = juce::jlimit (0.0, .2, .04 + shv * .025 * A + tr * .007 * A) * sr;
                for (int ch = 0; ch < 2; ++ch)
                {
                    const float x = ch ? R : L; s.D.wr (ch, x);
                    const float o = s.D.rd (ch, dd), b = s.bp.run (ch, o + s.fv[ch]);
                    s.R.wr (ch, b); s.fv[ch] = s.F.fx (ch, (float) (s.R.rd (ch, s.r2d) * -s.fb));
                    const float w = (float) (b * 2.6 * A); if (ch) wR = w; else wL = w;
                }
                s.D.adv(); s.R.adv(); s.F.fa();
                dL = (float) (L * (1 - A)); dR = (float) (R * (1 - A));
            }
            else
            {
                const float lL = s.lp.run (0, L), lR = s.lp.run (1, R); float mL = 0, mR = 0;
                for (auto& k : s.lines)
                {
                    const double md = std::sin (2 * juce::MathConstants<double>::pi * k.ph) * .003 * sr; k.ph += k.r / sr; if (k.ph >= 1) k.ph -= 1;
                    const double d = juce::jmax (1.0, k.d + md);
                    const float oL = k.D.rd (0, d), oR = k.D.rd (1, d), fL = k.f.run (0, oL), fR = k.f.run (1, oR);
                    k.D.wr (0, lL + k.F.fx (0, (float) (fL * s.fb))); k.D.wr (1, lR + k.F.fx (1, (float) (fR * s.fb))); k.D.adv(); k.F.fa();
                    float pL, pR; pan (k.pan, fL, fR, pL, pR); mL += pL; mR += pR;
                }
                wL = (float) (mL * .3 * A * .75); wR = (float) (mR * .3 * A * .75);
                dL = (float) (L * (1 - A * .55)); dR = (float) (R * (1 - A * .55));
            }
            float sL = dL + wL, sR = dR + wR;
            if (last && chp > 0) { cpb.wr (1, sR); sR = cpb.rd (1, chp); cpb.adv(); }
            L = lim (sL); R = lim (sR);
        }
    }

    // facetNatCx stage list → a chain (message thread: it allocates)
    static std::unique_ptr<CxChain> fromVar (const juce::var& v, double sr)
    {
        auto c = std::make_unique<CxChain>();
        const double chp = (double) v["chp"];
        c->chp = chp > 0 ? chp * .016 * sr : 0;
        if (c->chp > 0) c->cpb.init (.05, sr);
        if (auto* a = v["st"].getArray())
            for (auto& sv : *a)
            {
                CxStage s; const juce::String m = sv["m"].toString(); s.A = (double) sv["A"]; s.fb = (double) sv["fb"];
                if (m == "METAL")
                {
                    s.m = CxStage::metal; s.rf = (double) sv["rf"];
                    if (auto* cs = sv["combs"].getArray()) for (auto& k : *cs) { CxStage::Comb cb; cb.D.init (.1, sr); cb.d = juce::jmax (1.0, sr / (double) k[0]); cb.lp.set (0, (double) k[1], -3.5, sr); s.combs.push_back (std::move (cb)); }
                    s.hp.set (1, 160, .7, sr);
                }
                else if (m == "NATURE")
                {
                    s.m = CxStage::nature;
                    if (auto* bs = sv["bands"].getArray()) for (auto& k : *bs) { CxStage::Band b; b.f = k[0]; b.Q = k[1]; b.dep = k[2]; b.r = k[3]; b.sine = (bool) k[4]; b.q.set (2, b.f, b.Q, sr); s.bands.push_back (b); }
                    s.D.init (2.2, sr); s.dd = juce::jmax (1.0, (double) sv["dly"] * sr); s.hp.set (1, 650, -3.5, sr);
                }
                else if (m == "SHRED")
                {
                    s.m = CxStage::shred; s.lr = (double) (float) (double) sv["lr"]; s.sr2 = (double) (float) (double) sv["sr2"];
                    ChromeOsc::prep (s.lr, sr, s.gr1, s.gr2, s.gfac); ChromeOsc::prep (s.sr2, sr, s.sr1_, s.sr2_, s.sfac);
                    s.D.init (.05, sr); s.pk.set (3, juce::jlimit (20.0, 20000.0, (double) sv["pkf"]), 4, sr, 9 * s.A);
                }
                else if (m == "WARP")
                {
                    s.m = CxStage::warp; s.shr = (double) (float) (double) sv["shr"]; s.tr = (double) (float) (double) sv["tr"];
                    auto& LT = LfoTables::get(); const int nc = LT.shCount.load (std::memory_order_acquire);
                    if (nc > 0) { s.shC = nc; s.shN = LT.shN; s.shSt = LT.shSt; for (int k = 0; k < nc; ++k) s.sh[k] = LT.sh[k]; }   // the screen's whole S&H buffer
                    else if (auto* a = sv["sh"].getArray()) { s.shC = juce::jmin (16, a->size()); s.shN = 48000; s.shSt = 3000; for (int k = 0; k < s.shC; ++k) s.sh[k] = (float) (double) (*a)[k]; }
                    s.shInc = s.shr * s.shN / sr; s.F.n = 127;
                    ChromeOsc::prep (s.tr, sr, s.tr1, s.tr2, s.tfac);
                    s.D.init (.2, sr); s.R.init (.5, sr); s.r2d = juce::jmax (1.0, (double) sv["r2"] * sr);
                    s.bp.set (2, juce::jlimit (20.0, 20000.0, (double) sv["bpf"]), 1.3, sr);
                }
                else if (m == "AMBIENT")
                {
                    s.m = CxStage::ambient; s.lp.set (0, (double) sv["lpf"], .6, sr);
                    int k = 0;
                    if (auto* ls = sv["lines"].getArray()) for (auto& x : *ls) { CxStage::Line l; l.D.init (2.2, sr); l.d = juce::jmax (1.0, (double) x[0] * sr); l.r = x[1]; l.pan = (k++ % 2) ? -.75 : .75; l.f.set (0, (double) sv["lf"], -3.5, sr); s.lines.push_back (std::move (l)); }
                }
                else continue;
                c->st.push_back (std::move (s));
            }
        return c;
    }
};


// LOOP BAKE (stage 2, step 6): a track the screen sees left alone plays two recorded takes of its loop (voices + strip, before the
// fader) instead of computing them; the fader, low-cut, insert and SEND stay live. Buffers are made on the message thread.
struct BakeData
{
    int L = 0; juce::int64 b0 = 0; int state = 0;   // 0 waiting for the loop start, 1 recording take A, 2 take B, 3 playing
    int take = 0, pos = 0; float g = 1, gT = 1; bool fading = false;
    std::vector<float> buf[2][2];
    std::atomic<bool> done { false };
};
struct BakeEvent { int track; double whenMs; BakeData* data; };

// TAPS (0.32.0, engine 29): what the screen looks at — spectra, scopes, meters — while the sound is made here. A tap keeps the last 4096
// samples (mono); only the taps the screen asks for are written. SKIP BACK keeps the last 30 s of the output for LAB.
struct Tap
{
    static constexpr int N = 4096;
    std::vector<float> b = std::vector<float> ((size_t) N, 0.f); std::atomic<juce::int64> w { 0 }; std::atomic<bool> on { false };
    void write (const float* L, const float* R, int n, juce::int64 now)
    {
        if (! on.load (std::memory_order_relaxed)) return;
        const auto w0 = w.load (std::memory_order_relaxed);
        if (now != w0) { if (now < w0 || now - w0 >= N) std::fill (b.begin(), b.end(), 0.f); else for (auto k = w0; k < now; ++k) b[(size_t) (k & (N - 1))] = 0; }
        for (int i = 0; i < n; ++i) b[(size_t) ((now + i) & (N - 1))] = (L[i] + R[i]) * .5f;
        w.store (now + n, std::memory_order_release);
    }
    // adds the W samples that end at `end` (what was not written is silence)
    void read (float* o, int W, juce::int64 end) const
    {
        const auto e = w.load (std::memory_order_acquire);
        for (int i = 0; i < W; ++i) { const auto k = end - W + i; if (k >= 0 && k < e && k >= e - N) o[i] += b[(size_t) (k & (N - 1))]; }
    }
};
struct BackRing
{
    std::vector<int16_t> b; int frames = 0; std::atomic<juce::int64> w { 0 };
    void prepare (double sr) { frames = (int) (34 * sr); b.assign ((size_t) frames * 2, 0); w.store (0); }
    static inline int16_t q (float x) { return (int16_t) (juce::jlimit (-1.f, 1.f, x) * 32767.f); }
    void write (const float* L, const float* R, int n)
    {
        if (frames == 0) return;
        auto k = w.load (std::memory_order_relaxed); int p = (int) (k % frames);
        for (int i = 0; i < n; ++i) { b[(size_t) p * 2] = q (L[i]); b[(size_t) p * 2 + 1] = q (R[i]); if (++p >= frames) p = 0; }
        w.store (k + n, std::memory_order_release);
    }
    std::vector<int16_t> last (double sr) const
    {
        const auto e = w.load (std::memory_order_acquire); const int n = (int) juce::jmin (e, (juce::int64) (30 * sr), (juce::int64) frames); std::vector<int16_t> o ((size_t) n * 2);
        int p = frames > 0 ? (int) ((e - n) % frames) : 0; for (int i = 0; i < n; ++i) { o[(size_t) i * 2] = b[(size_t) p * 2]; o[(size_t) i * 2 + 1] = b[(size_t) p * 2 + 1]; if (++p >= frames) p = 0; }
        return o;
    }
};

struct StripSet { float lo = 0, hi = 0, ring = 0, rhz = 20; };
struct CxEvent { int track; double whenMs; CxChain* chain; bool quick; float tail; };

struct Track
{
    static constexpr int maxVoices = 16;
    Voice voices[maxVoices];
    juce::int64 relAt[8] {}; int relId[8] {}; int nRel = 0;
    juce::int64 chkAt[8] {}; int nChk = 0;   // CHOKE GROUP cuts from the screen waiting for their moment
    // XY PAD bus (the screen's pmBus): targets, current values (one-pole like setTargetAtTime), the free-running VIB and TREM sines,
    // and this block's values per sample for the notes that follow it
    float pmT[5] { 0, 0, 5.6f, 0, 0 }, pmV[5] { 0, 0, 5.6f, 0, 0 }, pmVtau = .2f; double vibPh = 0, tremPh = 0; bool pmOn = false;
    std::vector<float> pmDet = std::vector<float> (8192), pmTrem = std::vector<float> (8192), pmCut = std::vector<float> (8192);   // KEY releases waiting for their note to start
    struct Dirt { Os2xShaper sh[3]; float cu[2048] {}; };
    Tap tapPre, tapPost; std::atomic<float> pk { 0 };                // before / after the insert, and the level since the last look (0.32.0)
    struct Shp { Os2xShaper d[2], f[2]; };
    std::vector<Shp> shp = std::vector<Shp> ((size_t) maxVoices);     // DRIVE / FOLD: the browser's 2× oversampled shapers per voice slot (0.32.0)
    std::vector<Dirt> dirt = std::vector<Dirt> ((size_t) maxVoices);   // DIRT shaper state and curve per voice slot (on the heap)
    std::atomic<float> vol { .9f }, hz { 10.f }, wet { 0.f };
    float volNow = .9f, hzNow = -1, wetNow = 0;
    bool wasBusy = false, sending = false, used = false;   // used: a lane that has played at least one note
    juce::AudioBuffer<float> snd;   // what goes to the SEND board this block
    // strip (LOW / HIGH, RING, CHAOS): settings from the message thread under the lock; CHAOS stages arrive as timed events
    juce::SpinLock stripLock; StripSet stripNext; std::atomic<bool> stripDirty { false }; std::atomic<bool> stripWant { false };
    StripSet stripT; bool stripOn = false, stripInit = false; float loNow = 0, hiNow = 0, ringNow = 0, rhzNow = 20; double ringPh = 0; juce::int64 ringAt = -1;   // ringAt: a SWAP lane's RING starts with its note, as the screen's per-note one
   
    Biquad loBq, hiBq; float dryNow = 1;
    CxChain* cx = nullptr; CxChain* fading[8] {}; bool fadingOld[8] {}; int nFading = 0;
    CxEvent pend[8] {}; juce::int64 pendAt[8] {}; int nPend = 0;
    juce::int64 quiet = 0; bool stripSleep = false;
    Biquad hp;
    // kick → bass dip: target values applied at given absolute samples
    struct DuckEv { juce::int64 at; float depth; };
    DuckEv ducks[8]; int nDucks = 0;
    float duckNow = 1, duckTarget = 1; juce::int64 duckBackAt = -1;
    juce::AudioBuffer<float> out;
    bool busy = false;
    // insert EQ: written by the message thread under the lock, picked up by the audio thread when it can take it
    juce::SpinLock eqLock; InsertEq eqNext; std::atomic<bool> eqDirty { false };
    InsertEq eqT, eqNow; Biquad eqBq[InsertEq::maxBands]; bool eqOn = false; float outNow = 1;
    Biquad dkBq; float dkGain = 0; double dkCoefS = 0;
    CompKernel comp; float mkNow = 1; bool compWas = false; juce::int64 compHold = 0;
    BakeData* bake = nullptr; BakeData* bakeOut = nullptr;   // bakeOut: a take fading out after the track went live again
    struct DkEv { juce::int64 at; float g, r; };
    DkEv dks[8]; int nDks = 0; float dkTarget = 0, dkTau = .003f; juce::int64 dkBackAt = -1; float dkBackTau = .04f;
};

struct DkHit { int track; double whenMs; float g, r; };

//==============================================================================
// MASTER (app 0.19.0, engine 16): the screen's master path for the app's tracks, node for node like the browser builds it:
//   mix (tracks + SEND return) → SMP EQ (low shelf 150 · peak 1.2 k · high shelf 5 k) → master EQ → master filter (+ 2 more)
//   → MASTER FX board → bus comp (dry / wet) → SMP level → GLUE (120 Hz split: highs through a slow compressor; tape curve
//   2× oversampled; 18 Hz high-pass; small room) → DJ isolator + touch filters (only while the mixer shows) → MASTER level
//   → 120 Hz split: highs through the master compressor → soft clipper (4× oversampled) → out
// The screen sends the settings (facetNatMaster) when they change; levels and filters glide like its setTargetAtTime.


struct MasterDesc
{
    static constexpr int maxPeq = 24;
    float eq[3] {};                                         // SMP EQ dB
    int nPeq = 0; int pt[maxPeq] {}; float pf[maxPeq] {}, pq[maxPeq] {}, pg[maxPeq] {}; float peqOut = 1;
    int ft[3] { 7, 7, 7 }; float ff[3] { 20000, 20000, 20000 }, fq[3] { .0001f, .0001f, .0001f };   // master filter + 2
    bool bcOn = false; float bcMix = 0, bcTh = -24, bcRa = 4, bcAt = .01f, bcRl = .2f, bcKn = 6, bcMk = 1;
    float sg = .8f; bool glue = true; ConvInst* room = nullptr;
    bool chain = false; float iso[3] { 1, 1, 1 };
    float sf[19] { 20000, .7f, 20, .7f, 800, 6, 0, 600, 0, 1400, 0, 700, 0, 1200, 0, 0, 3200, 0, 1 };
    float mg = 1; bool soft = true;
};

// a biquad whose frequency / Q / gain glide to their targets (recomputed every 32 samples, like a k-rate param would)
struct GlideBq
{
    Biquad b; int type = -1; float f = 0, q = 0, g = 0; bool init = false;
    void run (float* L, float* R, int n, int ty, float tf, float tq, float tg, double sr, float tau)
    {
        const float k = (float) (1.0 - std::exp (-32.0 / (juce::jmax (1.0e-4, (double) tau) * sr)));
        if (! init || ty != type) { type = ty; f = tf; q = tq; g = tg; init = true; b.set (type, f, q, sr, g); }
        for (int i0 = 0; i0 < n; i0 += 32)
        {
            const int e = juce::jmin (n, i0 + 32);
            if (f != tf || q != tq || g != tg)
            {
                f += (tf - f) * k; q += (tq - q) * k; g += (tg - g) * k;
                if (std::abs (f - tf) < 1.0e-3f * tf) f = tf;
                if (std::abs (q - tq) < 1.0e-5f) q = tq;
                if (std::abs (g - tg) < 1.0e-4f) g = tg;
                b.set (type, f, q, sr, g);
            }
            for (int i = i0; i < e; ++i) { L[i] = b.run (0, L[i]); R[i] = b.run (1, R[i]); }
        }
    }
};

//==============================================================================
// DJ DECKS in the app (0.30.0, engine 27): the screen's deck, node for node — its player (td-deck: speed glides, brake, scratch, loop,
// short dip on a jump) → EQ (low shelf 120 · peak 1 k · high shelf 6 k) → low-pass → high-pass → XY FX (XyBus) → fader × crossfader
// → joins after the GLUE, before the isolator (the screen's E.sum). The screen keeps its own silent copy (positions, headphone cue,
// meters) and sends every command with the moment it was meant for; a start or a jump that arrives late catches up at once, and the
// screen's position is compared now and then so the two never drift apart.
struct DeckCmd { int d = 0, t = 0; double whenMs = 0, a = 0, b = 0; bool on = false, brake = false; const SampleBuf* buf = nullptr; };   // t: 0 load 1 play 2 seek 3 rate 4 scratch 5 loop 6 sync
struct DeckParams { float eq[3] {}, lpF = 22000, lpQ = .8f, hpF = 10, hpQ = .8f, fader = .6f, xf = 1, cue = 0; };
struct Deck
{
    const SampleBuf* buf = nullptr;
    double pos = 0, v = 0, rate = 1, sr0 = 0, la = 0, lb = 0, pend = -1, slew = 0, err = 0; int slewN = 0, errN = 0;
    bool play = false, brk = false, scr = false, lon = false; double g = 1;
    DeckParams T; float fader = .6f, xf = 1, cue = 0;
    GlideBq eq[3], lp, hp; XyBus xy; juce::int64 quiet = 1 << 30;
    std::vector<float> a, b, wl, wr;

    void prepare (double sr, int maxN) { for (auto* q : { &a, &b, &wl, &wr }) q->assign ((size_t) maxN, 0.f); xy.prepare (sr, maxN); for (auto& e : eq) e = GlideBq(); lp = hp = GlideBq(); }
    void grow (int maxN) { for (auto* q : { &a, &b, &wl, &wr }) q->assign ((size_t) maxN, 0.f); xy.grow (maxN); }
    bool moving() const { return play || scr || pend >= 0 || g < 1 || std::abs (v) >= 1e-5; }

    // one engine sample of the player; ratio: deck samples per engine sample
    void step (double ratio, float& l, float& r)
    {
        l = r = 0; if (buf == nullptr) return;
        const double tg = scr ? sr0 : (play ? rate : 0), k = scr ? .02 : (brk ? .00005 : .0016);
        v += (tg - v) * (ratio == 1.0 ? k : 1.0 - std::pow (1.0 - k, ratio));
        const double dg = ratio / 96.0;
        if (pend >= 0) { g -= dg; if (g <= 0) { g = 0; pos = pend; pend = -1; } } else if (g < 1) g = juce::jmin (1.0, g + dg);
        const int len = buf->data.getNumSamples() - 2, i0 = (int) pos; const float f = (float) (pos - i0);
        if (i0 >= 0 && i0 < len)
        {
            const float* L = buf->data.getReadPointer (0); const float* R = buf->data.getReadPointer (buf->data.getNumChannels() > 1 ? 1 : 0);
            l = (L[i0] + (L[i0 + 1] - L[i0]) * f) * (float) g; r = (R[i0] + (R[i0 + 1] - R[i0]) * f) * (float) g;
        }
        double p = pos + v * ratio;
        if (slewN > 0) { p += slew; --slewN; }
        if (lon && v > 0 && p >= lb && lb > la) p = la + (p - lb);
        if (p < 0) p = 0;
        if (p >= len) { p = len; if (play && ! scr) play = false; }
        pos = p;
    }
    void run (const DeckCmd& c, juce::int64 late, double ratio, double sr)
    {
        late = juce::jlimit ((juce::int64) 0, (juce::int64) (.4 * sr), late);
        juce::int64 ff = 0;
        if (c.t == 0) { buf = c.buf; pos = 0; v = 0; play = false; lon = false; pend = -1; slewN = 0; errN = 0; err = 0; }
        else if (c.t == 1) { if (c.on && ! play && std::abs (v) < 1e-4) ff = late; play = c.on; brk = c.brake && ! c.on; }
        else if (c.t == 2) { pend = juce::jmax (0.0, c.a); if (play) ff = late; slewN = 0; errN = 0; err = 0; }
        else if (c.t == 3) rate = c.a;
        else if (c.t == 4) { scr = c.on; sr0 = c.a; errN = 0; err = 0; }
        else if (c.t == 5) { lon = c.on; la = c.a; lb = c.b; errN = 0; err = 0; }
        else if (c.t == 6 && play && ! scr && pend < 0 && slewN == 0 && buf != nullptr)
        {   // where the screen was at that moment, against where this deck was
            const double here = pos - v * ratio * (double) late, e = c.a - here;
            if (lon && std::abs (e) > .25 * (lb - la)) return;
            err = errN == 0 ? e : err + (e - err) * .3; ++errN;
            if (errN >= 4 && std::abs (err) > .02 * buf->sampleRate) { pend = pos + err; errN = 0; err = 0; }
            else if (errN >= 4 && std::abs (err) > .0015 * buf->sampleRate) { slewN = (int) sr; slew = juce::jlimit (-.004, .004, err / slewN); errN = 0; err = 0; }   // a hair faster / slower for a second
        }
        float x, y; for (juce::int64 k = 0; k < ff; ++k) step (ratio, x, y);
    }
};
struct DeckBox
{
    Deck d[4]; double rate = 48000;
    juce::AbstractFifo fifo { 256 }; DeckCmd ring[256];
    struct Wait { DeckCmd c; juce::int64 at; }; Wait wait[256]; int nWait = 0;
    juce::SpinLock pl; DeckParams pn[4]; std::atomic<bool> pd { false };

    void prepare (double sr, int maxN) { rate = sr; for (auto& x : d) x.prepare (sr, maxN); }
    void grow (int maxN) { for (auto& x : d) x.grow (maxN); }
    void push (const DeckCmd& c) { int s1, n1, s2, n2; fifo.prepareToWrite (1, s1, n1, s2, n2); if (n1 + n2 > 0) ring[n1 > 0 ? s1 : s2] = c; fifo.finishedWrite (n1 + n2 > 0 ? 1 : 0); }
    void setParams (int k, const DeckParams& p) { if (k < 0 || k > 3) return; const juce::SpinLock::ScopedLockType sl (pl); pn[k] = p; pd.store (true); }
    bool live() const { if (nWait > 0) return true; for (auto& x : d) if (x.buf != nullptr && (x.moving() || x.quiet < (juce::int64) (4 * rate))) return true; return false; }

    template <typename TS> void poll (TS&& toSample)
    {
        int s1, n1, s2, n2; fifo.prepareToRead (fifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k) if (nWait < 256) { const auto& c = ring[k < n1 ? s1 + k : s2 + k - n1]; wait[nWait++] = { c, toSample (c.whenMs) }; }
        fifo.finishedRead (n1 + n2);
        for (auto& x : d) x.xy.poll (0, 0, toSample);
        if (pd.load()) { const juce::SpinLock::ScopedTryLockType sl (pl); if (sl.isLocked()) { for (int k = 0; k < 4; ++k) d[k].T = pn[k]; pd.store (false); } }
    }
    // adds the decks to L/R, and what the headphones hear (before the fader) to cL/cR
    void render (float* L, float* R, int n, juce::int64 now, float* cL = nullptr, float* cR = nullptr)
    {
        for (int k = 0; k < 4; ++k)
        {
            auto& D = d[k]; const double ratio = D.buf != nullptr ? D.buf->sampleRate / rate : 1.0;
            int i = 0; float* a = D.a.data(); float* b = D.b.data(); if ((int) D.a.size() < n) return;
            const bool was = D.moving() || D.quiet < (juce::int64) (4 * rate);
            bool any = false;
            while (i < n)
            {
                int e = n;
                for (int w = 0; w < nWait; ++w)   // in the order they were sent
                {
                    if (wait[w].c.d != k) continue;
                    const juce::int64 at = wait[w].at - now;
                    if (at <= i) { D.run (wait[w].c, i - at, wait[w].c.t == 0 ? 1.0 : ratio, rate); wait[w].c.d = -1; any = true; continue; }
                    if (at < n) e = (int) at;
                    break;
                }
                const double rt = D.buf != nullptr ? D.buf->sampleRate / rate : 1.0;
                if (! D.moving()) { std::fill (a + i, a + e, 0.f); std::fill (b + i, b + e, 0.f); D.v = 0; }
                else for (int j = i; j < e; ++j) D.step (rt, a[j], b[j]);
                i = e;
            }
            if (D.buf == nullptr || (! was && ! any && ! D.moving())) continue;
            D.eq[0].run (a, b, n, 5, 120, .707f, D.T.eq[0], rate, .012f);
            D.eq[1].run (a, b, n, 6, 1000, .7f, D.T.eq[1], rate, .012f);
            D.eq[2].run (a, b, n, 4, 6000, .707f, D.T.eq[2], rate, .012f);
            D.lp.run (a, b, n, 1, D.T.lpF, D.T.lpQ, 0, rate, .012f);
            D.hp.run (a, b, n, 2, D.T.hpF, D.T.hpQ, 0, rate, .012f);
            if (D.xy.process (a, b, D.wl.data(), D.wr.data(), n, now)) for (int j = 0; j < n; ++j) { a[j] += D.wl[(size_t) j]; b[j] += D.wr[(size_t) j]; }
            float pk = 0; const float kg = XyBus::kf (.012, rate);
            if (D.cue > 1.0e-5f || D.T.cue > 0) { const float kc = XyBus::kf (.01, rate); for (int j = 0; j < n; ++j) { if (cL != nullptr) { cL[j] += a[j] * D.cue; cR[j] += b[j] * D.cue; } D.cue += (D.T.cue - D.cue) * kc; } }
            for (int j = 0; j < n; ++j)
            {
                pk = juce::jmax (pk, std::abs (a[j]), std::abs (b[j]));
                const float q = D.fader * D.xf; L[j] += a[j] * q; R[j] += b[j] * q;
                D.fader += (D.T.fader - D.fader) * kg; D.xf += (D.T.xf - D.xf) * kg;
            }
            if (pk > 1.0e-6f) D.quiet = 0; else D.quiet += n;
        }
        int keep = 0; for (int w = 0; w < nWait; ++w) if (wait[w].c.d >= 0) { if (keep != w) wait[keep] = wait[w]; ++keep; } nWait = keep;
    }
};

// ONE-SHOTS on the FORGE bus (0.30.0): EVOLVE's hits and risers, and its tape stop / backspin, which play back what the app itself has just
// played (a tap after MASTER FX, as the screen's evoTap) — the screen's own tap is silent while the app plays.
struct ShotEv { int kind = 0; double whenMs = 0; const SampleBuf* buf = nullptr; float g = 1, dur = .5f; };   // 0 sample · 1 tape stop · 2 backspin
struct ShotBox
{
    static constexpr int N = 32768;
    double sr = 48000; std::vector<float> tap = std::vector<float> ((size_t) N, 0.f); int tw = 0;
    juce::AbstractFifo fifo { 32 }; ShotEv ring[32];
    struct V { bool on = false; ShotEv e; juce::int64 at = 0, i = 0; double pos = 0; Biquad lp; std::vector<float> own; } v[8];
    ShotBox() { for (auto& x : v) x.own.assign ((size_t) N, 0.f); }
    void prepare (double r) { sr = r; for (auto& x : v) x.on = false; }
    void push (const ShotEv& e) { int s1, n1, s2, n2; fifo.prepareToWrite (1, s1, n1, s2, n2); if (n1 + n2 > 0) ring[n1 > 0 ? s1 : s2] = e; fifo.finishedWrite (n1 + n2 > 0 ? 1 : 0); }
    bool live() const { for (auto& x : v) if (x.on) return true; return false; }
    template <typename TS> void poll (juce::int64 now, TS&& toSample)
    {
        int s1, n1, s2, n2; fifo.prepareToRead (fifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = ring[k < n1 ? s1 + k : s2 + k - n1];
            for (auto& x : v) if (! x.on) { x.on = true; x.e = e; x.at = juce::jmax (now, toSample (e.whenMs)); x.i = 0; x.pos = 0; x.lp = Biquad(); break; }
        }
        fifo.finishedRead (n1 + n2);
    }
    void add (float* L, float* R, int n, juce::int64 now)   // into the FORGE bus (before the XY FX)
    {
        for (auto& x : v)
        {
            if (! x.on || x.at >= now + n) continue;
            const double dur = x.e.dur;
            for (int j = (int) juce::jmax ((juce::int64) 0, x.at - now); j < n; ++j, ++x.i)
            {
                if (x.e.kind == 0)
                {
                    const auto& B = x.e.buf->data; const int len = B.getNumSamples(), i0 = (int) x.pos; if (i0 + 1 >= len) { x.on = false; break; }
                    const float f = (float) (x.pos - i0); const float* a = B.getReadPointer (0); const float* b = B.getReadPointer (B.getNumChannels() > 1 ? 1 : 0);
                    L[j] += (a[i0] + (a[i0 + 1] - a[i0]) * f) * x.e.g; R[j] += (b[i0] + (b[i0 + 1] - b[i0]) * f) * x.e.g; x.pos += x.e.buf->sampleRate / sr; continue;
                }
                if (x.i == 0)   // take the last 0.7 s now (backwards for the backspin)
                {
                    for (int q = 0; q < N; ++q) x.own[(size_t) (x.e.kind == 2 ? N - 1 - q : q)] = tap[(size_t) ((tw + q) & (N - 1))];
                    x.pos = x.e.kind == 1 ? juce::jmax (0.0, N - dur * 1.2 * sr) : 0;
                }
                const double t = (double) x.i / sr; if (t > dur + .1) { x.on = false; break; }
                double r; float g;
                if (x.e.kind == 1) { r = t < dur ? std::pow (.05, t / dur) : .05; g = t < dur * .75 ? 1.f : (float) std::exp (-(t - dur * .75) / .05); }
                else { r = t < .12 ? 1.3 + 1.1 * t / .12 : (t < dur ? 2.4 * std::pow (.06 / 2.4, (t - .12) / (dur - .12)) : .06); g = t < dur * .8 ? 1.f : (float) std::exp (-(t - dur * .8) / .05); }
                const int i0 = (int) x.pos; float y = 0;
                if (i0 + 1 < N) y = x.own[(size_t) i0] + (x.own[(size_t) i0 + 1] - x.own[(size_t) i0]) * (float) (x.pos - i0);
                if (x.e.kind == 2) { if ((x.i & 15) == 0) x.lp.set (1, t < dur ? 12000 * std::pow (600.0 / 12000, t / dur) : 600, 1, sr); y = x.lp.run (0, y); }
                L[j] += y * g; R[j] += y * g; x.pos += r;
            }
        }
    }
    void feed (const float* L, const float* R, int n) { for (int i = 0; i < n; ++i) { tap[(size_t) tw] = (L[i] + R[i]) * .5f; tw = (tw + 1) & (N - 1); } }
};

// SCRATCH window (0.31.0, engine 28): one record on the FORGE bus — the deck's player alone and the CUT gate (1.5 ms), as the screen's window
// builds it. The screen keeps a silent copy that only tells where the record is.
struct PlateBox
{
    Deck D; double rate = 48000; float gate = 1, gateT = 1;
    juce::AbstractFifo fifo { 256 }; DeckCmd ring[256];
    struct Wait { DeckCmd c; juce::int64 at; }; Wait wait[256]; int nWait = 0;
    void prepare (double sr) { rate = sr; }
    void push (const DeckCmd& c) { int s1, n1, s2, n2; fifo.prepareToWrite (1, s1, n1, s2, n2); if (n1 + n2 > 0) ring[n1 > 0 ? s1 : s2] = c; fifo.finishedWrite (n1 + n2 > 0 ? 1 : 0); }
    bool live() const { return nWait > 0 || (D.buf != nullptr && D.moving()); }
    template <typename TS> void poll (TS&& toSample)
    {
        int s1, n1, s2, n2; fifo.prepareToRead (fifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k) if (nWait < 256) { const auto& c = ring[k < n1 ? s1 + k : s2 + k - n1]; wait[nWait++] = { c, toSample (c.whenMs) }; }
        fifo.finishedRead (n1 + n2);
    }
    void add (float* L, float* R, int n, juce::int64 now)
    {
        const float kg = (float) (1.0 - std::exp (-1.0 / (.0015 * rate))); int w = 0;
        for (int i = 0; i < n; ++i)
        {
            for (; w < nWait && wait[w].at <= now + i; ++w)
            {
                const auto& c = wait[w].c;
                if (c.t == 7) gateT = (float) c.a;
                else if (c.t == 0) { D.run (c, 0, 1.0, rate); D.scr = false; D.g = 1; gate = gateT = 1; }
                else D.run (c, 0, D.buf != nullptr ? D.buf->sampleRate / rate : 1.0, rate);
            }
            gate += (gateT - gate) * kg;
            if (D.buf == nullptr || ! D.moving()) { D.v = 0; continue; }
            float l, r; D.step (D.buf->sampleRate / rate, l, r); L[i] += l * gate; R[i] += r * gate;
        }
        for (int k = w; k < nWait; ++k) wait[k - w] = wait[k];
        nWait -= w;
    }
};

// METRONOME (0.31.0): the screen's click, straight to the output — after the master and after LIVE REC, so it is never recorded
struct ClickEv { double whenMs = 0; bool acc = false; };
struct ClickBox
{
    double rate = 48000; juce::AbstractFifo fifo { 64 }; ClickEv ring[64];
    struct V { bool on = false, acc = false; juce::int64 at = 0; } v[16];
    void prepare (double sr) { rate = sr; for (auto& x : v) x.on = false; }
    void push (const ClickEv& e) { int s1, n1, s2, n2; fifo.prepareToWrite (1, s1, n1, s2, n2); if (n1 + n2 > 0) ring[n1 > 0 ? s1 : s2] = e; fifo.finishedWrite (n1 + n2 > 0 ? 1 : 0); }
    template <typename TS> void poll (juce::int64 now, TS&& toSample)
    {
        int s1, n1, s2, n2; fifo.prepareToRead (fifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = ring[k < n1 ? s1 + k : s2 + k - n1]; const auto at = toSample (e.whenMs);
            if (at < now - (juce::int64) (.1 * rate)) continue;   // far too late to be a beat
            for (auto& x : v) if (! x.on) { x.on = true; x.acc = e.acc; x.at = juce::jmax (now, at); break; }
        }
        fifo.finishedRead (n1 + n2);
    }
    void add (float* L, float* R, int n, juce::int64 now)
    {
        for (auto& x : v)
        {
            if (! x.on || x.at >= now + n) continue;
            for (int i = (int) juce::jmax ((juce::int64) 0, x.at - now); i < n; ++i)
            {
                const double t = (double) (now + i - x.at) / rate; if (t >= .12) { x.on = false; break; }
                const double g = t < .001 ? .7 * t / .001 : t < .002 ? .7 : .7 * std::exp (-(t - .002) / .016);
                const float y = (float) (std::sin (juce::MathConstants<double>::twoPi * (x.acc ? 1760.0 : 1100.0) * t) * g * .45);
                L[i] += y; if (R != nullptr) R[i] += y;
            }
        }
    }
};

// HEADPHONE CUE (0.31.0): the DJ cue on a second output device. The main callback writes the cue mix into a ring; the second device
// reads it at its own pace — its clock is never quite the same, so the reading speed is nudged (up to 0.3 %) to keep the distance.
struct CueRing
{
    static constexpr int N = 65536;
    std::vector<float> b[2] = { std::vector<float> ((size_t) N), std::vector<float> ((size_t) N) };
    std::atomic<juce::int64> w { 0 }; std::atomic<double> inRate { 48000 }; std::atomic<int> inBlock { 256 };
    double pos = -1, fill = 0; int restarts = 0;
    void write (const float* L, const float* R, int n)
    {
        auto k = w.load (std::memory_order_relaxed);
        for (int i = 0; i < n; ++i, ++k) { b[0][(size_t) (k & (N - 1))] = L[i]; b[1][(size_t) (k & (N - 1))] = R[i]; }
        inBlock.store (n); w.store (k, std::memory_order_release);
    }
    void read (float* L, float* R, int n, double outRate)
    {
        const double base = inRate.load() / outRate, target = 2.0 * juce::jmax ((double) inBlock.load(), n * base) + 256, have = (double) w.load (std::memory_order_acquire);
        auto silent = [&] { std::fill_n (L, n, 0.f); if (R != nullptr) std::fill_n (R, n, 0.f); };
        if (pos < 0) { if (have < target + 4) { silent(); return; } pos = have - target; fill = target; }
        const double d = have - pos;
        if (d < n * base * 1.01 + 4 || d > target * 6) { pos = -1; ++restarts; silent(); return; }
        fill += (d - fill) * .02; const double r = base * (1.0 + juce::jlimit (-.003, .003, (fill - target) / target * .02));
        for (int i = 0; i < n; ++i, pos += r)
        {
            const auto k = (juce::int64) pos; const float f = (float) (pos - (double) k);
            for (int c = 0; c < 2; ++c)
            {
                float* o = c ? R : L; if (o == nullptr) continue;
                auto q = [&] (juce::int64 j) { return b[c][(size_t) (j & (N - 1))]; };
                const float y0 = q (k - 1), y1 = q (k), y2 = q (k + 1), y3 = q (k + 2);   // 4-point Hermite
                o[i] = ((.5f * (y3 - y0) + 1.5f * (y1 - y2)) * f + (y0 - 2.5f * y1 + 2 * y2 - .5f * y3)) * f * f + .5f * (y2 - y0) * f + y1;
            }
        }
    }
};
struct CueOut final : public juce::AudioIODeviceCallback
{
    juce::AudioDeviceManager dev; CueRing ring; std::atomic<bool> on { false }, right { false }; juce::String want; double rate = 48000;
    ~CueOut() override { close(); }
    void close() { if (want.isEmpty()) return; on.store (false); dev.removeAudioCallback (this); dev.closeAudioDevice(); want = {}; }
    juce::String open (const juce::String& name)
    {
        close(); if (name.isEmpty()) return {};
        juce::AudioDeviceManager::AudioDeviceSetup st; st.outputDeviceName = name; st.useDefaultInputChannels = false; st.useDefaultOutputChannels = true;
        auto err = dev.initialise (0, 2, nullptr, false, name, &st);
        if (err.isEmpty() && ! ok (name)) err = "device not available";
        if (err.isNotEmpty()) { dev.closeAudioDevice(); return err; }
        want = name; on.store (true); dev.addAudioCallback (this); return {};
    }
    bool ok (const juce::String& n) { auto* d = dev.getCurrentAudioDevice(); return d != nullptr && d->getName() == n; }
    // never on another device than the one picked: if it goes away, the cue must not come out of the speakers
    void audioDeviceAboutToStart (juce::AudioIODevice* d) override { rate = d->getCurrentSampleRate(); ring.pos = -1; right.store (d->getName() == want); }
    void audioDeviceStopped() override {}
    void audioDeviceIOCallbackWithContext (const float* const*, int, float* const* o, int nO, int n, const juce::AudioIODeviceCallbackContext&) override
    {
        for (int c = 0; c < nO; ++c) if (o[c]) juce::FloatVectorOperations::clear (o[c], n);
        if (on.load() && right.load() && nO > 0 && o[0] != nullptr) ring.read (o[0], nO > 1 ? o[1] : nullptr, n, rate);
    }
};

struct MasterBus
{
    Tap tapPre, tapPost, tapOut;   // before / after the master EQ, and the output (0.32.0)

    MasterDesc T;   // targets (audio thread copy)
    GlideBq eqB[3], peqB[MasterDesc::maxPeq], flt[3], sf[9];
    int peqSig = -1;
    float peqOut = 1, bcD = 1, bcW = 0, sg = .8f, isoIn = 0, byp = 1, isoG[3] { 1, 1, 1 }, mg = 1, rg = .07f, sfG = 1;
    bool first = true;
    CompKernel bc, glueK, mK;
    Biquad gLo[2], gHi[2], gHp, mLo[2], mHi[2], iso[8];
    Os2xShaper gOs[2]; Os4xShaper cOs[2];
    std::vector<float> b0, b1, b2, b3, b4, b5, rgBuf, xw[2];
    std::atomic<float> peak { 0 }, gr { 0 };
    double rate = 0; juce::int64 quietOut = 0;

    static float curveAt (const float* c, int N, float x)
    {
        const float v = (x + 1.f) * .5f * (float) (N - 1);
        if (v <= 0) return c[0];
        if (v >= (float) (N - 1)) return c[N - 1];
        const int k = (int) v; return c[k] + (c[k + 1] - c[k]) * (v - (float) k);
    }
    static const float* glueCurve() { static const std::vector<float> c = [] { std::vector<float> v (2048); for (int j = 0; j < 2048; ++j) { const double x = (j / 1023.5 - 1) * 3; v[(size_t) j] = (float) (std::tanh (.8 * x + .04 * x * x) / .8 / 3); } return v; }(); return c.data(); }
    static const float* clipCurve() { static const std::vector<float> c = [] { const int n = 4096; std::vector<float> v ((size_t) n); for (int j = 0; j < n; ++j) { const double x = (j / (double) (n - 1) * 2 - 1) * 2, a = std::abs (x); v[(size_t) j] = (float) std::copysign (a <= .75 ? a : .75 + .2 * std::tanh ((a - .75) / .2), x); } return v; }(); return c.data(); }

    void prepare (double sr, int maxN)
    {
        rate = sr;
        for (auto* v : { &b0, &b1, &b2, &b3, &b4, &b5, &rgBuf, &xw[0], &xw[1] }) v->assign ((size_t) maxN, 0.f);
        const double Q = juce::MathConstants<double>::sqrt2 * .5;
        for (int c = 0; c < 2; ++c) { gLo[c].set (1, 120, Q, sr); gHi[c].set (2, 120, Q, sr); mLo[c].set (1, 120, Q, sr); mHi[c].set (2, 120, Q, sr); }
        gHp.set (2, 18, 1.0, sr);
        for (int k = 0; k < 2; ++k) { iso[k].set (1, 300, .707, sr); iso[2 + k].set (2, 300, .707, sr); iso[4 + k].set (1, 3000, .707, sr); iso[6 + k].set (2, 3000, .707, sr); }
    }

    static MasterDesc parse (const juce::var& v, FxHost& fx, std::function<const SampleBuf* (int)> getBuf)
    {
        MasterDesc d;
        auto F = [] (const juce::var& a, int k, float df) { return a.isArray() && k < a.size() ? (float) (double) a[k] : df; };
        for (int k = 0; k < 3; ++k) d.eq[k] = F (v["eq"], k, 0);
        if (v["peq"].isObject())
        {
            if (auto* b = v["peq"]["b"].getArray())
                for (auto& x : *b) { if (d.nPeq >= MasterDesc::maxPeq) break; d.pt[d.nPeq] = (int) F (x, 0, 6); d.pf[d.nPeq] = F (x, 1, 1000); d.pq[d.nPeq] = F (x, 2, 1); d.pg[d.nPeq] = F (x, 3, 0); ++d.nPeq; }
            d.peqOut = (float) (double) v["peq"]["out"];
        }
        if (auto* fl = v["flt"].getArray())
            for (int k = 0; k < juce::jmin (3, fl->size()); ++k) { d.ft[k] = (int) F ((*fl)[k], 0, 7); d.ff[k] = F ((*fl)[k], 1, 20000); d.fq[k] = F ((*fl)[k], 2, .0001f); }
        const auto& b = v["bc"];
        d.bcOn = F (b, 0, 0) != 0; d.bcMix = F (b, 1, 0); d.bcTh = F (b, 2, -24); d.bcRa = F (b, 3, 4); d.bcAt = F (b, 4, .01f); d.bcRl = F (b, 5, .2f); d.bcKn = F (b, 6, 6); d.bcMk = F (b, 7, 1);
        d.sg = v.hasProperty ("sg") ? (float) (double) v["sg"] : .8f;
        d.glue = F (v["glue"], 0, 1) != 0;
        if (const int id = (int) F (v["glue"], 1, 0); id > 0) d.room = fx.masterRoom (id, getBuf);
        d.chain = F (v["iso"], 0, 0) != 0; for (int k = 0; k < 3; ++k) d.iso[k] = F (v["iso"], k + 1, 1);
        if (auto* sf = v["sf"].getArray()) for (int k = 0; k < juce::jmin (19, sf->size()); ++k) d.sf[k] = (float) (double) (*sf)[k];
        d.mg = v.hasProperty ("mg") ? (float) (double) v["mg"] : 1.f;
        d.soft = v.hasProperty ("soft") ? (bool) v["soft"] : true;
        return d;
    }

    static void gainRamp (float* L, float* R, int n, float& g, float t, float k)
    {
        if (g == t) { if (g != 1.f) { juce::FloatVectorOperations::multiply (L, g, n); juce::FloatVectorOperations::multiply (R, g, n); } return; }
        for (int i = 0; i < n; ++i) { g += (t - g) * k; L[i] *= g; R[i] *= g; }
        if (std::abs (g - t) < 1.0e-6f) g = t;
    }
    float kf (double tau) const { return (float) (1.0 - std::exp (-1.0 / (juce::jmax (1.0e-4, tau) * rate))); }

    void process (float* L, float* R, int n, FxHost& fx, juce::int64 now, XyBus* xyM = nullptr, DeckBox* decks = nullptr, ShotBox* shots = nullptr, PlateBox* plate = nullptr, float* cL = nullptr, float* cR = nullptr)
    {
        if ((int) b0.size() < n) return;
        const double sr = rate;
        auto& D = T;
        // nothing coming in and nothing left ringing for 2 s: the master sleeps (silence out) until sound comes again
        {
            float inPk = 0;
            for (int i = 0; i < n; ++i) inPk = juce::jmax (inPk, std::abs (L[i]), std::abs (R[i]));
            if (inPk < 1.0e-7f && quietOut > (juce::int64) (2 * sr) && ! first && ! (decks != nullptr && decks->live()) && ! (shots != nullptr && shots->live()) && ! (plate != nullptr && plate->live())) { std::fill_n (L, n, 0.f); std::fill_n (R, n, 0.f); quietOut += n; return; }
        }
        if (first) { peqOut = D.peqOut; bcD = D.bcOn ? 1 - D.bcMix : 1; bcW = D.bcOn ? D.bcMix : 0; sg = D.sg; isoIn = D.chain ? 1.f : 0.f; byp = 1 - isoIn; for (int k = 0; k < 3; ++k) isoG[k] = D.iso[k]; mg = D.mg; sfG = D.sf[18]; first = false; }
        // SMP EQ
        if (D.eq[0] != 0 || D.eq[1] != 0 || D.eq[2] != 0 || eqB[0].g != 0 || eqB[1].g != 0 || eqB[2].g != 0)
        {
            eqB[0].run (L, R, n, 5, 150, .707f, D.eq[0], sr, .012f);
            eqB[1].run (L, R, n, 6, 1200, .7f, D.eq[1], sr, .012f);
            eqB[2].run (L, R, n, 4, 5000, .707f, D.eq[2], sr, .012f);
        }
        tapPre.write (L, R, n, now);
        // master EQ
        {
            int sig = D.nPeq; for (int k = 0; k < D.nPeq; ++k) sig = sig * 7 + D.pt[k];
            if (sig != peqSig) { peqSig = sig; for (auto& b : peqB) b = GlideBq(); }
            for (int k = 0; k < D.nPeq; ++k) peqB[k].run (L, R, n, D.pt[k], D.pf[k], D.pq[k], D.pg[k], sr, .02f);
            gainRamp (L, R, n, peqOut, D.nPeq > 0 ? D.peqOut : 1.f, kf (.02));
        }
        if (shots != nullptr) shots->add (L, R, n, now);   // v0.30.0
        if (plate != nullptr) plate->add (L, R, n, now);   // v0.31.0 the SCRATCH window
        tapPost.write (L, R, n, now);
        // v0.29.0 XY FX on the FORGE bus: dry → the filters; the effects join after them (the screen's busSMP.post = MASTER FX in)
        float* xwL = xw[0].data(); float* xwR = xw[1].data();
        const bool xyOn = xyM != nullptr && (int) xw[0].size() >= n && xyM->process (L, R, xwL, xwR, n, now);
        // master filter + the two extra filters (allpass at rest)
        for (int k = 0; k < 3; ++k) flt[k].run (L, R, n, D.ft[k], D.ff[k], D.fq[k], 0, sr, .02f);
        if (xyOn) { juce::FloatVectorOperations::add (L, xwL, n); juce::FloatVectorOperations::add (R, xwR, n); }
        // MASTER FX
        fx.renderMaster (L, R, n, now);
        if (shots != nullptr) shots->feed (L, R, n);
        // bus comp: dry ×(1−MIX) + compressor × make-up × MIX
        {
            const float dT = D.bcOn ? 1 - D.bcMix : 1.f, wT = D.bcOn ? D.bcMix : 0.f, k = kf (.03);
            if (wT > 0 || bcW > 1.0e-6f)
            {
                float* wl = b0.data(); float* wr = b1.data();
                std::copy_n (L, n, wl); std::copy_n (R, n, wr);
                bc.process (wl, wr, n, sr, D.bcTh, D.bcRa, D.bcAt, D.bcRl, D.bcMk, D.bcKn);
                for (int i = 0; i < n; ++i) { bcD += (dT - bcD) * k; bcW += (wT - bcW) * k; L[i] = L[i] * bcD + wl[i] * bcW; R[i] = R[i] * bcD + wr[i] * bcW; }
                gr.store (juce::jmax (0.f, -20.f * std::log10 (juce::jmax (1.0e-6f, std::sin (juce::MathConstants<float>::halfPi * bc.compressorGain)))));
            }
            else { gainRamp (L, R, n, bcD, dT, k); bcW = 0; gr.store (0); }
        }
        // SMP level
        gainRamp (L, R, n, sg, D.sg, kf (.012));
        // GLUE
        {
            float* lL = b0.data(); float* lR = b1.data(); float* hL = b2.data(); float* hR = b3.data();
            for (int i = 0; i < n; ++i)
            {
                lL[i] = gLo[1].run (0, gLo[0].run (0, L[i])); lR[i] = gLo[1].run (1, gLo[0].run (1, R[i]));
                hL[i] = gHi[1].run (0, gHi[0].run (0, L[i])); hR[i] = gHi[1].run (1, gHi[0].run (1, R[i]));
            }
            glueK.process (hL, hR, n, sr, D.glue ? -20.f : 0.f, D.glue ? 2.2f : 1.f, .012f, .16f, 1.f, 10.f);
            // room: from the glue's input
            float* oL = b4.data(); float* oR = b5.data();
            std::fill_n (oL, n, 0.f); std::fill_n (oR, n, 0.f);
            if (D.glue && D.room != nullptr)
            {
                std::fill_n (rgBuf.data(), n, .07f);
                D.room->process (L, R, oL, oR, n, rgBuf.data());
            }
            const float* cu = glueCurve();
            for (int i = 0; i < n; ++i)
            {
                float a = (lL[i] + hL[i]) * (1.f / 3), b = (lR[i] + hR[i]) * (1.f / 3);
                if (D.glue) { a = gOs[0].run (a, [cu] (float v) { return curveAt (cu, 2048, v); }); b = gOs[1].run (b, [cu] (float v) { return curveAt (cu, 2048, v); }); }
                L[i] = gHp.run (0, a * 3) + oL[i]; R[i] = gHp.run (1, b * 3) + oR[i];
            }
        }
        if (decks != nullptr) decks->render (L, R, n, now, cL, cR);   // v0.30.0 the DJ decks join here
        // DJ isolator + touch filters (while the mixer shows) · bypass
        {
            const float tIn = D.chain ? 1.f : 0.f, k8 = kf (.008), kI = kf (.012);
            if (tIn > 0 || isoIn > 1.0e-5f)
            {
                float* xL = b0.data(); float* xR = b1.data();   // the chain's input × isoG
                float* sL = b2.data(); float* sR = b3.data();
                for (int i = 0; i < n; ++i)
                {
                    isoIn += (tIn - isoIn) * k8; byp += ((1 - tIn) - byp) * k8;
                    for (int k = 0; k < 3; ++k) isoG[k] += (D.iso[k] - isoG[k]) * kI;
                    for (int c = 0; c < 2; ++c)
                    {
                        const float x = (c ? R : L)[i] * isoIn;
                        const float lo = iso[1].run (c, iso[0].run (c, x));
                        const float mi = iso[5].run (c, iso[4].run (c, iso[3].run (c, iso[2].run (c, x))));
                        const float hi = iso[7].run (c, iso[6].run (c, x));
                        (c ? sR : sL)[i] = lo * isoG[0] + mi * isoG[1] + hi * isoG[2];
                        (c ? xR : xL)[i] = (c ? R : L)[i] * byp;
                    }
                }
                // the touch filters (the hidden glass): LP, HP, WAH peak, 2 notches, 2 vowel peaks, 2 shelves, level
                const float* F = D.sf;
                sf[0].run (sL, sR, n, 1, F[0], F[1], 0, sr, .03f);
                sf[1].run (sL, sR, n, 2, F[2], F[3], 0, sr, .03f);
                sf[2].run (sL, sR, n, 6, F[4], F[5], F[6], sr, .03f);
                sf[3].run (sL, sR, n, 6, F[7], 8, F[8], sr, .03f);
                sf[4].run (sL, sR, n, 6, F[9], 8, F[10], sr, .03f);
                sf[5].run (sL, sR, n, 6, F[11], 6, F[12], sr, .03f);
                sf[6].run (sL, sR, n, 6, F[13], 6, F[14], sr, .03f);
                sf[7].run (sL, sR, n, 5, 320, .7f, F[15], sr, .03f);
                sf[8].run (sL, sR, n, 4, F[16], .7f, F[17], sr, .03f);
                gainRamp (sL, sR, n, sfG, F[18], kf (.03));
                for (int i = 0; i < n; ++i) { L[i] = sL[i] + xL[i]; R[i] = sR[i] + xR[i]; }
                if (tIn == 0 && isoIn < 1.0e-5f) { isoIn = 0; byp = 1; }
            }
        }
        // MASTER level → 120 Hz split: highs through the master compressor → clipper
        gainRamp (L, R, n, mg, D.mg, kf (.012));
        {
            float* lL = b0.data(); float* lR = b1.data(); float* hL = b2.data(); float* hR = b3.data();
            for (int i = 0; i < n; ++i)
            {
                lL[i] = mLo[1].run (0, mLo[0].run (0, L[i])); lR[i] = mLo[1].run (1, mLo[0].run (1, R[i]));
                hL[i] = mHi[1].run (0, mHi[0].run (0, L[i])); hR[i] = mHi[1].run (1, mHi[0].run (1, R[i]));
            }
            if (D.soft) mK.process (hL, hR, n, sr, -6.f, 2.5f, .01f, .15f, 1.f, 8.f);
            else        mK.process (hL, hR, n, sr, -4.f, 12.f, .002f, .12f, 1.f, 3.f);
            const float* cc = clipCurve(); float pk = 0;
            for (int i = 0; i < n; ++i)
            {
                float a = lL[i] + hL[i], b = lR[i] + hR[i];
                if (D.soft) { a = cOs[0].run (a * .5f, [cc] (float v) { return curveAt (cc, 4096, v); }); b = cOs[1].run (b * .5f, [cc] (float v) { return curveAt (cc, 4096, v); }); }
                L[i] = a; R[i] = b; pk = juce::jmax (pk, std::abs (a), std::abs (b));
            }
            if (pk > peak.load (std::memory_order_relaxed)) peak.store (pk, std::memory_order_relaxed);
            if (pk < 1.0e-6f) quietOut += n; else quietOut = 0;
        }
    }
};



//==============================================================================
// LIVE REC (app 0.20.0, engine 17): the app records its own master output while the screen's ● REC runs, from the very sample the
// screen's recorder started on (the screen tells its start time; the last 1.3 s of output are kept so a late message still lines up).
// Blocks of one second are made on the message thread ahead of the audio thread; the take goes back to the screen when REC stops.
struct RecTake
{
    static constexpr int blockFrames = 48000, maxBlocks = 3600, histN = 65536;   // up to an hour
    std::vector<std::unique_ptr<int16_t[]>> blocks = std::vector<std::unique_ptr<int16_t[]>> ((size_t) maxBlocks);
    std::atomic<int> nAlloc { 0 }, dropped { 0 };
    std::atomic<double> wantMs { -1 };
    std::atomic<bool> wantStop { false }, active { false }, done { false };
    std::atomic<juce::int64> frames { 0 };
    juce::int64 startAt = -1; bool backfill = false;
    std::vector<float> hist[2] = { std::vector<float> ((size_t) histN), std::vector<float> ((size_t) histN) };
    static inline int16_t q (float x) { return (int16_t) (juce::jlimit (-1.f, 1.f, x) * 32767.f); }
    // audio thread
    inline void put (float l, float r)
    {
        const juce::int64 f = frames.load (std::memory_order_relaxed);
        const int b = (int) (f / blockFrames);
        if (b >= nAlloc.load (std::memory_order_acquire)) { dropped.fetch_add (1); return; }
        int16_t* d = blocks[(size_t) b].get() + 2 * (f % blockFrames);
        d[0] = q (l); d[1] = q (r);
        frames.store (f + 1, std::memory_order_release);
    }
    void write (const float* L, const float* R, int n, juce::int64 now)
    {
        if (active.load())
        {
            if (backfill)
            {
                backfill = false;
                for (juce::int64 a = startAt; a < now; ++a)
                {
                    if (a < now - histN) { put (0, 0); continue; }
                    const int k = (int) (a & (histN - 1)); put (hist[0][(size_t) k], hist[1][(size_t) k]);
                }
            }
            for (int i = 0; i < n; ++i) if (now + i >= startAt) put (L[i], R != nullptr ? R[i] : L[i]);
            if (wantStop.exchange (false)) { active.store (false); done.store (true); }
        }
        else if (wantStop.exchange (false)) done.store (true);
        for (int i = 0; i < n; ++i) { const int k = (int) ((now + i) & (histN - 1)); hist[0][(size_t) k] = L[i]; hist[1][(size_t) k] = R != nullptr ? R[i] : L[i]; }
    }
    // message thread
    void ensure (int spare)
    {
        const int used = (int) (frames.load() / blockFrames) + 1;
        while (nAlloc.load() < juce::jmin (maxBlocks, used + spare))
        {
            const int k = nAlloc.load();
            if (blocks[(size_t) k] == nullptr) blocks[(size_t) k].reset (new int16_t[(size_t) (2 * blockFrames)]);
            nAlloc.store (k + 1, std::memory_order_release);
        }
    }
};

class NativeEngine final : public juce::AudioIODeviceCallback
{
public:
    // 0.28.0 64: track i + 32 is track i's FX-lock lane (notes that go 100 % into the SEND board, through their own insert and strip,
    // like the screen's second path padVF). A lane and its track choke, release and take the XY pad together.
    // 0.31.0 128: + 64 is its SWAP lane (a swapped sound, a step's own synth or JAM with LOW / HIGH, RING or CHAOS of its own: the lane has
    // that note's strip), + 96 the same for an FX-lock note. The four of a track choke, release and take the XY pad together.
    static constexpr int numTracks = 128, numLanes = 4;
    static int fam (int t, int k) { return (t & 31) + 32 * k; }

    NativeEngine()
    {
        const int hw = (int) std::thread::hardware_concurrency();
        nWorkers = juce::jlimit (0, 3, hw - 1);
        ShapeTab::get(); LfoTables::get();   // the LFO tables are built here, not on the audio thread
        for (int w = 0; w < nWorkers; ++w)
            workers.push_back (std::make_unique<Worker> (*this, w));
    }

    ~NativeEngine() override
    {
        stop();
        for (auto& w : workers) w->quit();
        workers.clear();
    }

    // wantBuffer: the screen's "audio stability" — 512 samples for "safe", 256 otherwise (never smaller than the device's own)
    bool start (juce::String& err, int wantBuffer = 256)
    {
        if (running) return true;
        err = device.initialiseWithDefaultDevices (0, 2);
        if (err.isNotEmpty()) return false;
        if (auto* d = device.getCurrentAudioDevice())
        {
            auto setup = device.getAudioDeviceSetup();
            int best = setup.bufferSize;
            for (int b : d->getAvailableBufferSizes()) if (b >= wantBuffer) { best = juce::jmax (setup.bufferSize, b); break; }
            if (best != setup.bufferSize) { setup.bufferSize = best; device.setAudioDeviceSetup (setup, true); }
        }
        device.addAudioCallback (this);
        running = true;
        return true;
    }

    void stop()
    {
        if (! running) return;
        cue.close();
        device.removeAudioCallback (this);
        device.closeAudioDevice();
        running = false;
    }

    // 0.27.0 the output: a device name, or "" = whatever the Mac's sound output is set to (followed when it changes,
    // e.g. Bluetooth headphones connecting). Returns true when the device changed.
    bool applyOutput (const juce::String& want)
    {
        if (! running) return false;
        auto* t = device.getCurrentDeviceTypeObject(); if (t == nullptr) return false;
        t->scanForDevices();
        const auto names = t->getDeviceNames (false);
        juce::String target = want;
        if (target.isEmpty() || ! names.contains (target)) { const int di = t->getDefaultDeviceIndex (false); if (di >= 0 && di < names.size()) target = names[di]; }
        auto setup = device.getAudioDeviceSetup();
        if (target.isEmpty() || setup.outputDeviceName == target) return false;
        setup.outputDeviceName = target; setup.inputDeviceName = {}; setup.useDefaultOutputChannels = true; setup.useDefaultInputChannels = true;
        return device.setAudioDeviceSetup (setup, true).isEmpty();
    }
    juce::String outputName() { if (auto* d = device.getCurrentAudioDevice()) return d->getName(); return {}; }

    bool isRunning() const { return running; }
    double getSampleRate() const { return sr.load(); }
    double latencyMs() const { return latMs.load(); }
    int bufferSize() { if (auto* d = device.getCurrentAudioDevice()) return d->getCurrentBufferSizeSamples(); return 0; }
    float cpu() { return (float) device.getCpuUsage(); }
    int voicesPlaying() const { return nVoices.load(); }
    int lateNotes() const { return late.load(); }

    // ---- clock: offset = browser ms − app ms
    void setClockOffset (double off) { clockOff.store (off); haveClock.store (true); }

    // ---- message thread → audio thread
    bool push (const Recipe& r)
    {
        int s1, n1, s2, n2;
        fifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return false;
        ring[(size_t) (n1 > 0 ? s1 : s2)] = r;
        fifo.finishedWrite (1);
        return true;
    }

    void pushPm (const PmEv& e)
    {
        int s1, n1, s2, n2;
        pmFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        pmRing[(size_t) (n1 > 0 ? s1 : s2)] = e;
        pmFifo.finishedWrite (1);
    }

    void pushRelease (const RelEv& e)
    {
        int s1, n1, s2, n2;
        relFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        relRing[(size_t) (n1 > 0 ? s1 : s2)] = e;
        relFifo.finishedWrite (1);
    }

    void pushDuck (const Duck& d)
    {
        int s1, n1, s2, n2;
        duckFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        duckRing[(size_t) (n1 > 0 ? s1 : s2)] = d;
        duckFifo.finishedWrite (1);
    }

    void setMaster (float g) { mGain.store (g); }

    // facetNatMaster {eq:[lo, mid, hi dB], peq:{b:[[type, f, q, gainDb]…], out} | null, flt:[[type, f, q]×3], bc:[on, mix, th, ratio, attack s,
    //   release s, knee, make-up], sg, glue:[on, room id], iso:[chain, lo, mid, hi], sf:[19 touch-filter values], mg, soft}
    //   filter types: 1 LP (Q dB), 2 HP (Q dB), 3 BP, 4 high shelf, 5 low shelf, 6 peaking, 7 allpass
    void setMasterDesc (const juce::var& v, std::function<const SampleBuf* (int)> getBuf)
    {
        const MasterDesc d = MasterBus::parse (v, fx, getBuf);
        mVar = v; mBuf = getBuf;
        { const juce::SpinLock::ScopedLockType sl (mLock); mNext = d; mDirty.store (true); }
        mHave.store (true);
    }
    // v0.29.0 facetNatXy {b: 0 SEND return | 1 FORGE bus, w: whenMs, dry:[v, tau], u:[[key, type, inV, inTau, outV, outTau, p0, tau0 … p3, tau3, crushA, roomId]…]}
    //   type 0 ECHO · 1 REVERB · 2 LPF · 3 HPF · 4 FLANGER · 5 CRUSH · 6 GATE (see XyBus)
    void setXy (const juce::var& v, std::function<const SampleBuf* (int)> getBuf)
    {
        const int b = (int) v["b"]; if (b < 0 || b > 5) return;   // 2–5: the DJ decks A–D (0.30.0)
        xyVar[b] = v; xyBuf = getBuf;
        (b < 2 ? xy[b] : decks.d[b - 2].xy).setNext (parseXy (v, fx, getBuf));
    }
    // v0.30.0 facetNatDeck {d: 0–3, c:[[t, whenMs, a, b, on, brake, bufId]…], p:[eq lo, mid, hi dB, lp Hz, lp Q, hp Hz, hp Q, fader, crossfader]} (see DeckBox)
    void deckVar (const juce::var& v, std::function<const SampleBuf* (int)> getBuf) { deckMsg (decks, v, getBuf); }
    static void deckMsg (DeckBox& decks, const juce::var& v, std::function<const SampleBuf* (int)> getBuf)
    {
        const int d = (int) v["d"]; if (d < 0 || d > 3) return;
        if (auto* p = v["p"].getArray(); p != nullptr && p->size() >= 9)
        {
            auto F = [&] (int k) { return (float) (double) (*p)[k]; };
            DeckParams q; for (int k = 0; k < 3; ++k) q.eq[k] = F (k); q.lpF = F (3); q.lpQ = F (4); q.hpF = F (5); q.hpQ = F (6); q.fader = F (7); q.xf = F (8); q.cue = p->size() > 9 ? F (9) : 0.f;
            decks.setParams (d, q);
        }
        if (auto* cs = v["c"].getArray())
            for (auto& e : *cs)
            {
                auto* a = e.getArray(); if (a == nullptr || a->size() < 7) continue;
                DeckCmd c; c.d = d; c.t = (int) (*a)[0]; c.whenMs = (double) (*a)[1]; c.a = (double) (*a)[2]; c.b = (double) (*a)[3]; c.on = (int) (*a)[4] != 0; c.brake = (int) (*a)[5] != 0;
                if (c.t == 0) c.buf = getBuf ((int) (*a)[6]);
                decks.push (c);
            }
    }
    // v0.30.0 facetNatShot {k: 0 sample | 1 tape stop | 2 backspin, w, id, g, dur} (see ShotBox)
    void shotVar (const juce::var& v, std::function<const SampleBuf* (int)> getBuf)
    {
        ShotEv e; e.kind = juce::jlimit (0, 2, (int) v["k"]); e.whenMs = (double) v["w"]; e.g = (float) (double) v["g"]; e.dur = juce::jmax (.15f, (float) (double) v["dur"]);
        if (e.kind == 0) { e.buf = getBuf ((int) v["id"]); if (e.buf == nullptr) return; }
        shots.push (e);
    }
    // v0.31.0 facetNatPlate {c:[[t, whenMs, a, b, on, brake, bufId]…]} the SCRATCH window (t as a deck's, 7: the CUT gate = a)
    void plateVar (const juce::var& v, std::function<const SampleBuf* (int)> getBuf)
    {
        if (auto* cs = v["c"].getArray())
            for (auto& e : *cs)
            {
                auto* a = e.getArray(); if (a == nullptr || a->size() < 7) continue;
                DeckCmd c; c.t = (int) (*a)[0]; c.whenMs = (double) (*a)[1]; c.a = (double) (*a)[2]; c.b = (double) (*a)[3]; c.on = (int) (*a)[4] != 0; c.brake = (int) (*a)[5] != 0;
                if (c.t == 0) c.buf = getBuf ((int) (*a)[6]);
                plate.push (c);
            }
    }
    // v0.31.0 facetNatClick {c:[[whenMs, accent]…]} the metronome
    void clickVar (const juce::var& v) { if (auto* cs = v["c"].getArray()) for (auto& e : *cs) if (auto* a = e.getArray(); a != nullptr && a->size() >= 2) clicks.push ({ (double) (*a)[0], (int) (*a)[1] != 0 }); }
    // v0.32.0 taps: 0 the output · 1 / 2 before / after the master EQ · 100 + t a track after its insert · 200 + t before it (its lanes together)
    template <typename F> void eachTap (int key, F&& f)
    {
        if (key == 0) f (mbus.tapOut); else if (key == 1) f (mbus.tapPre); else if (key == 2) f (mbus.tapPost);
        else if (key >= 100 && key < 132) for (int k = 0; k < numLanes; ++k) f (tracks[fam (key - 100, k)].tapPost);
        else if (key >= 200 && key < 232) for (int k = 0; k < numLanes; ++k) f (tracks[fam (key - 200, k)].tapPre);
    }
    void setTaps (const std::vector<int>& keys, bool peaks)
    {
        for (auto* t : { &mbus.tapOut, &mbus.tapPre, &mbus.tapPost }) t->on.store (false);
        for (auto& t : tracks) { t.tapPre.on.store (false); t.tapPost.on.store (false); }
        for (int k : keys) eachTap (k, [] (Tap& t) { t.on.store (true); });
        wantPk.store (peaks);
    }
    std::vector<float> readTap (int key) { std::vector<float> o ((size_t) (key < 100 ? 4096 : 2048), 0.f); const auto e = tapNow.load (std::memory_order_acquire); eachTap (key, [&] (Tap& t) { t.read (o.data(), (int) o.size(), e); }); return o; }
    float takeTrackPeak (int t) { float p = 0; for (int k = 0; k < numLanes; ++k) p = juce::jmax (p, tracks[fam (t, k)].pk.exchange (0.f)); return p; }
    std::vector<int16_t> lastOutput() const { return back.last (sr.load()); }
    // v0.31.0 the headphone cue's mix: decks, master, level
    void setCueMix (float c, float m, float v) { cueT[0].store (c); cueT[1].store (m); cueT[2].store (v); }
    juce::StringArray outputNames() { if (auto* t = device.getCurrentDeviceTypeObject()) { t->scanForDevices(); return t->getDeviceNames (false); } return {}; }
    static XyBusDesc parseXy (const juce::var& v, FxHost& fx, std::function<const SampleBuf* (int)> getBuf)
    {
        XyBusDesc d; d.whenMs = (double) v["w"];
        if (auto* dr = v["dry"].getArray(); dr != nullptr && dr->size() >= 2) { d.dryT = (float) (double) (*dr)[0]; d.dryTau = (float) (double) (*dr)[1]; }
        if (auto* U = v["u"].getArray())
            for (auto& x : *U)
            {
                auto* a = x.getArray(); if (a == nullptr || a->size() < 16 || d.nU >= XyBusDesc::maxU) continue;
                auto F = [&] (int k) { return (float) (double) (*a)[k]; };
                auto& o = d.u[d.nU];
                o.key = (int) (*a)[0]; o.type = juce::jlimit (0, 6, (int) (*a)[1]);
                o.inT = F (2); o.inTau = F (3); o.outT = F (4); o.outTau = F (5);
                for (int j = 0; j < 4; ++j) { o.pT[j] = F (6 + 2 * j); o.pTau[j] = F (7 + 2 * j); }
                o.crushA = F (14);
                const int rid = (int) (*a)[15];
                if (o.type == 1) { o.room = rid > 0 ? fx.xyRoom (o.key, rid, getBuf) : nullptr; if (o.room == nullptr) continue; }
                ++d.nU;
            }
        return d;
    }

    // the master meter (peak since the last call, linear) and the bus comp's gain reduction (dB)
    float takeMasterPeak() { return mbus.peak.exchange (0.f); }
    float masterGr() const { return mbus.gr.load(); }

    // LIVE REC: start at the screen recorder's first sample (browser ms), stop, and read the take back
    void recStart (double whenMs) { if (rec.active.load()) return; rec.done.store (false); rec.frames.store (0); rec.dropped.store (0); rec.ensure (8); rec.wantMs.store (whenMs); }
    void recStop() { rec.wantStop.store (true); }
    void recTopUp() { if (rec.active.load()) rec.ensure (6); }
    bool recDone() const { return rec.done.load(); }
    juce::int64 recFrames() const { return rec.frames.load(); }
    int recDropped() const { return rec.dropped.load(); }
    const int16_t* recBlock (int k) const { return rec.blocks[(size_t) k].get(); }
    void recClear() { rec.done.store (false); rec.frames.store (0); }

    void setEq (int t, const InsertEq& e)
    {
        if (t < 0 || t >= numTracks) return;
        const juce::SpinLock::ScopedLockType sl (tracks[t].eqLock);
        tracks[t].eqNext = e; tracks[t].eqDirty.store (true);
    }

    void pushDk (const DkHit& d)
    {
        int s1, n1, s2, n2;
        dkFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        dkRing[(size_t) (n1 > 0 ? s1 : s2)] = d;
        dkFifo.finishedWrite (1);
    }

    // the track strip: LOW / HIGH shelves (dB), RING amount and Hz; `on` = the strip is in use at all
    void setStrip (int t, const StripSet& v, bool on)
    {
        if (t < 0 || t >= numTracks) return;
        { const juce::SpinLock::ScopedLockType sl (tracks[t].stripLock); tracks[t].stripNext = v; }
        tracks[t].stripWant.store (on); tracks[t].stripDirty.store (true);
    }

    // a CHAOS stage (re)build for a track at `whenMs` (an empty stage list = CHAOS off from then). quick: a knob moved
    // (the old stage leaves in 0.12 s); otherwise a WILD re-roll on a hit (the old one rings out up to 1.2 s / its tail).
    void pushCx (int t, double whenMs, const juce::var& v)
    {
        if (t < 0 || t >= numTracks) return;
        reapCx();
        auto c = CxChain::fromVar (v, sr.load());
        CxChain* raw = c->st.empty() ? nullptr : c.get();
        if (raw != nullptr) { const std::lock_guard<std::mutex> l (cxMx); cxOwned.push_back (std::move (c)); }
        int s1, n1, s2, n2;
        cxFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        cxRing[(size_t) (n1 > 0 ? s1 : s2)] = { t, whenMs, raw, (bool) v["q"], (float) (double) v["tail"] };
        cxFifo.finishedWrite (1);
    }

    // the screen's S&H steps (its random buffer: one value per `st` samples of an n-sample, 1-second buffer)
    static void setSh (int n, int st, const std::vector<float>& vals)
    {
        auto& T = LfoTables::get();
        T.shCount.store (0, std::memory_order_release);
        const int c = juce::jmin (64, (int) vals.size());
        for (int k = 0; k < c; ++k) T.sh[k] = vals[(size_t) k];
        T.shN = juce::jmax (1, n); T.shSt = juce::jmax (1, st);
        T.shCount.store (c, std::memory_order_release);
    }

    // the screen saw this track left alone: record two takes of its loop (loopSec) from the loop that starts at whenMs, then play them.
    // on = false: back to live at once (the takes fade out in ~12 ms, like the screen's auto-freeze).
    void setBake (int t, bool on, double whenMs, double loopSec)
    {
        if (t < 0 || t >= numTracks) return;
        reapCx();
        BakeData* raw = nullptr;
        if (on)
        {
            const int L = (int) std::lround (loopSec * sr.load());
            if (L < 64 || L > (int) (20.0 * sr.load())) return;
            auto b = std::make_unique<BakeData>(); b->L = L;
            for (auto& tk : b->buf) for (auto& c : tk) c.assign ((size_t) L, 0.f);
            raw = b.get();
            const std::lock_guard<std::mutex> l (cxMx); bakeOwned.push_back (std::move (b));
        }
        int s1, n1, s2, n2;
        bakeFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        bakeRing[(size_t) (n1 > 0 ? s1 : s2)] = { t, whenMs, raw };
        bakeFifo.finishedWrite (1);
    }

    // message thread: free the stages the audio thread has finished with
    void reapCx()
    {
        const std::lock_guard<std::mutex> l (cxMx);
        cxOwned.erase (std::remove_if (cxOwned.begin(), cxOwned.end(), [] (const std::unique_ptr<CxChain>& c) { return c->done.load(); }), cxOwned.end());
        bakeOwned.erase (std::remove_if (bakeOwned.begin(), bakeOwned.end(), [] (const std::unique_ptr<BakeData>& b) { return b->done.load(); }), bakeOwned.end());
    }

    // wet: the track's FX SEND (0…1), board: which SEND board it feeds (−1: none in the app)
    void setTrack (int t, float vol, float hz, float wet = 0, int board = -1)
    {
        if (t < 0 || t >= numTracks) return;
        tracks[t].vol.store (vol);
        tracks[t].hz.store (hz);
        tracks[t].wet.store (wet);
        fx.setTrackBoard (t, board);
    }

    // the SEND board plan (the SEND FX board above); getBuf finds the samples the screen sent (the REVERB rooms)
    void setFx (const juce::var& v, std::function<const SampleBuf* (int)> getBuf) { fx.setPlan (v, std::move (getBuf)); }
    void setCurve (const juce::String& k, std::vector<float> d) { fx.setCurve (k, std::move (d)); }

    // Offline rendering for tests: pretend a device at `rate` and render `n` samples into `out` (stereo).
    void renderOffline (double rate, int blockSize, int total, juce::AudioBuffer<float>& out, std::function<void (int)> eachBlock = {})
    {
        prepare (rate, blockSize, 0);
        out.setSize (2, total);
        out.clear();
        juce::AudioBuffer<float> blk (2, blockSize);
        for (int pos = 0; pos < total; pos += blockSize)
        {
            const int n = juce::jmin (blockSize, total - pos);
            blk.clear();
            float* chans[2] = { blk.getWritePointer (0), blk.getWritePointer (1) };
            if (eachBlock) eachBlock (pos);
            // offline: the "browser clock" is the sample clock itself (ms)
            renderBlock (chans, 2, n, (double) pos * 1000.0 / rate);
            for (int c = 0; c < 2; ++c) out.copyFrom (c, pos, blk, c, 0, n);
        }
    }

    //==========================================================================
    void audioDeviceAboutToStart (juce::AudioIODevice* d) override
    {
        prepare (d->getCurrentSampleRate(), d->getCurrentBufferSizeSamples(),
                 d->getOutputLatencyInSamples() + d->getCurrentBufferSizeSamples());
    }

    void audioDeviceStopped() override {}

    void audioDeviceIOCallbackWithContext (const float* const*, int, float* const* outs, int numOut, int n,
                                           const juce::AudioIODeviceCallbackContext&) override
    {
        const juce::ScopedNoDenormals noDenormals;
        for (int c = 0; c < numOut; ++c) if (outs[c]) juce::FloatVectorOperations::clear (outs[c], n);
        const double nowMs = juce::Time::getMillisecondCounterHiRes(), rate = sr.load();
        const double pred = clkBase + (double) sampleNow * 1000.0 / rate;
        if (clkBase < 0 || std::abs (nowMs - pred) > 15.0) clkBase = nowMs - (double) sampleNow * 1000.0 / rate;   // start / dropout: jump
        else clkBase += (nowMs - pred) * .01;                                                                       // else follow slowly
        prof.gap (juce::Time::getHighResolutionTicks(), n / rate);
        renderBlock (outs, numOut, n, clkBase + (double) sampleNow * 1000.0 / rate + latMs.load());
    }

private:
    //==========================================================================
    void prepare (double rate, int blockSize, int latencySamples)
    {
        sr.store (rate);
        latMs.store (latencySamples * 1000.0 / rate);
        maxBlock = juce::jmax (blockSize, 64);
        for (auto& t : tracks) { t.out.setSize (2, maxBlock * 2); t.snd.setSize (2, maxBlock * 2); t.hzNow = -1; }
        for (auto& t : tracks) { if (t.bake) t.bake->done.store (true); if (t.bakeOut) t.bakeOut->done.store (true); t.bake = t.bakeOut = nullptr; }
        for (auto& t : tracks) { if (t.cx) t.cx->done.store (true); for (int k = 0; k < t.nFading; ++k) t.fading[k]->done.store (true); t.cx = nullptr; t.nFading = 0; t.nPend = 0; t.stripInit = false; t.dryNow = 1; }
        fx.prepare (rate, maxBlock * 2);
        mbus.prepare (rate, maxBlock * 2); mbus.first = true; mbus.T.room = nullptr;
        for (auto& x : xy) x.prepare (rate, maxBlock * 2);
        decks.prepare (rate, maxBlock * 2); shots.prepare (rate); plate.prepare (rate); clicks.prepare (rate); back.prepare (rate); for (auto& c : cueB) c.assign ((size_t) maxBlock * 2, 0.f);
        if (mVar.isObject() && mBuf) { const juce::var v = mVar; const auto b = mBuf; setMasterDesc (v, b); }   // the glue room again at this rate
        if (xyBuf) for (int k = 0; k < 6; ++k) if (xyVar[k].isObject()) { const juce::var v = xyVar[k]; const auto b = xyBuf; setXy (v, b); }
        sampleNow = 0; clkBase = -1;
    }

public:
    // 0.33.0 the cost of the parts of a block, as a share of the block's own time: notes + events / tracks / SEND / master / all.
    // Average and worst since the last look, plus how often a block took too long (> 100 %) or the system came late for the next one.
    struct Prof
    {
        static constexpr int nP = 5;
        std::atomic<float> avg[nP] {}, top[nP] {}; std::atomic<int> over { 0 }, near { 0 }, gaps { 0 };
        juce::int64 t0 = 0, tm = 0, lastCb = 0; double inv = 0; float part[nP] {};
        void begin (int n, double rate) { t0 = tm = juce::Time::getHighResolutionTicks(); inv = rate / juce::jmax (1, n); for (auto& p : part) p = 0; }
        void mark (int k) { const auto t = juce::Time::getHighResolutionTicks(); part[k] += (float) (juce::Time::highResolutionTicksToSeconds (t - tm) * inv); tm = t; }
        void end()
        {
            part[4] = (float) (juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0) * inv);
            for (int k = 0; k < nP; ++k)
            {
                avg[k].store (avg[k].load (std::memory_order_relaxed) * .99f + part[k] * .01f, std::memory_order_relaxed);
                if (part[k] > top[k].load (std::memory_order_relaxed)) top[k].store (part[k], std::memory_order_relaxed);
            }
            if (part[4] > 1.f) over.fetch_add (1, std::memory_order_relaxed); else if (part[4] > .7f) near.fetch_add (1, std::memory_order_relaxed);
        }
        void gap (juce::int64 now, double blockSec)
        {
            if (lastCb != 0) { const double d = juce::Time::highResolutionTicksToSeconds (now - lastCb); if (d > 2.0 * blockSec + .002 && d < 2.0) gaps.fetch_add (1, std::memory_order_relaxed); }
            lastCb = now;
        }
    } prof;
private:
    // `audibleMs`: the app-clock time at which the first sample of this block will be heard
    void renderBlock (float* const* outs, int numOut, int n, double audibleMs)
    {
        prof.begin (n, sr.load());
        renderParts (outs, numOut, n, audibleMs);
        prof.mark (3); prof.end();
    }
    void renderParts (float* const* outs, int numOut, int n, double audibleMs)
    {
        const double rate = sr.load();
        if (n > maxBlock) { for (auto& t : tracks) { t.out.setSize (2, n); t.snd.setSize (2, n); } maxBlock = n; fx.prepare (rate, n); mbus.prepare (rate, n); for (auto& x : xy) x.grow (n); decks.grow (n); }
        const double off = haveClock.load() ? clockOff.load() : 0.0;
        // browser ms → engine sample
        auto toSample = [&] (double whenMs) -> juce::int64
        {
            const double appMs = whenMs - off;
            return sampleNow + (juce::int64) std::llround ((appMs - audibleMs) * rate / 1000.0);
        };
        for (auto& x : xy) x.poll (sampleNow, n, toSample);
        decks.poll (toSample); shots.poll (sampleNow, toSample); plate.poll (toSample); clicks.poll (sampleNow, toSample);
        if (const double w = rec.wantMs.exchange (-1); w >= 0) { rec.startAt = toSample (w); rec.frames.store (0); rec.backfill = rec.startAt < sampleNow; rec.active.store (true); }

        // new notes
        int s1, n1, s2, n2;
        fifo.prepareToRead (fifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& r = ring[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            juce::int64 at = toSample (r.whenMs);
            if (at < sampleNow) { at = sampleNow; late.fetch_add (1); }
            if (nWait < (int) waiting.size()) waiting[(size_t) nWait++] = { at, r };
        }
        fifo.finishedRead (n1 + n2);
        // notes start in the block they belong to (choke and the voice cap then see the same voices the screen saw)
        {
            int keep = 0;
            for (int k = 0; k < nWait; ++k)
            {
                auto& w = waiting[(size_t) k];
                if (w.at < sampleNow + n) startVoice (w.r, w.at, rate);
                else waiting[(size_t) keep++] = w;
            }
            nWait = keep;
        }
        flushChk (n, rate);

        pmFifo.prepareToRead (pmFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = pmRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (e.track < 0 || e.track >= numTracks) continue;
            for (int kk = 0; kk < numLanes; ++kk)
            {
                auto& t = tracks[fam (e.track, kk)];
                t.pmT[0] = e.b; t.pmT[1] = e.vd; t.pmT[2] = e.vhz; t.pmT[3] = e.td; t.pmT[4] = e.cd; t.pmVtau = juce::jmax (.005f, e.vtau); t.pmOn = true;
            }
        }
        pmFifo.finishedRead (n1 + n2);

        relFifo.prepareToRead (relFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = relRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (e.track < 0 || e.track >= numTracks || e.nid == 0 || e.nid < -1) continue;
            auto& t = tracks[e.track]; const juce::int64 at = juce::jmax (sampleNow, toSample (e.whenMs));
            if (e.nid == -1) { if (t.nChk < 8) t.chkAt[t.nChk++] = at; continue; }   // a CHOKE GROUP hit the screen played: the track's last note stops (at its moment)
            bool hit = false;
            for (int kk = 0; kk < numLanes; ++kk) for (auto& v : tracks[fam (e.track, kk)].voices) if (v.active && v.rc.nid == e.nid) { v.relAbs = at; hit = true; }
            if (! hit && t.nRel < 8) { t.relAt[t.nRel] = at; t.relId[t.nRel] = e.nid; ++t.nRel; }
        }
        relFifo.finishedRead (n1 + n2);
        flushChk (n, rate);

        duckFifo.prepareToRead (duckFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& d = duckRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (d.track < 0 || d.track >= numTracks) continue;
            auto& t = tracks[d.track];
            const Track::DuckEv ev { juce::jmax (sampleNow, toSample (d.whenMs)), d.depth };
            if (t.nDucks < 8) t.ducks[t.nDucks++] = ev;
            if (auto& w = tracks[fam (d.track, 2)]; d.track < 32 && w.used && w.nDucks < 8) w.ducks[w.nDucks++] = ev;   // its SWAP lane dips with it
        }
        duckFifo.finishedRead (n1 + n2);

        dkFifo.prepareToRead (dkFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& d = dkRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (d.track < 0 || d.track >= numTracks) continue;
            auto& t = tracks[d.track];
            const Track::DkEv ev { juce::jmax (sampleNow, toSample (d.whenMs)), d.g, d.r };
            if (t.nDks < 8) t.dks[t.nDks++] = ev;
            if (auto& w = tracks[fam (d.track, 2)]; d.track < 32 && w.used && w.nDks < 8) w.dks[w.nDks++] = ev;
        }
        dkFifo.finishedRead (n1 + n2);

        cxFifo.prepareToRead (cxFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = cxRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            auto& t = tracks[e.track];
            if (t.nPend < 8) { t.pend[t.nPend] = e; t.pendAt[t.nPend] = juce::jmax (sampleNow, toSample (e.whenMs)); ++t.nPend; }
            t.stripSleep = false;
        }
        cxFifo.finishedRead (n1 + n2);

        bakeFifo.prepareToRead (bakeFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& e = bakeRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            auto& t = tracks[e.track];
            if (t.bake != nullptr)   // whatever was there leaves: a playing take fades out, an unfinished recording is dropped
            {
                if (t.bake->state == 3) { if (t.bakeOut) t.bakeOut->done.store (true); t.bakeOut = t.bake; t.bakeOut->fading = true; t.bakeOut->gT = 0; }
                else t.bake->done.store (true);
                t.bake = nullptr;
            }
            if (e.data != nullptr)
            {
                juce::int64 b0 = toSample (e.whenMs);
                while (b0 < sampleNow) b0 += e.data->L;
                e.data->b0 = b0; t.bake = e.data;
            }
        }
        bakeFifo.finishedRead (n1 + n2);

        // which tracks have work
        int busyList[numTracks]; int nb = 0;
        int voices = 0;
        for (int i = 0; i < numTracks; ++i)
        {
            auto& t = tracks[i];
            t.wasBusy = t.busy;
            t.busy = false;
            for (auto& v : t.voices) if (v.active) { t.busy = true; ++voices; }
            if (t.busy || (t.bake != nullptr && t.bake->state == 3) || t.bakeOut != nullptr || t.compHold > 0 || t.nPend > 0 || t.nFading > 0 || (t.cx != nullptr && ! t.stripSleep) || t.nDucks > 0 || t.duckBackAt >= 0 || t.duckNow < .999f || t.nDks > 0 || t.dkBackAt >= 0 || std::abs (t.dkGain) > .01f) busyList[nb++] = i;
        }
        nVoices.store (voices);

        // render: spread busy tracks over the workers and this thread
        blockN = n; blockRate = rate;
        prof.mark (0);
        // Other cores help only when one core is really busy (measured), and the audio thread never waits for a helper
        // that has not started: every track is a job anyone can take, the audio thread takes jobs too, and at the end it
        // only waits for the jobs already running on a helper.
        const auto t0 = juce::Time::getHighResolutionTicks();
        if (useHelpers && nb > 1 && nWorkers > 0)
        {
            for (int k = 0; k < nb; ++k) jobList[k] = busyList[k];
            jobsDone.store (0); nextJob.store (((juce::uint64) ++jobStamp << 32) | ((juce::uint64) nb << 16), std::memory_order_release);
            jobGen.fetch_add (1, std::memory_order_release);
            for (int w = 0; w < juce::jmin (nWorkers, nb - 1); ++w) workers[(size_t) w]->wake.signal();
            for (;;)
            {
                const int k = claimJob();
                if (k < 0) break;
                renderTrack (jobList[k]); jobsDone.fetch_add (1, std::memory_order_acq_rel);
            }
            while (jobsDone.load (std::memory_order_acquire) < nb) std::this_thread::yield();
        }
        else
            for (int k = 0; k < nb; ++k) renderTrack (busyList[k]);
        {
            // load of this block on one core (0…1 of the block's time) → decide for the next blocks, with hysteresis
            const double used = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0) * rate / juce::jmax (1, n);
            loadAvg += (used - loadAvg) * .05;
            if (forceHelpers >= 0) useHelpers = forceHelpers > 0;
            else if (! useHelpers && loadAvg > .35) useHelpers = true;
            else if (useHelpers && loadAvg < .12) useHelpers = false;
        }

        prof.mark (1);
        // sum → master
        float* L = numOut > 0 ? outs[0] : nullptr;
        float* R = numOut > 1 ? outs[1] : nullptr;
        if (L == nullptr) { sampleNow += n; return; }
        const float* sL[numTracks]; const float* sR[numTracks]; int sB[numTracks]; int ns = 0;
        for (int k = 0; k < nb; ++k)
        {
            auto& t = tracks[busyList[k]];
            juce::FloatVectorOperations::add (L, t.out.getReadPointer (0), n);
            if (R) juce::FloatVectorOperations::add (R, t.out.getReadPointer (1), n);
            if (t.sending) { sL[ns] = t.snd.getReadPointer (0); sR[ns] = t.snd.getReadPointer (1); sB[ns] = fx.boardOf (busyList[k]); ++ns; }
        }
        // SEND board(s) → return → into the mix before the master (like the browser's fxOut → master)
        {
            float* fr = R != nullptr ? R : scratchR.data();
            if (R == nullptr && (int) scratchR.size() < n) scratchR.resize ((size_t) n);
            fx.render (sL, sR, sB, ns, L, R != nullptr ? R : scratchR.data(), n, sampleNow, &xy[0]);
            (void) fr;
        }
        prof.mark (2);
        if (mHave.load())   // v0.19.0 the screen's whole master path (facetNatMaster)
        {
            if (mDirty.load())
            {
                const juce::SpinLock::ScopedTryLockType sl (mLock);
                if (sl.isLocked()) { mbus.T = mNext; mDirty.store (false); }
            }
            if (R == nullptr && (int) scratchR.size() < n) scratchR.resize ((size_t) n);
            float* RR = R != nullptr ? R : scratchR.data();
            if (R == nullptr) std::copy_n (L, n, RR);
            const bool cu = cue.on.load() && (int) cueB[0].size() >= n;
            if (cu) for (auto& c : cueB) std::fill_n (c.data(), n, 0.f);
            mbus.process (L, RR, n, fx, sampleNow, &xy[1], &decks, &shots, &plate, cu ? cueB[0].data() : nullptr, cu ? cueB[1].data() : nullptr);
            mbus.tapOut.write (L, RR, n, sampleNow); back.write (L, RR, n); tapNow.store (sampleNow + n, std::memory_order_release);
            rec.write (L, R, n, sampleNow);
            if (cu)   // the screen's phCue / phMst / phOut
            {
                const float k = XyBus::kf (.012, rate), a = cueT[0].load(), b = cueT[1].load(), v = cueT[2].load();
                for (int i = 0; i < n; ++i)
                {
                    cueN[0] += (a - cueN[0]) * k; cueN[1] += (b - cueN[1]) * k; cueN[2] += (v - cueN[2]) * k;
                    auto& x = cueB[0][(size_t) i]; auto& y = cueB[1][(size_t) i];
                    x = (x * cueN[0] + L[i] * cueN[1]) * cueN[2]; y = (y * cueN[0] + RR[i] * cueN[1]) * cueN[2];
                }
                cue.ring.inRate.store (rate); cue.ring.write (cueB[0].data(), cueB[1].data(), n);
            }
            clicks.add (L, R, n, sampleNow);
            sampleNow += n;
            return;
        }
        const float mg = mGain.load() / .8f;   // the screen's sample level (0.8 by default) — master() has the 0.8 in it
        for (int i = 0; i < n; ++i)
        {
            L[i] = master (L[i] * mg);
            if (R) R[i] = master (R[i] * mg);
        }
        rec.write (L, R, n, sampleNow);
        clicks.add (L, R, n, sampleNow);
        sampleNow += n;
    }

    // The browser's master path for a clean signal: ×0.8 → glue saturation tanh(0.8x + 0.04x²)/0.8 → soft clipper (linear up
    // to 0.75, then a tanh knee that never passes 0.95). The glue compressor, its 120 Hz split and room, and the master
    // compressor are not in this step (they only act on loud passages).
    static inline float master (float x)
    {
        x *= .8f;
        x = std::tanh (.8f * x + .04f * x * x) / .8f;
        const float a = std::abs (x);
        return std::copysign (a <= .75f ? a : .75f + .2f * std::tanh ((a - .75f) / .2f), x);
    }

    void startVoice (const Recipe& r, juce::int64 at, double rate)
    {
        if (r.track < 0 || r.track >= numTracks || (r.buf == nullptr && r.nOsc <= 0 && r.subG <= 0 && r.nzBuf == nullptr)) return;
        auto& t = tracks[r.track];
        if (t.bake != nullptr && t.bake->state == 3) return;   // the recorded take already holds this note
        // choke: the previous note of this track fades out quickly when this one starts
        if (r.chokeOld)
            for (int kk = 0; kk < numLanes; ++kk)
                for (auto& v : tracks[fam (r.track, kk)].voices)
                    if (v.active && v.startSample <= at && v.killAt < 0) kill (v, at, r.chokeTau, rate);
        // voice cap: the oldest tail fades out fast
        int count = 0; Voice* oldest = nullptr;
        for (auto& v : t.voices) if (v.active && v.killAt < 0) { ++count; if (! oldest || v.startSample < oldest->startSample) oldest = &v; }
        if (count >= r.cap && oldest) kill (*oldest, at, .025f, rate);
        // free slot (or steal the oldest)
        Voice* slot = nullptr;
        for (auto& v : t.voices) if (! v.active) { slot = &v; break; }
        if (! slot) { slot = &t.voices[0]; for (auto& v : t.voices) if (v.startSample < slot->startSample) slot = &v; }

        auto& v = *slot;
        v = Voice();
        v.active = true; v.rc = r; t.used = true; if (r.track >= 64) t.ringAt = at;
        v.slot = (int) (slot - t.voices);
        if (r.chkMask != 0) for (int j = 0; j < 32; ++j) if (j != r.track % 32 && ((r.chkMask >> j) & 1u)) chokeLast (tracks, j, at, rate);
        if (r.nid > 0)   // a key-up that came before the note started
            for (int k = 0; k < t.nRel; ++k) if (t.relId[k] == r.nid) { v.relAbs = t.relAt[k]; t.relAt[k] = t.relAt[t.nRel - 1]; t.relId[k] = t.relId[t.nRel - 1]; --t.nRel; break; }
        if (r.nzBuf != nullptr) v.nzPos = (double) std::llround (r.nzOff * r.nzBuf->sampleRate);
        if (r.dType >= 0) { auto& D = t.dirt[(size_t) v.slot]; for (auto& o : D.sh) o = Os2xShaper(); dirtCurve (D.cu, r.dType, r.dDrv); }
        v.lat = 0; v.shLat = (r.drvK != 0 ? 128 : 0) + (r.foldK != 0 ? 128 : 0);   // 0.32.0 the shapers delay the sound themselves
        if (v.shLat > 0) t.shp[(size_t) v.slot] = Track::Shp();
        v.startSample = at + v.lat;
        for (int k = 0; k < juce::jmin (8, r.nOsc); ++k) v.oPhase[k] = r.oPh[k];
        if (r.drC != 0) ChromeOsc::prep (r.drHz, rate, v.dr1, v.dr2, v.drFac);
        if (r.buf == nullptr) { v.sDone = true; v.stereo = false; }
        else
        {
            const auto& b = *r.buf;
            const double len = b.data.getNumSamples();
            v.pos = juce::jlimit (0.0, len * .98, (double) std::llround (r.startSec * b.sampleRate));   // the browser rounds the start offset to a whole frame
            v.srcEnd = r.endSec >= 0 ? juce::jmin (len, r.endSec * b.sampleRate) : len;
            if (r.loopEnd > 0)
            {
                // the browser: a valid loopStart < loopEnd loops that part (its end no later than the buffer's), else the whole buffer;
                // a start past the loop's end goes to the loop's start
                double e = len, d = len;
                if (r.loopStart >= 0 && r.loopStart < r.loopEnd) { e = juce::jmin (r.loopEnd * b.sampleRate, len); d = e - r.loopStart * b.sampleRate; }
                if (d > 0) { v.lE = e; v.lD = d; if (v.pos >= v.lE) v.pos = juce::jmin (juce::jmax (0.0, r.loopStart) * b.sampleRate, len - 1); }
            }
            v.stereo = b.data.getNumChannels() > 1;
            if (r.nBd == 5)
            {
                static constexpr double edge[6] { 0, 160, 520, 1600, 5000, 22000 };
                v.srcEnd = len; v.pos = len;
                for (int k = 0; k < 5; ++k)
                {
                    v.bp[k] = juce::jlimit (0.0, len * .995, (double) std::llround (r.bdS[k] * b.sampleRate)); v.pos = juce::jmin (v.pos, v.bp[k]);
                    if (k > 0) v.bHi[k].set (2, edge[k], .5, rate);
                    if (k < 4) v.bLo[k].set (1, edge[k + 1], .5, rate);
                }
            }
        }
        for (int x = 0; x < r.nXf; ++x) { v.xfc[x] = r.xf[x].fStart > 0 ? r.xf[x].fStart : r.xf[x].fc; if (r.xf[x].type < 8) v.xbq[x].set (r.xf[x].type, v.xfc[x], r.xf[x].q, rate); else if (r.xf[x].type >= 16) v.xbq[x].set (r.xf[x].type - 16, v.xfc[x], r.xf[x].q, rate); else v.stereo = true; }
        if (r.ldMode >= 0) v.stereo = true;   // the ladder worklet always gives 2 channels, so the panner treats the note as stereo
        v.pan0 = r.pan; panGains (v, r.pan);
        for (auto& L : v.rc.lfo) if (L.d > 0 && L.kind == 0) ChromeOsc::prep (L.f, rate, L.r1, L.r2, L.fac);
        if (r.ftype || r.ldMode >= 0)
        {
            v.fcur = r.fStart > 0 ? r.fStart : r.fc;
            v.fCoef = 1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.fTau) * rate));
            v.filt.set (r.ftype, v.fcur, r.fq, rate);
        }
        if (r.vtone > 0) v.vt.set (1, r.vtone, .5, rate);
        if (r.shelfDb != 0) v.shelf.set (4, 3500, 0, rate, r.shelfDb);
        v.env = (r.useEnv && r.a > 0) ? 0.f : 1.f;
    }

    // CHOKE GROUP: the track's most recent note that is still sounding stops fast (the screen's killVoice: 6 ms)
    // the last note of a track and its FX-lock lane (0.28.0: the two together)
    static void chokeLast (Track* tr, int base, juce::int64 at, double rate)
    {
        Voice* last = nullptr;
        for (int kk = 0; kk < numLanes; ++kk)
            for (auto& v : tr[fam (base, kk)].voices) if (v.active && v.killAt < 0 && v.startSample <= at && (last == nullptr || v.startSample > last->startSample)) last = &v;
        if (last == nullptr) return;
        // 0.26.0 a shaped CHOP slice is 5 voices that start together (one per band): the last note is all of them
        const juce::int64 st = last->startSample;
        for (int kk = 0; kk < numLanes; ++kk)
            for (auto& v : tr[fam (base, kk)].voices) if (v.active && v.killAt < 0 && v.startSample == st) kill (v, at, .006f, rate);
    }

    // the screen's td-ladder, sample for sample: its resonance eases below self-oscillation after 120 ms of silent input
    static void ladder (LadderState& st, int mode, double res, double dr, float acc, float& l, float& rr, double fc, double rate, juce::int64 age)
    {
        const float pk = juce::jmax (std::abs (l), std::abs (rr)); st.pk = juce::jmax (st.pk, pk);
        if ((age & 127) == 127)
        {
            if (st.pk > 1.0e-4f) { st.sil = 0; st.fade = 1; }
            else { st.sil += 128; if (st.sil > rate * .12) st.fade = (float) juce::jmax (0.0, st.fade - 128.0 / (rate * .08)); }
            st.pk = 0;
        }
        const bool m3 = mode == 1;
        const double kFull = m3 ? res * 7.2 : res * 3.95, kSafe = m3 ? 7.2 : 3.6, k = st.fade >= 1 ? kFull : juce::jmin (kFull, kSafe + (kFull - kSafe) * st.fade), comp = m3 ? 1 + kFull * .18 : 1 + kFull * .55;
        fc = juce::jlimit (20.0, rate * .45, fc);
        const double g = std::tan (juce::MathConstants<double>::pi / rate * fc), G = g / (1 + g), d = 1 / (1 + g);
        for (int c = 0; c < 2; ++c)
        {
            double* s = st.s[c]; const double xin = (c ? rr : l) * dr; double y;
            if (m3)
            {
                const double S = (G * G * s[0] + G * s[1] + s[2]) * d, u = std::tanh ((xin - k * S) / (1 + k * G * G * G));
                double vv = (u - s[0]) * G; const double y1 = vv + s[0]; s[0] = y1 + vv;
                vv = (y1 - s[1]) * G; const double y2 = vv + s[1]; s[1] = y2 + vv;
                vv = (y2 - s[2]) * G; const double y3 = vv + s[2]; s[2] = y3 + vv;
                y = std::tanh (y3 * comp * 3 / juce::jmax (1.0, dr * .7)) * .9;
            }
            else
            {
                const double S = (G * G * G * s[0] + G * G * s[1] + G * s[2] + s[3]) * d, u = std::tanh ((xin - k * S) / (1 + k * G * G * G * G));
                double vv = (u - s[0]) * G; const double y1 = vv + s[0]; s[0] = y1 + vv;
                vv = (y1 - s[1]) * G; const double y2 = vv + s[1]; s[1] = y2 + vv;
                vv = (y2 - s[2]) * G; const double y3 = vv + s[2]; s[2] = y3 + vv;
                vv = (y3 - s[3]) * G; const double y4 = vv + s[3]; s[3] = y4 + vv;
                y = y4 * comp / juce::jmax (1.0, dr * .8);
            }
            (c ? rr : l) = (float) (y * acc);
        }
    }

    void flushChk (int n, double rate)
    {
        for (auto& t : tracks)
        {
            int keep = 0;
            for (int k = 0; k < t.nChk; ++k) { if (t.chkAt[k] < sampleNow + n) chokeLast (tracks, (int) (&t - tracks) & 31, t.chkAt[k], rate); else t.chkAt[keep++] = t.chkAt[k]; }
            t.nChk = keep;
        }
    }

    static void kill (Voice& v, juce::int64 at, float tau, double rate)
    {
        v.killAt = at + v.lat;
        v.killCoef = (float) (1.0 - std::exp (-1.0 / (juce::jmax (.001f, tau) * rate)));
    }

    // one track, this block → t.out
    void renderTrack (int ti)
    {
        auto& t = tracks[ti];
        const int n = blockN; const double rate = blockRate;
        float* L = t.out.getWritePointer (0); float* R = t.out.getWritePointer (1);
        juce::FloatVectorOperations::clear (L, n); juce::FloatVectorOperations::clear (R, n);

        // XY PAD bus for this block: BEND (12 ms), VIB depth / TREM depth / FILTER (30 ms), VIB rate (50 ms spinning, else 200 ms)
        if (t.pmOn)
        {
            const float cB = (float) (1.0 - std::exp (-1.0 / (.012 * rate))), cM = (float) (1.0 - std::exp (-1.0 / (.03 * rate))), cR = (float) (1.0 - std::exp (-1.0 / (t.pmVtau * rate)));
            bool idle = true;
            for (int i = 0; i < n && i < 8192; ++i)
            {
                t.pmV[0] += (t.pmT[0] - t.pmV[0]) * cB; t.pmV[1] += (t.pmT[1] - t.pmV[1]) * cM; t.pmV[2] += (t.pmT[2] - t.pmV[2]) * cR;
                t.pmV[3] += (t.pmT[3] - t.pmV[3]) * cM; t.pmV[4] += (t.pmT[4] - t.pmV[4]) * cM;
                t.pmDet[(size_t) i] = t.pmV[0] + t.pmV[1] * (float) std::sin (juce::MathConstants<double>::twoPi * t.vibPh);
                t.pmTrem[(size_t) i] = t.pmV[3] * (float) std::sin (juce::MathConstants<double>::twoPi * t.tremPh);
                t.pmCut[(size_t) i] = t.pmV[4];
                t.vibPh += t.pmV[2] / rate; t.vibPh -= std::floor (t.vibPh); t.tremPh += 6.2 / rate; t.tremPh -= std::floor (t.tremPh);
            }
            for (int k = 0; k < 5; ++k) if (k != 2 && (std::abs (t.pmT[k]) > 1.0e-4f || std::abs (t.pmV[k]) > 1.0e-4f)) idle = false;
            if (idle) { t.pmOn = false; for (int k = 0; k < 5; ++k) if (k != 2) t.pmV[k] = 0; }
        }
        const bool baked = t.bake != nullptr && t.bake->state == 3;
        if (! baked)
        {
            for (auto& v : t.voices) if (v.active) renderVoice (v, L, R, n, rate, t);
            strip (t, L, R, n, rate);
        }
        else
        {
            // strip events still arrive: keep the strip's stages current, without computing them
            for (int k = 0; k < t.nPend; ++k) if (t.pendAt[k] < sampleNow + n) cxSwitch (t, t.pend[k], t.pendAt[k], rate);
            { int keep = 0; for (int k = 0; k < t.nPend; ++k) if (t.pendAt[k] >= sampleNow + n) { t.pend[keep] = t.pend[k]; t.pendAt[keep] = t.pendAt[k]; ++keep; } t.nPend = keep; }
            for (int k = 0; k < t.nFading; ++k) t.fading[k]->done.store (true);
            t.nFading = 0;
        }
        bakeRun (t, L, R, n, rate);
        { bool any = false; for (auto& v : t.voices) if (v.active) { any = true; break; } if (any && t.eqT.cmp) t.compHold = (juce::int64) (.05 * rate); else t.compHold = juce::jmax<juce::int64> (0, t.compHold - n); }

        // strip: volume (smoothed like setTargetAtTime 15 ms) → role low-cut → kick duck
        const float volT = t.vol.load(), hz = t.hz.load();
        if (std::abs (hz - t.hzNow) > .01f) { t.hzNow = hz; t.hp.set (2, hz, .6, rate); }
        if (! t.wasBusy) t.volNow = volT;   // 0.31.0 a fader moved while the track was silent: the next note starts at its new level
        const float vc = (float) (1.0 - std::exp (-1.0 / (.015 * rate)));
        const float dcA = (float) (1.0 - std::exp (-1.0 / (.003 * rate))), dcR = (float) (1.0 - std::exp (-1.0 / (.07 * rate)));
        for (int i = 0; i < n; ++i)
        {
            const juce::int64 s = sampleNow + i;
            for (int k = 0; k < t.nDucks; ++k)
                if (t.ducks[k].at == s) { t.duckTarget = 1.f - t.ducks[k].depth; t.duckBackAt = s + (juce::int64) (.028 * rate); }
            if (t.duckBackAt >= 0 && s >= t.duckBackAt) { t.duckTarget = 1.f; t.duckBackAt = -1; }
            t.duckNow += (t.duckTarget - t.duckNow) * (t.duckTarget < t.duckNow ? dcA : dcR);
            t.volNow += (volT - t.volNow) * vc;
            const float g = t.volNow * t.duckNow;
            L[i] = t.hp.run (0, L[i] * g);
            R[i] = t.hp.run (1, R[i] * g);
        }
        t.tapPre.write (L, R, n, sampleNow);
        insert (t, L, R, n, rate);
        t.tapPost.write (L, R, n, sampleNow);
        if (wantPk.load (std::memory_order_relaxed))
        {
            float p = 0; for (int i = 0; i < n; ++i) p = juce::jmax (p, std::abs (L[i]), std::abs (R[i]));
            if (p > t.pk.load (std::memory_order_relaxed)) t.pk.store (p, std::memory_order_relaxed);
        }

        // FX SEND: dry ×(1 − SEND) to the mix, ×SEND to the board (both smoothed 15 ms like the browser's faders)
        {
            const float wT = t.wet.load();
            if (! t.wasBusy) t.wetNow = wT;
            const bool toBoard = fx.boardOf (ti) >= 0;
            t.sending = toBoard && (wT > 0 || t.wetNow > 1.0e-6f);
            if (wT > 0 || t.wetNow > 1.0e-6f)
            {
                float* xL = t.snd.getWritePointer (0); float* xR = t.snd.getWritePointer (1);
                for (int i = 0; i < n; ++i)
                {
                    t.wetNow += (wT - t.wetNow) * vc;
                    if (t.sending) { xL[i] = L[i] * t.wetNow; xR[i] = R[i] * t.wetNow; }
                    L[i] *= 1.f - t.wetNow; R[i] *= 1.f - t.wetNow;
                }
            }
        }

        // forget duck events that are done
        int keep = 0;
        for (int k = 0; k < t.nDucks; ++k) if (t.ducks[k].at >= sampleNow + n) t.ducks[keep++] = t.ducks[k];
        t.nDucks = keep;
    }

    // voices → LOW / HIGH shelves → RING → CHAOS (dry 1 without CHAOS, 0 with it) → the track fader (the browser's strip)
    void strip (Track& t, float* L, float* R, int n, double rate)
    {
        if (t.stripDirty.load())
        {
            const juce::SpinLock::ScopedTryLockType sl (t.stripLock);
            if (sl.isLocked()) { t.stripT = t.stripNext; t.stripOn = t.stripWant.load(); t.stripDirty.store (false); if (! t.stripInit) { t.loNow = t.stripT.lo; t.hiNow = t.stripT.hi; t.ringNow = t.stripT.ring; t.rhzNow = t.stripT.rhz; } }
        }
        if (! t.stripOn && t.cx == nullptr && t.nFading == 0 && t.nPend == 0) return;
        bool voices = false; for (auto& v : t.voices) if (v.active) { voices = true; break; }
        if (voices) { t.stripSleep = false; t.quiet = 0; }
        const float k015 = (float) (1.0 - std::exp (-1.0 / (.015 * rate)));
        float pk = 0;
        for (int i = 0; i < n; ++i)
        {
            const juce::int64 s = sampleNow + i;
            for (int k = 0; k < t.nPend; ++k)
                if (t.pendAt[k] == s) cxSwitch (t, t.pend[k], s, rate);
            if (s == t.ringAt) t.ringPh = 0;
            const float lo0 = t.loNow, hi0 = t.hiNow;
            t.loNow += (t.stripT.lo - t.loNow) * k015; t.hiNow += (t.stripT.hi - t.hiNow) * k015;
            t.ringNow += (t.stripT.ring - t.ringNow) * k015; t.rhzNow += (t.stripT.rhz - t.rhzNow) * k015;
            if (! t.stripInit || std::abs (t.loNow - lo0) > 1.0e-4f) t.loBq.set (5, 180, 0, rate, t.loNow);
            if (! t.stripInit || std::abs (t.hiNow - hi0) > 1.0e-4f) t.hiBq.set (4, 4500, 0, rate, t.hiNow);
            t.stripInit = true;
            float x = L[i], y = R[i];
            if (std::abs (t.loNow) > 1.0e-4f) { x = t.loBq.run (0, x); y = t.loBq.run (1, y); }
            if (std::abs (t.hiNow) > 1.0e-4f) { x = t.hiBq.run (0, x); y = t.hiBq.run (1, y); }
            if (t.ringNow > 1.0e-5f)
            {
                const float rg = (1.f - t.ringNow) + t.ringNow * (float) std::sin (juce::MathConstants<double>::twoPi * t.ringPh);
                t.ringPh += t.rhzNow / rate; if (t.ringPh >= 1) t.ringPh -= 1;
                x *= rg; y *= rg;
            }
            float oL = x * t.dryNow, oR = y * t.dryNow;
            if (t.cx != nullptr) { float a = x * t.cx->ig, b = y * t.cx->ig; t.cx->run (a, b, rate); oL += a * t.cx->g; oR += b * t.cx->g; }
            for (int k = 0; k < t.nFading; ++k)
            {
                auto* c = t.fading[k];
                if (c->fadeAt >= 0 && s >= c->fadeAt) c->g += (c->gT - c->g) * (float) (1.0 - std::exp (-1.0 / (c->gTau * rate)));
                float a = 0, b = 0; c->run (a, b, rate); oL += a * c->g; oR += b * c->g;
            }
            L[i] = oL; R[i] = oR;
            pk = juce::jmax (pk, std::abs (oL), std::abs (oR));
        }
        // finished events, finished fades
        { int keep = 0; for (int k = 0; k < t.nPend; ++k) if (t.pendAt[k] >= sampleNow + n) { t.pend[keep] = t.pend[k]; t.pendAt[keep] = t.pendAt[k]; ++keep; } t.nPend = keep; }
        { int keep = 0; for (int k = 0; k < t.nFading; ++k) { auto* c = t.fading[k]; if (c->fadeAt >= 0 && sampleNow + n > c->fadeAt && c->g < 1.0e-5f) c->done.store (true); else { t.fading[keep] = c; t.fadingOld[keep] = t.fadingOld[k]; ++keep; } } t.nFading = keep; }
        // a strip with no notes and nothing left ringing for a second stops computing (the browser unplugs it after its tail)
        if (! voices && pk < 1.0e-6f) { t.quiet += n; if (t.quiet > (juce::int64) rate) t.stripSleep = true; } else t.quiet = 0;
    }

    // record the live loop twice from its start, then play the takes in turn (sample-exact at the loop boundaries)
    void bakeRun (Track& t, float* L, float* R, int n, double rate)
    {
        if (auto* b = t.bake)
        {
            for (int i = 0; i < n; ++i)
            {
                const juce::int64 s = sampleNow + i;
                if (b->state == 0) { if (s == b->b0) { b->state = 1; b->pos = 0; } else continue; }
                if (b->state == 1 || b->state == 2)
                {
                    const int tk = b->state - 1;
                    b->buf[tk][0][(size_t) b->pos] = L[i]; b->buf[tk][1][(size_t) b->pos] = R[i];
                    if (++b->pos >= b->L) { b->pos = 0; if (b->state == 1) b->state = 2; else { b->state = 3; b->take = 0; } }
                    continue;
                }
                L[i] = b->buf[b->take][0][(size_t) b->pos]; R[i] = b->buf[b->take][1][(size_t) b->pos];
                if (++b->pos >= b->L) { b->pos = 0; b->take ^= 1; }
            }
        }
        if (auto* o = t.bakeOut)   // a take fading out over the live sound (the track was touched)
        {
            const float k = (float) (1.0 - std::exp (-1.0 / (.012 * rate)));
            for (int i = 0; i < n; ++i)
            {
                o->g += (o->gT - o->g) * k;
                L[i] += o->buf[o->take][0][(size_t) o->pos] * o->g; R[i] += o->buf[o->take][1][(size_t) o->pos] * o->g;
                if (++o->pos >= o->L) { o->pos = 0; o->take ^= 1; }
            }
            if (o->g < 1.0e-4f) { o->done.store (true); t.bakeOut = nullptr; }
        }
    }

    void cxSwitch (Track& t, const CxEvent& e, juce::int64 s, double rate)
    {
        // at most one old stage rings out: earlier ones fade out fast
        for (int k = 0; k < t.nFading; ++k) if (t.fadingOld[k]) { t.fading[k]->gT = 0; t.fading[k]->gTau = .02f; t.fading[k]->fadeAt = s; t.fadingOld[k] = false; }
        if (t.cx != nullptr)
        {
            const float rt = e.quick ? .12f : juce::jmin (1.2f, e.tail), tc = e.quick ? .06f : .2f;
            t.cx->ig = 0; t.cx->gT = 0; t.cx->gTau = tc; t.cx->fadeAt = s + (juce::int64) (rt * rate);
            if (t.nFading < 8) { t.fading[t.nFading] = t.cx; t.fadingOld[t.nFading] = ! e.quick; ++t.nFading; }
            else t.cx->done.store (true);
        }
        t.cx = e.chain;
        if (t.cx != nullptr) { t.cx->ig = 1; t.cx->g = 1; t.dryNow = 0; } else t.dryNow = 1;
    }

    // insert EQ + frequency ducker, after the role low-cut (the browser order: fader → low-cut → insert → kick duck; the duck is a gain, so its place does not matter)
    void insert (Track& t, float* L, float* R, int n, double rate)
    {
        if (t.eqDirty.load())
        {
            const juce::SpinLock::ScopedTryLockType sl (t.eqLock);
            if (sl.isLocked())
            {
                const bool shapeChanged = t.eqNext.n != t.eqT.n || std::memcmp (t.eqNext.type, t.eqT.type, sizeof (t.eqT.type)) != 0;
                t.eqT = t.eqNext; t.eqDirty.store (false);
                if (shapeChanged || ! t.eqOn) { t.eqNow = t.eqT; for (int k = 0; k < t.eqT.n; ++k) { t.eqBq[k] = Biquad(); t.eqBq[k].set (t.eqT.type[k], t.eqT.f[k], t.eqT.q[k], rate, t.eqT.g[k]); } t.outNow = t.eqT.out; }
                if (t.eqT.dk && ! t.eqNow.dk) { t.dkBq = Biquad(); t.dkGain = 0; }
                t.eqNow.dk = t.eqT.dk; t.eqNow.dkF = t.eqT.dkF; t.eqNow.dkQ = t.eqT.dkQ;
                t.eqOn = t.eqT.n > 0 || t.eqT.dk || t.eqT.cmp || std::abs (t.eqT.out - 1.f) > 1.0e-4f;
            }
        }
        if (! t.eqOn) return;
        // knob moves glide like the browser's 20 ms ramps (once per block)
        const float a = (float) (1.0 - std::exp (-(double) n / (.02 * rate)));
        bool moved = false;
        for (int k = 0; k < t.eqNow.n; ++k)
        {
            auto glide = [&] (float& v, float target) { if (std::abs (target - v) > 1.0e-4f * (1 + std::abs (target))) { v += (target - v) * a; moved = true; } else v = target; };
            const float f0 = t.eqNow.f[k], q0 = t.eqNow.q[k], g0 = t.eqNow.g[k];
            glide (t.eqNow.f[k], t.eqT.f[k]); glide (t.eqNow.q[k], t.eqT.q[k]); glide (t.eqNow.g[k], t.eqT.g[k]);
            if (t.eqNow.f[k] != f0 || t.eqNow.q[k] != q0 || t.eqNow.g[k] != g0) t.eqBq[k].set (t.eqNow.type[k], t.eqNow.f[k], t.eqNow.q[k], rate, t.eqNow.g[k]);
        }
        juce::ignoreUnused (moved);
        const float o0 = t.outNow; t.outNow += (t.eqT.out - t.outNow) * a;
        for (int k = 0; k < t.eqNow.n; ++k)
        {
            auto& bq = t.eqBq[k];
            for (int i = 0; i < n; ++i) { L[i] = bq.run (0, L[i]); R[i] = bq.run (1, R[i]); }
        }
        if (o0 != 1.f || t.outNow != 1.f)
            for (int i = 0; i < n; ++i) { const float g = o0 + (t.outNow - o0) * (float) i / (float) n; L[i] *= g; R[i] *= g; }

        // frequency ducker: dips by g dB with a 3 ms fall, back to 0 dB from 35 ms later with r/3
        if (t.eqNow.dk)
        {
            for (int i = 0; i < n; ++i)
            {
                const juce::int64 s = sampleNow + i;
                for (int k = 0; k < t.nDks; ++k)
                    if (t.dks[k].at == s) { t.dkTarget = t.dks[k].g; t.dkTau = .003f; t.dkBackAt = s + (juce::int64) (.035 * rate); t.dkBackTau = juce::jmax (.001f, t.dks[k].r / 3); }
                if (t.dkBackAt >= 0 && s >= t.dkBackAt) { t.dkTarget = 0; t.dkTau = t.dkBackTau; t.dkBackAt = -1; }
                if ((i & 15) == 0)
                {
                    const float c = (float) (1.0 - std::exp (-16.0 / (t.dkTau * rate)));
                    t.dkGain += (t.dkTarget - t.dkGain) * c;
                    t.dkBq.set (6, t.eqNow.dkF, t.eqNow.dkQ, rate, t.dkGain);
                }
                L[i] = t.dkBq.run (0, L[i]); R[i] = t.dkBq.run (1, R[i]);
            }
            int keep = 0;
            for (int k = 0; k < t.nDks; ++k) if (t.dks[k].at >= sampleNow + n) t.dks[keep++] = t.dks[k];
            t.nDks = keep;
        }
        else t.nDks = 0;

        // insert compressor (after EQ and ducker, like the browser's insert), then its make-up gain (20 ms glide)
        if (t.eqT.cmp)
        {
            if (! t.compWas) { t.comp = CompKernel(); t.mkNow = t.eqT.cmk; t.compWas = true; }
            t.comp.process (L, R, n, rate, t.eqT.cth, t.eqT.cra, t.eqT.cat, t.eqT.cre, 1.f);
            const float km = (float) (1.0 - std::exp (-1.0 / (.02 * rate)));
            for (int i = 0; i < n; ++i) { t.mkNow += (t.eqT.cmk - t.mkNow) * km; L[i] *= t.mkNow; R[i] *= t.mkNow; }
        }
        else t.compWas = false;
    }

    static inline float crush (const Recipe& r, float x)
    {
        const float Lq = std::pow (2.f, (float) (r.crushBits - 1));
        return juce::jlimit (-1.f, 1.f, (std::floor (juce::jlimit (-1.f, 1.f, x) * Lq) + .5f) / Lq) * r.crushGain;
    }

    static bool r_lfo (const Voice& v, int k) { return v.rc.lfo[k].d > 0; }
    static double mdV (const Recipe& r, double t, int type) { return r.mdT == type ? r.mdD * std::sin (juce::MathConstants<double>::twoPi * r.mdHz * t) * (type == 3 ? 0.0 : 1.0) + (type == 3 ? r.mdD : 0.0) : 0.0; }
    static double glide (const Recipe& r, double t) { return r.glT > 0 && r.glR0 != 1 && t < r.glT ? r.glR0 + (1.0 - r.glR0) * t / r.glT : 1.0; }
    static double penv (const Recipe& r, double t)
    {
        if (r.peC == 0) return 0;
        if (r.peK > 0)   // setValueCurveAtTime: 48 points, straight lines between them, then the last (0)
        {
            if (t >= r.peT) return 0;
            const double x = t / r.peT * 47.0; const int k = (int) x; const double f = x - k;
            const double a = std::pow (1.0 - k / 47.0, (double) r.peK), b = std::pow (1.0 - juce::jmin (47, k + 1) / 47.0, (double) r.peK);
            return r.peC * (a + (b - a) * f);
        }
        return t < .001 ? r.peC : r.peC * std::exp (-(t - .001) / r.peTau);
    }

    // StereoPanner (Web Audio spec); the pan is clamped to −1…1 like the browser's
    static void panGains (Voice& v, double pan)
    {
        const double p = juce::jlimit (-1.0, 1.0, pan);
        if (! v.stereo)
        {
            const double x = (p + 1) / 2 * juce::MathConstants<double>::halfPi;
            v.gl = (float) std::cos (x); v.gr = (float) std::sin (x); v.xl = v.xr = 0;
        }
        else
        {
            const double x = (p <= 0 ? p + 1 : p) * juce::MathConstants<double>::halfPi;
            const float gL = (float) std::cos (x), gR = (float) std::sin (x);
            if (p <= 0) { v.gl = 1; v.xl = gL; v.gr = gR; v.xr = 0; }    // L = inL + inR·gL, R = inR·gR
            else        { v.gl = gL; v.xl = 0; v.gr = 1; v.xr = gR; }    // L = inL·gL, R = inR + inL·gR
        }
    }

    void renderVoice (Voice& v, float* L, float* R, int n, double rate, Track& tk)
    {
        const auto& LT = LfoTables::get();
        const bool lfP = r_lfo (v, 0), lfC = r_lfo (v, 1), lfA = r_lfo (v, 2), lfN = r_lfo (v, 3);
        const auto& r = v.rc;
        const bool hasB = r.buf != nullptr, hasO = r.nOsc > 0 || r.subG > 0 || r.nzBuf != nullptr;
        const bool pmOn = r.pm && tk.pmOn;
        auto pmD = [&] (int i) -> double { return pmOn && i < 8192 ? (double) tk.pmDet[(size_t) i] : 0.0; };
        auto& DD = tk.dirt[(size_t) v.slot]; const float* dcu = DD.cu; auto& dsh = DD.sh;
        const float* s0 = hasB ? r.buf->data.getReadPointer (0) : nullptr;
        const float* s1 = hasB ? r.buf->data.getReadPointer (v.stereo ? 1 : 0) : nullptr;
        const double step = hasB ? r.rate * r.buf->sampleRate / rate : 0.0;
        const int last = hasB ? r.buf->data.getNumSamples() - 1 : 0;
        const juce::int64 sStopAt = r.sampleStop >= 0 ? (juce::int64) (r.sampleStop * rate) : -1;
        const auto& CO = ChromeOsc::get();
        const double aS = r.a * rate;
        const float dCoef = (float) (1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.d / 3) * rate)));
        const float rCoef = (float) (1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.r / 3) * rate)));
        juce::int64 relAt = r.gate > 0 ? (juce::int64) (juce::jmax (r.gate, (double) r.a + .005) * rate) : -1;
        juce::int64 stopAt = r.stopSec >= 0 ? (juce::int64) (r.stopSec * rate) : -1;
        if (v.relAbs >= 0)   // KEY released: the envelope falls from where it is now, the note stops r × 1.5 + 50 ms later
        {
            const juce::int64 ra = juce::jmax<juce::int64> (0, v.relAbs - (v.startSample - v.lat));
            relAt = relAt >= 0 ? juce::jmin (relAt, ra) : ra;
            const juce::int64 sa = ra + (juce::int64) ((r.r * 1.5 + .05) * rate);
            stopAt = stopAt >= 0 ? juce::jmin (stopAt, sa) : sa;
        }
        const juce::int64 fadeS = r.fadeAt >= 0 ? (juce::int64) std::ceil (r.fadeAt * rate) : -1;
        const float fdCoef = (float) (1.0 - std::exp (-1.0 / (.002 * rate)));

        for (int i = 0; i < n; ++i)
        {
            const juce::int64 s = sampleNow + i;
            if (s < v.startSample) continue;
            const juce::int64 age = s - v.startSample;
            if (v.killAt >= 0 && v.killGain < 1.0e-4f) { v.active = false; return; }
            if (v.tailN > 0) { if (--v.tailN == 0) { v.active = false; return; } }
            else if (stopAt >= 0 && age >= stopAt) { if (v.shLat == 0) { v.active = false; return; } v.tailN = v.shLat; }
            if (v.tailN == 0 && ! v.sDone && ((v.lE <= 0 && v.pos >= v.srcEnd - 1) || (sStopAt >= 0 && age >= sStopAt)))
            {
                if (! hasO) { if (v.shLat == 0) { v.active = false; return; } v.tailN = v.shLat; }
                v.sDone = true;   // the oscillators go on: the sample is silent from here
            }

            float l = 0, rr = 0; const bool src = v.tailN == 0;
            if (src && ! v.sDone)
            {
            // read (linear interpolation)
            const int ip = (int) v.pos; const float fr = (float) (v.pos - ip);
            int i2 = ip + 1;
            if (i2 > last) i2 = v.lE > 0 ? juce::jlimit (0, last, (int) (v.pos + 1 - v.lD)) : last;
            if (r.nBd == 5)
            {
                for (int k = 0; k < 5; ++k)
                {
                    float a = 0, b = 0; const int bi = (int) v.bp[k];
                    if (bi < last) { const float bf = (float) (v.bp[k] - bi); a = s0[bi] + (s0[bi + 1] - s0[bi]) * bf; b = v.stereo ? s1[bi] + (s1[bi + 1] - s1[bi]) * bf : a; }
                    if (k > 0) { a = v.bHi[k].run (0, a); b = v.bHi[k].run (1, b); }
                    if (k < 4) { a = v.bLo[k].run (0, a); b = v.bLo[k].run (1, b); }
                    l += a * r.slv; rr += b * r.slv;
                }
            }
            else
            {
            l = (s0[ip] + (s0[i2] - s0[ip]) * fr) * r.slv;
            rr = (s1[ip] + (s1[i2] - s1[ip]) * fr) * r.slv;
            }
            if ((r.kfmI > 0 || lfP || r.glT > 0 || r.peC != 0 || pmOn || r.mdT == 1) && ((s & 127) == 0 || age == 0))   // the browser's 128-sample grid (detune is k-rate); a note starting mid-block keeps the old value
            {
                const double t = (double) (age == 0 ? 0 : age) / rate;
                double cents = 0;
                if (r.kfmI > 0)
                {
                    const double I = t >= .8 ? 0.0 : t < .002 ? r.kfmI : r.kfmI * std::exp (-(t - .002) / r.kfmTau);
                    cents += I * std::sin (juce::MathConstants<double>::twoPi * r.kfmHz * t);
                }
                if (lfP) cents += r.lfo[0].d * 1200.0 * LT.value (r.lfo[0], t);
                cents += pmD (i) + mdV (r, t, 1);
                v.fmMul = std::exp2 ((cents + penv (r, t)) / 1200.0) * glide (r, t);
            }
            v.pos += step * v.fmMul;
            if (r.nBd == 5) { v.pos = v.srcEnd; for (auto& q : v.bp) { q += step * v.fmMul; v.pos = juce::jmin (v.pos, q); } }
            if (v.lE > 0 && v.pos >= v.lE) v.pos -= v.lD;   // wrap, keeping the fraction
            }
            // SYNTH: the oscillators' detune is a-rate in the browser — FM thump, PITCH LFO and drift are followed every sample
            if (src && hasO)
            {
                const double t = (double) age / rate;
                double c = 0;
                if (r.kfmI > 0)
                {
                    const double I = t >= .8 ? 0.0 : t < .002 ? r.kfmI : r.kfmI * std::exp (-(t - .002) / r.kfmTau);
                    c += I * std::sin (juce::MathConstants<double>::twoPi * r.kfmHz * t);
                }
                if (lfP) c += r.lfo[0].d * 1200.0 * LT.value (r.lfo[0], t);
                c += pmD (i) + mdV (r, t, 1);
                float o = 0;
                if (r.nOsc > 0)
                {
                    double dr = 0;
                    if (r.drC != 0)
                    {
                        dr = r.drC * CO.value (0, v.dr1, v.dr2, v.drFac, v.drPhase);
                        v.drPhase += r.drHz / rate; v.drPhase -= std::floor (v.drPhase);
                    }
                    const double Ig = r.oscW == 8 ? (t < .001 ? r.fmI : r.fmI * (.12 + .88 * std::exp (-(t - .001) / r.fmTau))) : 0.0;
                    const double pe = penv (r, t), gl = glide (r, t), hz = r.oscHz * gl;
                    for (int k = 0; k < juce::jmin (8, r.nOsc); ++k)
                    {
                        const double dm = std::exp2 ((r.oDet[k] + dr + c + pe) / 1200.0);   // PITCH ENV reaches the carriers' detune only
                        double f = hz * dm;
                        if (r.oscW == 8)   // FM: the modulator's output (× index, in Hz) joins the carrier's frequency before its detune
                        {
                            const double fm = hz * r.fmR * std::exp2 ((r.oDet[k] + dr + c) / 1200.0);
                            int m1, m2; float mf; ChromeOsc::prep (std::abs (fm), rate, m1, m2, mf);
                            const float mo = CO.value (0, m1, m2, mf, v.mPhase[k]);
                            v.mPhase[k] += fm / rate; v.mPhase[k] -= std::floor (v.mPhase[k]);
                            f = (hz + Ig * mo) * dm;
                        }
                        int r1, r2; float fac; ChromeOsc::prep (std::abs (f), rate, r1, r2, fac);
                        o += r.oscW == 7 && r.cw != nullptr ? r.cw->value (r1, r2, fac, v.oPhase[k]) : CO.value (r.oscW == 8 ? 0 : r.oscW, r1, r2, fac, v.oPhase[k]);
                        v.oPhase[k] += f / rate; v.oPhase[k] -= std::floor (v.oPhase[k]);
                    }
                    o *= r.oscG;
                    if (r.dType >= 0 && ! r.dPost) o = dsh[0].run (o, [dcu] (float x) { return curveRead (dcu, x); }) * r.dGain;
                }
                if (r.subG > 0)
                {
                    const double f = r.oscHz * glide (r, t) * .5 * std::exp2 (c / 1200.0);
                    int r1, r2; float fac; ChromeOsc::prep (f, rate, r1, r2, fac);
                    o += r.subG * CO.value (0, r1, r2, fac, v.subPhase);
                    v.subPhase += f / rate; v.subPhase -= std::floor (v.subPhase);
                }
                if (r.nzBuf != nullptr)   // NOISE: the looped buffer (no detune reaches it)
                {
                    const float* z = r.nzBuf->data.getReadPointer (0); const int zl = r.nzBuf->data.getNumSamples();
                    const int ip = (int) v.nzPos; const float fr = (float) (v.nzPos - ip); int i2 = ip + 1; if (i2 >= zl) i2 -= zl;
                    o += r.nzG * (z[ip] + (z[i2] - z[ip]) * fr);
                    v.nzPos += r.nzRate * r.nzBuf->sampleRate / rate; if (v.nzPos >= zl) v.nzPos -= zl;
                }
                l += o; rr += o;
            }
            // CLICK (mono, joins before the envelope like in the browser)
            if (src && r.clk != nullptr)
            {
                const int cl = r.clk->data.getNumSamples();
                if (v.clkPos < cl - 1)
                {
                    const float* c0 = r.clk->data.getReadPointer (0);
                    const int cp = (int) v.clkPos; const float cf = (float) (v.clkPos - cp);
                    const float c = (c0[cp] + (c0[cp + 1] - c0[cp]) * cf) * r.clkGain;
                    l += c; rr += c;
                    v.clkPos += r.clkRate * r.clk->sampleRate / rate;
                }
            }

            // 0.26.0 a CHOP SHAPE band's filters run before the envelope, like the screen's bandPlay (types 17 LP / 18 HP)
            for (int x = 0; x < r.nXf; ++x) if (r.xf[x].type >= 16) { l = v.xbq[x].run (0, l); rr = v.xbq[x].run (1, rr); }

            // amp envelope (browser automation shapes)
            if (fadeS >= 0 && age >= fadeS) v.env += (0.f - v.env) * fdCoef;   // a slice's end (it overrides the envelope, like the later automation event)
            else if (r.useEnv)
            {
                if (relAt >= 0 && age >= relAt) v.env += (0.f - v.env) * rCoef;
                else if (r.a > 0 && age < aS) v.env = (float) (age / aS);
                else v.env += (r.s - v.env) * dCoef;
            }
            l *= v.env; rr *= v.env;

            // shapers → filter → velocity tone → organic shelf
            if (v.shLat > 0)
            {
                auto& S = tk.shp[(size_t) v.slot]; const auto& T = ShapeTab::get();
                if (r.drvK != 0)
                {
                    const auto& c = T.dr[juce::jlimit (0, 20, r.drvK)]; auto f = [&c] (float x) { return ShapeTab::at (c, x); };
                    l = S.d[0].run (l, f) * r.drvGain; rr = v.stereo ? S.d[1].run (rr, f) * r.drvGain : l;
                }
                if (r.foldK != 0)
                {
                    const auto& c = T.fo[juce::jlimit (0, 20, r.foldK)]; auto f = [&c] (float x) { return ShapeTab::at (c, x); };
                    l = S.f[0].run (l, f) * r.foldGain; rr = v.stereo ? S.f[1].run (rr, f) * r.foldGain : l;
                }
            }
            if (r.crushBits > 0) { l = crush (r, l); rr = crush (r, rr); }
            const double tPost = (double) (age + v.lat) / rate;   // what follows the shapers runs on the screen's clock (the shaper delay is on the sound only)
            if (r.ldMode >= 0)
            {
                if (r.fStart > 0 && age + v.lat >= (juce::int64) (.002 * rate) && (age & 7) == 0) v.fcur += (r.fc - v.fcur) * (1.0 - std::pow (1.0 - v.fCoef, 8.0));
                const double xc = (pmOn ? tk.pmCut[(size_t) i] : 0.f) + mdV (r, tPost, 3);
                const double cents = r.ldDet + (lfC ? r.lfo[1].d * 3.0 * LT.value (r.lfo[1], tPost) * 1200.0 : 0.0) + xc;
                ladder (v.ld, r.ldMode, r.ldRes, r.ldDrive, r.ldAcc, l, rr, v.fcur * std::exp2 (cents / 1200.0), rate, age);
            }
            if (r.ftype)
            {
                bool re = false;
                if (r.fStart > 0 && age + v.lat >= (juce::int64) (.002 * rate) && (age & 7) == 0)
                {
                    v.fcur += (r.fc - v.fcur) * (1.0 - std::pow (1.0 - v.fCoef, 8.0));
                    re = true;
                }
                const double xc = (pmOn ? tk.pmCut[(size_t) i] : 0.f) + mdV (r, tPost, 3);   // XY FILTER / the step's FILTER mod: cents on the filter
                if ((lfC || xc != 0) && (age & 1) == 0)   // CUTOFF LFO: ±depth × 3600 cents on the filter (the browser recomputes every sample; every 2nd is within 0.1 dB)
                    v.filt.set (r.ftype, v.fcur * std::exp2 ((lfC ? r.lfo[1].d * 3.0 * LT.value (r.lfo[1], tPost) : 0.0) + xc / 1200.0), r.fq, rate);
                else if (re && ! lfC && xc == 0) v.filt.set (r.ftype, v.fcur, r.fq, rate);
                l = v.filt.run (0, l) * r.fComp; rr = v.filt.run (1, rr) * r.fComp;
            }
            if (r.vtone > 0) { l = v.vt.run (0, l); rr = v.vt.run (1, rr); }
            for (int x = 0; x < r.nXf; ++x)   // stacked filters: their own envelope, no LFO
            {
                const auto& X = r.xf[x];
                if (X.type >= 16) continue;   // a band filter: already run before the envelope
                if (X.fStart > 0 && age + v.lat >= (juce::int64) (.002 * rate) && (age & 7) == 0)
                {
                    v.xfc[x] += (X.fc - v.xfc[x]) * (1.0 - std::pow (std::exp (-1.0 / (juce::jmax (.005f, X.fTau) * rate)), 8.0));
                    if (X.type < 8) v.xbq[x].set (X.type, v.xfc[x], X.q, rate);
                }
                if (X.type >= 8) ladder (v.xld[x], X.type == 9 ? 1 : 0, X.res, X.drive, 1.f, l, rr, v.xfc[x], rate, age);
                else { l = v.xbq[x].run (0, l) * X.comp; rr = v.xbq[x].run (1, rr) * X.comp; }
            }
            if (r.dType >= 0 && r.dPost) { auto cv = [dcu] (float x) { return curveRead (dcu, x); }; l = dsh[1].run (l, cv) * r.dGain; rr = dsh[2].run (rr, cv) * r.dGain; }
            if (r.shelfDb != 0) { l = v.shelf.run (0, l); rr = v.shelf.run (1, rr); }

            // level, choke fade, pan
            float g = r.gain;
            if (r.dcvT > 0)
            {
                const double x = (double) age / (r.dcvT * rate);
                if (x >= 1) g = 0;
                else if (r.dcv > 0) g *= (float) std::pow (1.0 - x, 1.0 + r.dcv * 4.0);
                else { const double a2 = std::abs (r.dcv); g *= (float) ((1.0 + a2 * 2.5 * std::pow (x, .8)) * (1.0 - std::pow (x, 8.0))); }
            }
            g += (pmOn ? tk.pmTrem[(size_t) i] : 0.f) + (float) mdV (r, tPost, 2);   // XY TREM / the step's TREM mod: added to the level
            if (lfA) g *= 1.f - r.lfo[2].d * .5f + r.lfo[2].d * .5f * LT.value (r.lfo[2], tPost);
            if (lfN) panGains (v, v.pan0 + r.lfo[3].d * LT.value (r.lfo[3], tPost));
            if (v.killAt >= 0 && s >= v.killAt) { v.killGain += (0.f - v.killGain) * v.killCoef; g *= v.killGain; }
            l *= g; rr *= g;
            if (! v.stereo) { L[i] += l * v.gl; R[i] += l * v.gr; }
            else            { L[i] += l * v.gl + rr * v.xl; R[i] += rr * v.gr + l * v.xr; }
        }
    }

    //==========================================================================
    struct Worker final : public juce::Thread
    {
        Worker (NativeEngine& e, int i) : Thread ("facet-dsp-" + juce::String (i)), eng (e)
        {
            // realtime priority where the system allows it, else the highest normal priority
            // 0.33.0 with an audio block's own timing (it was "any time within 10 ms", longer than a block's deadline leaves)
            if (! startRealtimeThread (juce::Thread::RealtimeOptions{}.withPriority (8).withPeriodMs (5.8).withProcessingTimeMs (1.5).withMaximumProcessingTimeMs (3.0)))
                startThread (juce::Thread::Priority::highest);
        }
        void quit() { signalThreadShouldExit(); wake.signal(); stopThread (2000); }
        void run() override
        {
            const juce::ScopedNoDenormals noDenormals;
            while (! threadShouldExit())
            {
                wake.wait (100);
                if (threadShouldExit()) break;
                const int gen = eng.jobGen.load (std::memory_order_acquire);
                if (gen == seen) continue;
                seen = gen;
                for (;;)
                {
                    const int k = eng.claimJob();
                    if (k < 0) break;
                    eng.renderTrack (eng.jobList[k]); eng.jobsDone.fetch_add (1, std::memory_order_acq_rel);
                }
            }
        }
        NativeEngine& eng;
        juce::WaitableEvent wake;
        int seen = 0;
    };

    juce::AudioDeviceManager device;
    bool running = false;
    std::atomic<double> sr { 48000.0 }, latMs { 0.0 }, clockOff { 0.0 };
    std::atomic<float> mGain { .8f };
    RecTake rec;
    juce::var xyVar[6]; std::function<const SampleBuf* (int)> xyBuf;
    DeckBox decks; ShotBox shots;   // v0.30.0
    PlateBox plate; ClickBox clicks;   // v0.31.0
    BackRing back; std::atomic<juce::int64> tapNow { 0 }; std::atomic<bool> wantPk { false };   // v0.32.0
    std::vector<float> cueB[2]; std::atomic<float> cueT[3] { 1.f, 0.f, .8f }; float cueN[3] { 1, 0, .8f };
public:
    CueOut cue;
private:
    XyBus xy[2];   // v0.29.0 XY FX: [0] SEND return, [1] FORGE bus
    MasterBus mbus; juce::SpinLock mLock; MasterDesc mNext; std::atomic<bool> mDirty { false }, mHave { false };
    juce::var mVar; std::function<const SampleBuf* (int)> mBuf;
    double clkBase = -1;   // smoothed app-clock time of sample 0 (removes the jitter of when the callback happens to run)
    std::atomic<bool> haveClock { false };
    std::atomic<int> nVoices { 0 }, late { 0 };
    // shared job list for the helpers
    int jobList[numTracks] {}; juce::uint32 jobStamp = 0;
    std::atomic<juce::uint64> nextJob { 0 }; std::atomic<int> jobsDone { 0 }, jobGen { 0 };
    int claimJob()
    {
        auto v = nextJob.load (std::memory_order_acquire);
        for (;;)
        {
            const int k = (int) (v & 0xffff), n = (int) ((v >> 16) & 0xffff);
            if (k >= n) return -1;
            if (nextJob.compare_exchange_weak (v, v + 1, std::memory_order_acq_rel, std::memory_order_acquire)) return k;
        }
    }
    bool useHelpers = false; double loadAvg = 0; int forceHelpers = -1;
public:
    bool helpersOn() const { return useHelpers; }
    void setForceHelpers (int m) { forceHelpers = m; useHelpers = m > 0; }   // tests: −1 automatic, 0 never, 1 always
    double renderLoad() const { return loadAvg; }
    int xruns() { return prof.over.load() + prof.gaps.load(); }   // 0.33.0 counted here: on macOS the device itself does not count them
private:
    juce::int64 sampleNow = 0;
    int maxBlock = 512, blockN = 0; double blockRate = 48000.0;
    Track tracks[numTracks];
    FxHost fx;
    std::vector<float> scratchR = std::vector<float> (4096, 0.f);
    int nWorkers = 0;
    std::vector<std::unique_ptr<Worker>> workers;

    struct Wait { juce::int64 at; Recipe r; };
    std::vector<Wait> waiting = std::vector<Wait> (4096); int nWait = 0;
    juce::AbstractFifo fifo { 4096 };
    std::vector<Recipe> ring = std::vector<Recipe> (4096);
    juce::AbstractFifo dkFifo { 256 };
    std::vector<DkHit> dkRing = std::vector<DkHit> (256);
    juce::AbstractFifo bakeFifo { 128 };
    std::vector<BakeEvent> bakeRing = std::vector<BakeEvent> (128);
    std::vector<std::unique_ptr<BakeData>> bakeOwned;
    juce::AbstractFifo cxFifo { 128 };
    std::vector<CxEvent> cxRing = std::vector<CxEvent> (128);
    std::mutex cxMx; std::vector<std::unique_ptr<CxChain>> cxOwned;
    juce::AbstractFifo duckFifo { 256 };
    std::vector<Duck> duckRing = std::vector<Duck> (256);
    juce::AbstractFifo relFifo { 256 };
    juce::AbstractFifo pmFifo { 512 };
    std::vector<PmEv> pmRing = std::vector<PmEv> (512);
    std::vector<RelEv> relRing = std::vector<RelEv> (256);
};
} // namespace facet
