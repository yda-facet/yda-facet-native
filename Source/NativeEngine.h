// Yda Facet 01 — native sound engine (stage 2, step 1)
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
//   the ORGANIC high shelf, choke (mono / same drum), per-track voice cap.
// Per track: volume (smoothed), the role low-cut, kick → bass ducking.  Master: ×0.8, the glue saturation, the soft clipper.
//
// Times arrive as "the browser clock time (performance.now, ms) when this must be heard"; the app keeps the offset between
// that clock and its own, and knows its output latency, so a note lands where the screen meant it to.

#pragma once
#include <JuceHeader.h>
#include <atomic>
#include <cmath>
#include <map>
#include <cstring>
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
    // shapers
    int drvK = 0; float drvGain = 1;     // DRIVE: tanh(K x)/tanh(K), K = 1 + 2k
    int foldK = 0; float foldGain = 1;   // FOLD: sin(x g π/2), g = 1 + 0.35k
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
};

struct Duck { int track; double whenMs; float depth; };

//==============================================================================
// The browser's biquad (Web Audio spec, Audio EQ Cookbook). LP/HP take Q in dB, BP takes it as a plain number.
struct Biquad
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double x1[2] {}, x2[2] {}, y1[2] {}, y2[2] {};

    void set (int type, double f, double q, double sr, double shelfDb = 0)
    {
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

//==============================================================================
struct Voice
{
    bool active = false;
    Recipe rc;
    juce::int64 startSample = 0;  // absolute engine sample where it begins
    double pos = 0;               // read position in source samples
    double srcEnd = 0;
    juce::int64 age = 0;          // samples since start
    float env = 1;
    float killGain = 1, killCoef = 0; juce::int64 killAt = -1;
    int lat = 0;                  // the browser's 2x-oversampled shaper is heard 128 samples later; matched so timing is the same
    Biquad filt, vt, shelf;
    double fcur = 0, fCoef = 0, clkPos = 0, fmMul = 1;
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
};

struct Track
{
    static constexpr int maxVoices = 16;
    Voice voices[maxVoices];
    std::atomic<float> vol { .9f }, hz { 10.f };
    float volNow = .9f, hzNow = -1;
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
    struct DkEv { juce::int64 at; float g, r; };
    DkEv dks[8]; int nDks = 0; float dkTarget = 0, dkTau = .003f; juce::int64 dkBackAt = -1; float dkBackTau = .04f;
};

struct DkHit { int track; double whenMs; float g, r; };

//==============================================================================
class NativeEngine final : public juce::AudioIODeviceCallback
{
public:
    static constexpr int numTracks = 32;

    NativeEngine()
    {
        const int hw = (int) std::thread::hardware_concurrency();
        nWorkers = juce::jlimit (0, 3, hw - 1);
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
        device.removeAudioCallback (this);
        device.closeAudioDevice();
        running = false;
    }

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

    void pushDuck (const Duck& d)
    {
        int s1, n1, s2, n2;
        duckFifo.prepareToWrite (1, s1, n1, s2, n2);
        if (n1 + n2 < 1) return;
        duckRing[(size_t) (n1 > 0 ? s1 : s2)] = d;
        duckFifo.finishedWrite (1);
    }

    void setMaster (float g) { mGain.store (g); }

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

    void setTrack (int t, float vol, float hz)
    {
        if (t < 0 || t >= numTracks) return;
        tracks[t].vol.store (vol);
        tracks[t].hz.store (hz);
    }

    // Offline rendering for tests: pretend a device at `rate` and render `n` samples into `out` (stereo).
    void renderOffline (double rate, int blockSize, int total, juce::AudioBuffer<float>& out)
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
        for (int c = 0; c < numOut; ++c) if (outs[c]) juce::FloatVectorOperations::clear (outs[c], n);
        const double nowMs = juce::Time::getMillisecondCounterHiRes(), rate = sr.load();
        const double pred = clkBase + (double) sampleNow * 1000.0 / rate;
        if (clkBase < 0 || std::abs (nowMs - pred) > 15.0) clkBase = nowMs - (double) sampleNow * 1000.0 / rate;   // start / dropout: jump
        else clkBase += (nowMs - pred) * .01;                                                                       // else follow slowly
        renderBlock (outs, numOut, n, clkBase + (double) sampleNow * 1000.0 / rate + latMs.load());
    }

private:
    //==========================================================================
    void prepare (double rate, int blockSize, int latencySamples)
    {
        sr.store (rate);
        latMs.store (latencySamples * 1000.0 / rate);
        maxBlock = juce::jmax (blockSize, 64);
        for (auto& t : tracks) { t.out.setSize (2, maxBlock * 2); t.hzNow = -1; }
        sampleNow = 0; clkBase = -1;
    }

    // `audibleMs`: the app-clock time at which the first sample of this block will be heard
    void renderBlock (float* const* outs, int numOut, int n, double audibleMs)
    {
        const double rate = sr.load();
        if (n > maxBlock) { for (auto& t : tracks) t.out.setSize (2, n); maxBlock = n; }
        const double off = haveClock.load() ? clockOff.load() : 0.0;
        // browser ms → engine sample
        auto toSample = [&] (double whenMs) -> juce::int64
        {
            const double appMs = whenMs - off;
            return sampleNow + (juce::int64) std::llround ((appMs - audibleMs) * rate / 1000.0);
        };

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

        duckFifo.prepareToRead (duckFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& d = duckRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (d.track < 0 || d.track >= numTracks) continue;
            auto& t = tracks[d.track];
            if (t.nDucks < 8) t.ducks[t.nDucks++] = { juce::jmax (sampleNow, toSample (d.whenMs)), d.depth };
        }
        duckFifo.finishedRead (n1 + n2);

        dkFifo.prepareToRead (dkFifo.getNumReady(), s1, n1, s2, n2);
        for (int k = 0; k < n1 + n2; ++k)
        {
            const auto& d = dkRing[(size_t) (k < n1 ? s1 + k : s2 + k - n1)];
            if (d.track < 0 || d.track >= numTracks) continue;
            auto& t = tracks[d.track];
            if (t.nDks < 8) t.dks[t.nDks++] = { juce::jmax (sampleNow, toSample (d.whenMs)), d.g, d.r };
        }
        dkFifo.finishedRead (n1 + n2);

        // which tracks have work
        int busyList[numTracks]; int nb = 0;
        int voices = 0;
        for (int i = 0; i < numTracks; ++i)
        {
            auto& t = tracks[i];
            t.busy = false;
            for (auto& v : t.voices) if (v.active) { t.busy = true; ++voices; }
            if (t.busy || t.nDucks > 0 || t.duckBackAt >= 0 || t.duckNow < .999f || t.nDks > 0 || t.dkBackAt >= 0 || std::abs (t.dkGain) > .01f) busyList[nb++] = i;
        }
        nVoices.store (voices);

        // render: spread busy tracks over the workers and this thread
        blockN = n; blockRate = rate;
        // Other cores help only when one core is really busy (measured), and the audio thread never waits for a helper
        // that has not started: every track is a job anyone can take, the audio thread takes jobs too, and at the end it
        // only waits for the jobs already running on a helper.
        const auto t0 = juce::Time::getHighResolutionTicks();
        if (useHelpers && nb > 1 && nWorkers > 0)
        {
            for (int k = 0; k < nb; ++k) jobList[k] = busyList[k];
            jobCount = nb; jobsDone.store (0); nextJob.store (0, std::memory_order_release);
            jobGen.fetch_add (1, std::memory_order_release);
            for (int w = 0; w < juce::jmin (nWorkers, nb - 1); ++w) workers[(size_t) w]->wake.signal();
            for (;;)
            {
                const int k = nextJob.fetch_add (1, std::memory_order_acq_rel);
                if (k >= nb) break;
                renderTrack (jobList[k]); jobsDone.fetch_add (1, std::memory_order_acq_rel);
            }
            while (jobsDone.load (std::memory_order_acquire) < nb) std::this_thread::yield();
            jobCount = 0;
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

        // sum → master
        float* L = numOut > 0 ? outs[0] : nullptr;
        float* R = numOut > 1 ? outs[1] : nullptr;
        if (L == nullptr) { sampleNow += n; return; }
        for (int k = 0; k < nb; ++k)
        {
            auto& t = tracks[busyList[k]];
            juce::FloatVectorOperations::add (L, t.out.getReadPointer (0), n);
            if (R) juce::FloatVectorOperations::add (R, t.out.getReadPointer (1), n);
        }
        const float mg = mGain.load() / .8f;   // the screen's sample level (0.8 by default) — master() has the 0.8 in it
        for (int i = 0; i < n; ++i)
        {
            L[i] = master (L[i] * mg);
            if (R) R[i] = master (R[i] * mg);
        }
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
        if (r.track < 0 || r.track >= numTracks || r.buf == nullptr) return;
        auto& t = tracks[r.track];
        // choke: the previous note of this track fades out quickly when this one starts
        if (r.chokeOld)
            for (auto& v : t.voices)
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
        v.active = true; v.rc = r;
        v.lat = (r.drvK > 0 || r.foldK > 0) ? 128 : 0;
        v.startSample = at + v.lat;
        const auto& b = *r.buf;
        const double len = b.data.getNumSamples();
        v.pos = juce::jlimit (0.0, len * .98, r.startSec * b.sampleRate);
        v.srcEnd = r.endSec >= 0 ? juce::jmin (len, r.endSec * b.sampleRate) : len;
        v.stereo = b.data.getNumChannels() > 1;
        // StereoPanner (Web Audio spec)
        const double p = juce::jlimit (-1.0, 1.0, (double) r.pan);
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
        if (r.ftype)
        {
            v.fcur = r.fStart > 0 ? r.fStart : r.fc;
            v.fCoef = 1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.fTau) * rate));
            v.filt.set (r.ftype, v.fcur, r.fq, rate);
        }
        if (r.vtone > 0) v.vt.set (1, r.vtone, .5, rate);
        if (r.shelfDb != 0) v.shelf.set (4, 3500, 0, rate, r.shelfDb);
        v.env = (r.useEnv && r.a > 0) ? 0.f : 1.f;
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

        for (auto& v : t.voices) if (v.active) renderVoice (v, L, R, n, rate);

        // strip: volume (smoothed like setTargetAtTime 15 ms) → role low-cut → kick duck
        const float volT = t.vol.load(), hz = t.hz.load();
        if (std::abs (hz - t.hzNow) > .01f) { t.hzNow = hz; t.hp.set (2, hz, .6, rate); }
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
        insert (t, L, R, n, rate);

        // forget duck events that are done
        int keep = 0;
        for (int k = 0; k < t.nDucks; ++k) if (t.ducks[k].at >= sampleNow + n) t.ducks[keep++] = t.ducks[k];
        t.nDucks = keep;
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
                t.eqOn = t.eqT.n > 0 || t.eqT.dk || std::abs (t.eqT.out - 1.f) > 1.0e-4f;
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
    }

    static inline float shape (const Recipe& r, float x)
    {
        if (r.drvK > 0)  { const float K = (float) (1 + r.drvK * 2); x = std::tanh (K * juce::jlimit (-1.f, 1.f, x)) / std::tanh (K) * r.drvGain; }
        if (r.foldK > 0) { const float g = 1.f + r.foldK * .35f; x = std::sin (juce::jlimit (-1.f, 1.f, x) * g * juce::MathConstants<float>::halfPi) * r.foldGain; }
        if (r.crushBits > 0)
        {
            const float Lq = std::pow (2.f, (float) (r.crushBits - 1));
            x = juce::jlimit (-1.f, 1.f, (std::floor (juce::jlimit (-1.f, 1.f, x) * Lq) + .5f) / Lq) * r.crushGain;
        }
        return x;
    }

    void renderVoice (Voice& v, float* L, float* R, int n, double rate)
    {
        const auto& r = v.rc;
        const auto& b = *r.buf;
        const float* s0 = b.data.getReadPointer (0);
        const float* s1 = b.data.getReadPointer (v.stereo ? 1 : 0);
        const double step = r.rate * b.sampleRate / rate;
        const int last = b.data.getNumSamples() - 1;
        const double aS = r.a * rate;
        const float dCoef = (float) (1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.d / 3) * rate)));
        const float rCoef = (float) (1.0 - std::exp (-1.0 / (juce::jmax (.005f, r.r / 3) * rate)));
        const juce::int64 relAt = r.gate > 0 ? (juce::int64) (juce::jmax (r.gate, (double) r.a + .005) * rate) : -1;
        const juce::int64 stopAt = r.stopSec >= 0 ? (juce::int64) (r.stopSec * rate) : -1;

        for (int i = 0; i < n; ++i)
        {
            const juce::int64 s = sampleNow + i;
            if (s < v.startSample) continue;
            const juce::int64 age = s - v.startSample;
            if (v.pos >= v.srcEnd - 1 || (stopAt >= 0 && age >= stopAt) || (v.killAt >= 0 && v.killGain < 1.0e-4f)) { v.active = false; return; }

            // read (linear interpolation)
            const int ip = (int) v.pos; const float fr = (float) (v.pos - ip);
            const int i2 = juce::jmin (ip + 1, last);
            float l = (s0[ip] + (s0[i2] - s0[ip]) * fr) * r.slv;
            float rr = (s1[ip] + (s1[i2] - s1[ip]) * fr) * r.slv;
            if (r.kfmI > 0 && ((s & 127) == 0 || age == 0))   // the browser's 128-sample grid; a note starting mid-block keeps the old value
            {
                const double t = (double) (age == 0 ? 0 : age) / rate;
                const double I = t >= .8 ? 0.0 : t < .002 ? r.kfmI : r.kfmI * std::exp (-(t - .002) / r.kfmTau);
                v.fmMul = std::exp2 (I * std::sin (juce::MathConstants<double>::twoPi * r.kfmHz * t) / 1200.0);
            }
            v.pos += step * v.fmMul;
            // CLICK (mono, joins before the envelope like in the browser)
            if (r.clk != nullptr)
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

            // amp envelope (browser automation shapes)
            if (r.useEnv)
            {
                if (relAt >= 0 && age >= relAt) v.env += (0.f - v.env) * rCoef;
                else if (r.a > 0 && age < aS) v.env = (float) (age / aS);
                else v.env += (r.s - v.env) * dCoef;
            }
            l *= v.env; rr *= v.env;

            // shapers → filter → velocity tone → organic shelf
            if (r.drvK || r.foldK || r.crushBits) { l = shape (r, l); rr = shape (r, rr); }
            if (r.ftype)
            {
                if (r.fStart > 0 && age + v.lat >= (juce::int64) (.002 * rate) && (age & 7) == 0)
                {
                    v.fcur += (r.fc - v.fcur) * (1.0 - std::pow (1.0 - v.fCoef, 8.0));
                    v.filt.set (r.ftype, v.fcur, r.fq, rate);
                }
                l = v.filt.run (0, l) * r.fComp; rr = v.filt.run (1, rr) * r.fComp;
            }
            if (r.vtone > 0) { l = v.vt.run (0, l); rr = v.vt.run (1, rr); }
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
            if (! startRealtimeThread (juce::Thread::RealtimeOptions{}.withPriority (8)))
                startThread (juce::Thread::Priority::highest);
        }
        void quit() { signalThreadShouldExit(); wake.signal(); stopThread (2000); }
        void run() override
        {
            while (! threadShouldExit())
            {
                wake.wait (100);
                if (threadShouldExit()) break;
                const int gen = eng.jobGen.load (std::memory_order_acquire);
                if (gen == seen) continue;
                seen = gen;
                for (;;)
                {
                    const int n = eng.jobCount;
                    const int k = eng.nextJob.fetch_add (1, std::memory_order_acq_rel);
                    if (k >= n) break;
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
    double clkBase = -1;   // smoothed app-clock time of sample 0 (removes the jitter of when the callback happens to run)
    std::atomic<bool> haveClock { false };
    std::atomic<int> nVoices { 0 }, late { 0 };
    // shared job list for the helpers
    int jobList[numTracks] {}; int jobCount = 0;
    std::atomic<int> nextJob { 1 << 20 }, jobsDone { 0 }, jobGen { 0 };
    bool useHelpers = false; double loadAvg = 0; int forceHelpers = -1;
public:
    bool helpersOn() const { return useHelpers; }
    void setForceHelpers (int m) { forceHelpers = m; useHelpers = m > 0; }   // tests: −1 automatic, 0 never, 1 always
    double renderLoad() const { return loadAvg; }
    int xruns() { if (auto* d = device.getCurrentAudioDevice()) return d->getXRunCount(); return -1; }
private:
    juce::int64 sampleNow = 0;
    int maxBlock = 512, blockN = 0; double blockRate = 48000.0;
    Track tracks[numTracks];
    int nWorkers = 0;
    std::vector<std::unique_ptr<Worker>> workers;

    struct Wait { juce::int64 at; Recipe r; };
    std::vector<Wait> waiting = std::vector<Wait> (4096); int nWait = 0;
    juce::AbstractFifo fifo { 4096 };
    std::vector<Recipe> ring = std::vector<Recipe> (4096);
    juce::AbstractFifo dkFifo { 256 };
    std::vector<DkHit> dkRing = std::vector<DkHit> (256);
    juce::AbstractFifo duckFifo { 256 };
    std::vector<Duck> duckRing = std::vector<Duck> (256);
};
} // namespace facet
