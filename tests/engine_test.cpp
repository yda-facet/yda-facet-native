// Renders recipes with the native engine offline, for comparison with the browser.
// usage: FacetEngineTest <sample.f32> <channels> <sampleRate> <recipes.json> <out.f32> <seconds>
#include <JuceHeader.h>
#include "../Source/NativeEngine.h"

int main (int argc, char** argv)
{
    // --fxm <plan.json> <in.f32> <out.f32>: one board (the MASTER FX board) alone on the input, effects starting like freshly made browser nodes
    if (argc >= 5 && juce::String (argv[1]) == "--fxm")
    {
        auto js = juce::JSON::parse (juce::File (argv[2]));
        const double rate = 48000; const int B = 128;
        facet::FxHost::browserStart = true;
        facet::FxHost fx; fx.prepare (rate, B);
        // {plan, buffers, free}: rooms come from buffers; "free" drops those samples right after the plan is built (like facetNatFree)
        std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
        if (auto* bl = js["buffers"].getArray())
            for (auto& b : *bl)
            {
                juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb);
                const int ch = b["ch"], len = b["len"];
                auto sb = std::make_unique<facet::SampleBuf>(); sb->sampleRate = b["sr"]; sb->data.setSize (ch, len);
                for (int c = 0; c < ch; ++c) sb->data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
                bufs[(int) b["id"]] = std::move (sb);
            }
        if (auto* cs = js["curves"].getDynamicObject())
            for (auto& pr : cs->getProperties()) { std::vector<float> d; for (auto& x : *pr.value.getArray()) d.push_back ((float) (double) x); fx.setCurve (pr.name.toString(), std::move (d)); }
        fx.setPlan (js.hasProperty ("plan") ? js["plan"] : js, [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
        if (auto* fr = js["free"].getArray()) for (auto& x : *fr) bufs.erase ((int) x);
        juce::MemoryBlock in; juce::File (argv[3]).loadFileAsData (in);
        const float* x = static_cast<const float*> (in.getData()); const int N = (int) (in.getSize() / 8);
        std::vector<float> L ((size_t) B), R ((size_t) B), dl ((size_t) B), dr ((size_t) B); juce::MemoryOutputStream mo;
        const float* none[1] = { nullptr }; int nb[1] = { -1 };
        for (int p = 0; p < N; p += B)
        {
            const int n = juce::jmin (B, N - p);
            for (int i = 0; i < n; ++i) { L[(size_t) i] = x[2 * (p + i)]; R[(size_t) i] = x[2 * (p + i) + 1]; }
            fx.render (none, none, nb, 0, dl.data(), dr.data(), n, p);
            fx.renderMaster (L.data(), R.data(), n, p);
            for (int i = 0; i < n; ++i) { mo.write (&L[(size_t) i], 4); mo.write (&R[(size_t) i], 4); }
        }
        juce::File (argv[4]).replaceWithData (mo.getData(), mo.getDataSize());
        return 0;
    }
    // --cue <seconds> <out.f32> <main rate> <cue rate> <drift ppm>: the headphone ring between two devices whose clocks differ
    if (argc >= 7 && juce::String (argv[1]) == "--cue")
    {
        const double secs = juce::String (argv[2]).getDoubleValue(), ra = juce::String (argv[4]).getDoubleValue(), rb = juce::String (argv[5]).getDoubleValue(), dr = 1 + juce::String (argv[6]).getDoubleValue() * 1e-6;
        facet::CueRing q; q.inRate.store (ra); double ta = 0, tb = .003; juce::int64 i = 0; std::vector<float> x (512), y (512), l (512), r (512); juce::MemoryOutputStream mo;
        while (tb < secs)
        {
            if (ta <= tb) { for (int k = 0; k < 256; ++k, ++i) x[(size_t) k] = y[(size_t) k] = (float) std::sin (juce::MathConstants<double>::twoPi * 440 * (double) i / ra); q.write (x.data(), y.data(), 256); ta += 256 / ra; }
            else { q.read (l.data(), r.data(), 512, rb); for (int k = 0; k < 512; ++k) { mo.write (&l[(size_t) k], 4); mo.write (&r[(size_t) k], 4); } tb += 512 / (rb * dr); }
        }
        juce::File (argv[3]).replaceWithData (mo.getData(), mo.getDataSize()); std::cout << "restarts " << q.restarts << " fill " << q.fill << std::endl; return 0;
    }
    // --plate <desc.json {buffers, plate, clicks}> <seconds> <out.f32>: the SCRATCH window and the metronome alone (0.31.0), times in ms from 0
    if (argc >= 5 && juce::String (argv[1]) == "--plate")
    {
        auto js = juce::JSON::parse (juce::File (argv[2])); facet::SampleBuf sb; const auto& b = js["buffers"][0];
        juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb); const int len = b["len"]; sb.sampleRate = b["sr"]; sb.data.setSize (2, len);
        for (int c = 0; c < 2; ++c) sb.data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
        auto engP = std::make_unique<facet::NativeEngine>(); auto P = std::make_unique<facet::PlateBox>(); facet::ClickBox C; P->prepare (48000); C.prepare (48000);
        for (auto& e : *js["plate"].getArray()) { facet::DeckCmd c; c.t = (int) e[0]; c.whenMs = (double) e[1]; c.a = (double) e[2]; c.on = (int) e[4] != 0; if (c.t == 0) c.buf = &sb; P->push (c); }
        for (auto& e : *js["clicks"].getArray()) C.push ({ (double) e[0], (int) e[1] != 0 });
        auto ts = [] (double ms) { return (juce::int64) std::llround (ms * 48.0); }; const int B = 256, N = (int) (juce::String (argv[3]).getDoubleValue() * 48000); juce::MemoryOutputStream mo;
        for (int p = 0; p < N; p += B)
        {
            float L[256] {}, R[256] {}; P->poll (ts); C.poll (p, ts); P->add (L, R, B, p); C.add (L, R, B, p);
            for (int i = 0; i < B; ++i) { mo.write (&L[i], 4); mo.write (&R[i], 4); }
        }
        juce::File (argv[4]).replaceWithData (mo.getData(), mo.getDataSize()); return 0;
    }
    // --deck <desc.json> <seconds> <out.f32>: the DJ decks (and one-shots) alone; desc.json {buffers, ev:[facetNatDeck…], xy:[facetNatXy…]}, times in ms from 0
    if (argc >= 5 && juce::String (argv[1]) == "--deck")
    {
        auto js = juce::JSON::parse (juce::File (argv[2]));
        std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
        for (auto& b : *js["buffers"].getArray())
        {
            juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb); const int ch = b["ch"], len = b["len"];
            auto sb = std::make_unique<facet::SampleBuf>(); sb->sampleRate = b["sr"]; sb->data.setSize (ch, len);
            for (int c = 0; c < ch; ++c) sb->data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
            bufs[(int) b["id"]] = std::move (sb);
        }
        auto gb = [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); };
        const double rate = 48000; const int B = (int) js.getProperty ("block", 256); const double delay = js.getProperty ("arrive", 0.0);   // arrive: ms a message reaches the app after its moment
        facet::FxHost fx; fx.prepare (rate, B); auto box = std::make_unique<facet::DeckBox>(); box->prepare (rate, B);
        auto* ev = js["ev"].getArray(); int ei = 0; const int N = (int) (juce::String (argv[3]).getDoubleValue() * rate);
        std::vector<float> L ((size_t) B), R ((size_t) B); juce::MemoryOutputStream mo;
        for (int p = 0; p < N; p += B)
        {
            while (ev != nullptr && ei < ev->size() && ((double) (*ev)[ei]["at"] + delay) * 48 < p + (delay > 0 ? 0 : B)) facet::NativeEngine::deckMsg (*box, (*ev)[ei++], gb);
            box->poll ([] (double ms) { return (juce::int64) std::llround (ms * 48.0); });
            std::fill (L.begin(), L.end(), 0.f); std::fill (R.begin(), R.end(), 0.f);
            box->render (L.data(), R.data(), B, p);
            for (int i = 0; i < B; ++i) { mo.write (&L[(size_t) i], 4); mo.write (&R[(size_t) i], 4); }
        }
        juce::File (argv[4]).replaceWithData (mo.getData(), mo.getDataSize());
        return 0;
    }
    // --xy <desc.json> <in.f32 stereo interleaved> <out.f32>: one XY bus alone (app 0.29.0); desc.json {buffers, ev:[{at: sample, d: facetNatXy}]}
    //   out = dry + effects (like the SEND return's bus)
    if (argc >= 5 && juce::String (argv[1]) == "--xy")
    {
        auto js = juce::JSON::parse (juce::File (argv[2]));
        std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
        if (auto* bl = js["buffers"].getArray())
            for (auto& b : *bl)
            {
                juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb);
                const int ch = b["ch"], len = b["len"];
                auto sb = std::make_unique<facet::SampleBuf>(); sb->sampleRate = b["sr"]; sb->data.setSize (ch, len);
                for (int c = 0; c < ch; ++c) sb->data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
                bufs[(int) b["id"]] = std::move (sb);
            }
        auto gb = [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); };
        const double rate = 48000; const int B = 128;
        facet::FxHost fx; fx.prepare (rate, B);
        auto xb = std::make_unique<facet::XyBus>(); xb->prepare (rate, B);
        struct Ev { juce::int64 at; facet::XyBusDesc d; };
        std::vector<Ev> evs;
        if (auto* el = js["ev"].getArray()) for (auto& e : *el) evs.push_back ({ (juce::int64) (double) e["at"], facet::NativeEngine::parseXy (e["d"], fx, gb) });
        juce::MemoryBlock in; juce::File (argv[3]).loadFileAsData (in);
        const float* x = static_cast<const float*> (in.getData()); const int N = (int) (in.getSize() / 8);
        std::vector<float> L ((size_t) B), R ((size_t) B), wl ((size_t) B), wr ((size_t) B); juce::MemoryOutputStream mo; size_t ei = 0;
        for (int p = 0; p < N; p += B)
        {
            const int n = juce::jmin (B, N - p);
            if (ei < evs.size() && evs[ei].at < p + n) { for (int k = 0; k < evs[ei].d.nU; ++k) evs[ei].d.u[k].unit = xb->unitFor (evs[ei].d.u[k].key, evs[ei].d.u[k].type); xb->pend = evs[ei].d; xb->havePend = true; xb->pendAt = evs[ei].at; ++ei; }   // tests keep events a block apart
            for (int i = 0; i < n; ++i) { L[(size_t) i] = x[2 * (p + i)]; R[(size_t) i] = x[2 * (p + i) + 1]; }
            if (xb->process (L.data(), R.data(), wl.data(), wr.data(), n, p)) for (int i = 0; i < n; ++i) { L[(size_t) i] += wl[(size_t) i]; R[(size_t) i] += wr[(size_t) i]; }
            for (int i = 0; i < n; ++i) { mo.write (&L[(size_t) i], 4); mo.write (&R[(size_t) i], 4); }
        }
        juce::File (argv[4]).replaceWithData (mo.getData(), mo.getDataSize());
        return 0;
    }
    // --master <desc.json> <in.f32 stereo interleaved> <out.f32>: the master path alone (app 0.19.0); desc.json {buffers, master, fx}
    if (argc >= 5 && juce::String (argv[1]) == "--master")
    {
        auto js = juce::JSON::parse (juce::File (argv[2]));
        std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
        if (auto* bl = js["buffers"].getArray())
            for (auto& b : *bl)
            {
                juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb);
                const int ch = b["ch"], len = b["len"];
                auto sb = std::make_unique<facet::SampleBuf>(); sb->sampleRate = b["sr"]; sb->data.setSize (ch, len);
                for (int c = 0; c < ch; ++c) sb->data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
                bufs[(int) b["id"]] = std::move (sb);
            }
        auto gb = [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); };
        const double rate = 48000; const int B = 128;
        facet::FxHost fx; fx.prepare (rate, B);
        if (js.hasProperty ("fx")) fx.setPlan (js["fx"], gb);
        auto mb = std::make_unique<facet::MasterBus>(); mb->prepare (rate, B);
        mb->T = facet::MasterBus::parse (js["master"], fx, gb);
        juce::MemoryBlock in; juce::File (argv[3]).loadFileAsData (in);
        const float* x = static_cast<const float*> (in.getData()); const int N = (int) (in.getSize() / 8);
        std::vector<float> L ((size_t) B), R ((size_t) B); juce::MemoryOutputStream mo;
        const float* none[1] = { nullptr }; int nb[1] = { -1 };
        std::vector<float> dl ((size_t) B), dr ((size_t) B);
        for (int p = 0; p < N; p += B)
        {
            const int n = juce::jmin (B, N - p);
            for (int i = 0; i < n; ++i) { L[(size_t) i] = x[2 * (p + i)]; R[(size_t) i] = x[2 * (p + i) + 1]; }
            std::fill_n (dl.data(), n, 0.f); std::fill_n (dr.data(), n, 0.f);
            fx.render (none, none, nb, 0, dl.data(), dr.data(), n, p);   // takes the plan
            mb->process (L.data(), R.data(), n, fx, p);
            for (int i = 0; i < n; ++i) { mo.write (&L[(size_t) i], 4); mo.write (&R[(size_t) i], 4); }
        }
        juce::File (argv[4]).replaceWithData (mo.getData(), mo.getDataSize());
        return 0;
    }
    // --song <song.json> <out.f32> <seconds>: buffers + raw recipe arrays exactly as the screen sends them (the app's field order)
    if (argc >= 5 && juce::String (argv[1]) == "--song")
    {
        auto js = juce::JSON::parse (juce::File (argv[2]));
        std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
        std::vector<std::unique_ptr<facet::CustomWave>> cws;
        auto waveFor = [&cws] (const std::vector<float>& re, const std::vector<float>& im) { cws.push_back (std::make_unique<facet::CustomWave> (re, im)); return (const facet::CustomWave*) cws.back().get(); };
        for (auto& b : *js["buffers"].getArray())
        {
            juce::MemoryBlock mb; juce::File (b["file"].toString()).loadFileAsData (mb);
            const int ch = b["ch"], len = b["len"];
            auto sb = std::make_unique<facet::SampleBuf>(); sb->sampleRate = b["sr"]; sb->data.setSize (ch, len);
            for (int c = 0; c < ch; ++c) sb->data.copyFrom (c, 0, static_cast<const float*> (mb.getData()) + (size_t) c * (size_t) len, len);
            bufs[(int) b["id"]] = std::move (sb);
        }
        auto engP = std::make_unique<facet::NativeEngine>(); auto& eng = *engP;
        if (auto h = juce::SystemStats::getEnvironmentVariable ("FACET_HELPERS", {}); h.isNotEmpty()) eng.setForceHelpers (h.getIntValue());
        for (auto& t : *js["tracks"].getArray())
            eng.setTrack ((int) t[0], (float) (double) t[1], (float) (double) t[2],
                          t.size() >= 5 ? (float) (double) t[3] : 0.f, t.size() >= 5 ? (int) t[4] : -1);
        if (auto* st = js["strips"].getArray())
            for (auto& v : *st) { facet::StripSet ss; ss.lo = (float) (double) v["lo"]; ss.hi = (float) (double) v["hi"]; ss.ring = (float) (double) v["ring"]; ss.rhz = (float) (double) v["rhz"]; eng.setStrip ((int) v["i"], ss, (bool) v["on"]); }
        if (js.hasProperty ("sh")) { std::vector<float> v; for (auto& x : *js["sh"]["v"].getArray()) v.push_back ((float) (double) x); facet::NativeEngine::setSh ((int) js["sh"]["n"], (int) js["sh"]["st"], v); }
        if (auto* cx = js["cx"].getArray())
            for (auto& v : *cx) eng.pushCx ((int) v["i"], (double) v["w"], v);
        if (auto* bk = js["bakes"].getArray())
            for (auto& v : *bk) eng.setBake ((int) v["i"], true, (double) v["w"], (double) v["len"]);
        {
            auto gb = [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); };
            if (js["master"].isObject()) eng.setMasterDesc (js["master"], gb);
            if (auto* a = js["decks"].getArray()) for (auto& x : *a) eng.deckVar (x, gb);
            if (auto* a = js["shots"].getArray()) for (auto& x : *a) eng.shotVar (x, gb);
            if (js["plate"].isObject()) eng.plateVar (js["plate"], gb);
            if (js["clicks"].isObject()) eng.clickVar (js["clicks"]);
        }
        std::vector<int> tk; if (auto* a = js["taps"].getArray()) { for (auto& x : *a) tk.push_back ((int) x); eng.setTaps (tk, true); }
        if (auto* a = js["xys"].getArray()) for (auto& x : *a) eng.setXy (x, [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
        if (js.hasProperty ("fx")) eng.setFx (js["fx"], [&bufs] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
        if (auto* eqs = js["eq"].getArray())
            for (auto& q : *eqs)
            {
                facet::InsertEq e;
                for (auto& x : *q["b"].getArray()) { e.type[e.n] = (int) x[0]; e.f[e.n] = (float) (double) x[1]; e.q[e.n] = (float) (double) x[2]; e.g[e.n] = (float) (double) x[3]; ++e.n; }
                e.out = (float) (double) q["out"];
                if (auto* d = q["dk"].getArray(); d != nullptr && d->size() >= 2) { e.dk = true; e.dkF = (float) (double) (*d)[0]; e.dkQ = (float) (double) (*d)[1]; }
                if (auto* c = q["cmp"].getArray(); c != nullptr && c->size() >= 5) { e.cmp = true; e.cth = (float) (double) (*c)[0]; e.cra = (float) (double) (*c)[1]; e.cat = (float) (double) (*c)[2]; e.cre = (float) (double) (*c)[3]; e.cmk = (float) (double) (*c)[4]; }
                eng.setEq ((int) q["i"], e);
            }
        if (auto* dk = js["ducks"].getArray())
            for (auto& d : *dk) eng.pushDuck ({ (int) d[0], (double) d[1], (float) (double) d[2] });
        if (auto* dks = js["dks"].getArray())
            for (auto& d : *dks) eng.pushDk ({ (int) d[0], (double) d[1], (float) (double) d[2], (float) (double) d[3] });
        if (auto* pm = js["pm"].getArray())
            for (auto& d : *pm) eng.pushPm ({ (int) d[0], (double) d[1], (float) (double) d[2], (float) (double) d[3], (float) (double) d[4], (float) (double) d[5], (float) (double) d[6], (float) (double) d[7] });
        if (auto* rl = js["rel"].getArray())
            for (auto& d : *rl) eng.pushRelease ({ (int) d[0], (double) d[1], (int) d[2] });
        for (auto& e : *js["voices"].getArray())
        {
            auto* a = e.getArray(); auto F = [a] (int k) { return (double) (*a)[k]; };
            facet::Recipe r; r.track = (int) F (0); r.whenMs = F (1); r.buf = bufs[(int) F (2)].get();
            r.startSec = F (3); r.endSec = F (4); r.rate = F (5); r.gain = (float) F (6); r.pan = (float) F (7); r.slv = (float) F (8);
            r.a = (float) F (9); r.d = (float) F (10); r.s = (float) F (11); r.r = (float) F (12); r.gate = F (13); r.useEnv = F (14) != 0; r.stopSec = F (15);
            r.drvK = (int) F (16); r.drvGain = (float) F (17); r.foldK = (int) F (18); r.foldGain = (float) F (19); r.crushBits = (int) F (20); r.crushGain = (float) F (21);
            r.ftype = (int) F (22); r.fq = (float) F (23); r.fc = (float) F (24); r.fStart = (float) F (25); r.fTau = (float) F (26); r.fComp = (float) F (27);
            r.vtone = (float) F (28); r.shelfDb = (float) F (29); r.chokeOld = F (30) != 0; r.chokeTau = (float) F (31); r.cap = (int) F (32);
            if (a->size() >= 41) { if (bufs.count ((int) F (33))) { r.clk = bufs[(int) F (33)].get(); r.clkRate = F (34); r.clkGain = (float) F (35); }
                                   r.kfmHz = (float) F (36); r.kfmI = (float) F (37); r.kfmTau = juce::jmax (.001f, (float) F (38)); r.dcv = (float) F (39); r.dcvT = F (40); }
            if (a->size() >= 61) for (int k = 0; k < 4; ++k) { auto& L = r.lfo[k]; const int o = 41 + k * 5; L.d = (float) F (o); L.w = (int) F (o + 1); L.kind = (int) F (o + 2); L.f = F (o + 3); L.ph = F (o + 4); }
            if (a->size() >= 64) { r.loopStart = F (61); r.loopEnd = F (62); r.fadeAt = F (63); }
            if (a->size() >= 72) { r.nOsc = juce::jlimit (0, 8, (int) F (64)); r.oscW = juce::jlimit (0, 6, (int) F (65)); r.oscG = (float) F (66); r.oscHz = F (67); r.drHz = F (68); r.drC = (float) F (69); r.subG = (float) F (70); r.sampleStop = F (71); for (int k = 0; k < r.nOsc && 73 + 2 * k < (int) a->size(); ++k) { r.oDet[k] = (float) F (72 + 2 * k); r.oPh[k] = (float) F (73 + 2 * k); } }

            {   // SYNTH 2: [fmR, fmI, fmTau, nzBuf, nzRate, nzOff, nzG, dType, dDrv, dGain, dPost, H, re × H, im × H] after the oscillators
                const int e = 72 + 2 * r.nOsc;
                if ((int) a->size() >= e + 12)
                {
                    r.oscW = juce::jlimit (0, 8, (int) F (65));
                    r.fmR = (float) F (e); r.fmI = (float) F (e + 1); r.fmTau = juce::jmax (.001f, (float) F (e + 2));
                    if (auto z = bufs.find ((int) F (e + 3)); z != bufs.end()) { r.nzBuf = z->second.get(); r.nzRate = F (e + 4); r.nzOff = F (e + 5); r.nzG = (float) F (e + 6); }
                    r.dType = (int) F (e + 7); r.dDrv = (float) F (e + 8); r.dGain = (float) F (e + 9); r.dPost = F (e + 10) != 0;
                    const int H = (int) F (e + 11);
                    if (H > 1 && (int) a->size() >= e + 12 + 2 * H)
                    {
                        std::vector<float> re ((size_t) H), im ((size_t) H);
                        for (int k = 0; k < H; ++k) { re[(size_t) k] = (float) F (e + 12 + k); im[(size_t) k] = (float) F (e + 12 + H + k); }
                        r.cw = waveFor (re, im);
                    }
                    if (r.oscW == 7 && r.cw == nullptr) r.oscW = 0;
                }
            }

            {   // PITCH: [glR0, glT, peC, peTau, peK, peT] after the synth fields
                int g = 72 + 2 * r.nOsc;
                if ((int) a->size() >= g + 12) g += 12 + 2 * (int) F (g + 11);
                if ((int) a->size() >= g + 6) { r.glR0 = (float) F (g); r.glT = F (g + 1); r.peC = (float) F (g + 2); r.peTau = juce::jmax (.001f, (float) F (g + 3)); r.peK = (float) F (g + 4); r.peT = juce::jmax (.01, F (g + 5)); }
                if ((int) a->size() >= g + 7) r.nid = (int) F (g + 6);
                if ((int) a->size() >= g + 11) { r.pm = F (g + 7) != 0; r.mdT = (int) F (g + 8); r.mdD = (float) F (g + 9); r.mdHz = (float) F (g + 10); }
                if ((int) a->size() >= g + 12) r.chkMask = (juce::uint32) F (g + 11);   // CHOKE GROUP (0.23.0)
                if ((int) a->size() >= g + 17) { r.ldMode = (int) F (g + 12); r.ldRes = (float) F (g + 13); r.ldDrive = (float) F (g + 14); r.ldDet = (float) F (g + 15); r.ldAcc = (float) F (g + 16); }   // ACID / LADDER
                if ((int) a->size() >= g + 18)   // stacked filters: n, then [type, Hz, start Hz, tau, Q, level, res, drive] each
                {
                    const int nx = juce::jlimit (0, 4, (int) F (g + 17));
                    for (int x = 0; x < nx && (int) a->size() >= g + 18 + 8 * (x + 1); ++x)
                    {
                        const int o = g + 18 + 8 * x; auto& X = r.xf[x];
                        X.type = (int) F (o); X.fc = (float) F (o + 1); X.fStart = (float) F (o + 2); X.fTau = (float) F (o + 3); X.q = (float) F (o + 4); X.comp = (float) F (o + 5); X.res = (float) F (o + 6); X.drive = (float) F (o + 7);
                        r.nXf = x + 1;
                    }
                    const int o = g + 18 + 8 * (int) F (g + 17);   // CHOP SHAPE (0.31.0): [5, start of each band in seconds]
                    if ((int) a->size() >= o + 6 && (int) F (o) == 5) { r.nBd = 5; for (int k = 0; k < 5; ++k) r.bdS[k] = F (o + 1 + k); }
                }
            }
            if (r.buf || r.nOsc > 0 || r.subG > 0 || r.nzBuf) eng.push (r);
        }
        juce::AudioBuffer<float> out; const double rate = 48000;
        // "rec": [startMs, askAtMs, stopAtMs] — LIVE REC: the start arrives at askAtMs (late, like a real message), the take goes to <out>.rec
        const bool doRec = js["rec"].isArray();
        const double rS = doRec ? (double) js["rec"][0] : 0, rA = doRec ? (double) js["rec"][1] : 0, rE = doRec ? (double) js["rec"][2] : 0;
        bool asked = false, stopped = false;
        // FACET_BENCH=1: average / worst share of a 512-sample block spent on each part; FACET_FTZ=1: tiny numbers count as zero
        const bool bench = juce::SystemStats::getEnvironmentVariable ("FACET_BENCH", {}).isNotEmpty();
        std::unique_ptr<juce::ScopedNoDenormals> ftz; if (juce::SystemStats::getEnvironmentVariable ("FACET_FTZ", {}).isNotEmpty()) ftz = std::make_unique<juce::ScopedNoDenormals>();
        eng.renderOffline (rate, bench ? 512 : 256, (int) (juce::String (argv[4]).getDoubleValue() * rate), out, [&] (int pos)
        {
            if (! doRec) return;
            const double ms = pos * 1000.0 / rate;
            if (! asked && ms >= rA) { eng.recStart (rS); asked = true; }
            if (asked && ! stopped && ms >= rE) { eng.recStop(); stopped = true; }
            eng.recTopUp();
        });
        if (bench)
        {
            static const char* nm[] { "notes", "tracks", "send", "master", "all" };
            for (int k = 0; k < 5; ++k) std::cout << nm[k] << " " << juce::roundToInt (eng.prof.avg[k].load() * 1000) / 10.0 << "/" << juce::roundToInt (eng.prof.top[k].load() * 100) << "%  ";
            std::cout << "over " << eng.prof.over.load() << " near " << eng.prof.near.load() << std::endl;
        }
        if (doRec)
        {
            juce::MemoryOutputStream ro; const auto F = eng.recFrames();
            for (juce::int64 f = 0; f < F; ++f) { const int16_t* d = eng.recBlock ((int) (f / facet::RecTake::blockFrames)) + 2 * (f % facet::RecTake::blockFrames); ro.write (d, 4); }
            juce::File (juce::String (argv[3]) + ".rec").replaceWithData (ro.getData(), ro.getDataSize());
            std::cout << "rec frames " << F << " done " << eng.recDone() << " dropped " << eng.recDropped() << std::endl;
        }
        if (! tk.empty())   // the taps at the end, and SKIP BACK against the output itself
        {
            for (int k : tk) { const auto w = eng.readTap (k); juce::File (juce::String (argv[3]) + ".tap" + juce::String (k)).replaceWithData (w.data(), w.size() * 4); }
            const auto b = eng.lastOutput(); juce::File (juce::String (argv[3]) + ".back").replaceWithData (b.data(), b.size() * 2);
            std::cout << "peaks"; for (int t = 0; t < 32; ++t) std::cout << " " << eng.takeTrackPeak (t); std::cout << std::endl;
        }
        juce::MemoryOutputStream mo;
        for (int k = 0; k < out.getNumSamples(); ++k) for (int c = 0; c < 2; ++c) { float x = out.getSample (c, k); mo.write (&x, 4); }
        juce::File (argv[3]).replaceWithData (mo.getData(), mo.getDataSize());
        std::cout << "late " << eng.lateNotes() << std::endl;
        return 0;
    }

    if (argc < 7) return 2;
    juce::File sf (argv[1]); const int ch = juce::String (argv[2]).getIntValue(); const double ssr = juce::String (argv[3]).getDoubleValue();
    juce::MemoryBlock mb; sf.loadFileAsData (mb);
    const int len = (int) (mb.getSize() / sizeof (float) / (size_t) ch);
    facet::SampleBuf buf; buf.sampleRate = ssr; buf.data.setSize (ch, len);
    auto* f = static_cast<const float*> (mb.getData());
    for (int c = 0; c < ch; ++c) for (int i = 0; i < len; ++i) buf.data.setSample (c, i, f[i * ch + c]);

    auto js = juce::JSON::parse (juce::File (argv[4]).loadFileAsString());
    auto engP = std::make_unique<facet::NativeEngine>(); auto& eng = *engP;
    const double rate = 48000;
    for (auto& v : *js["recipes"].getArray())
    {
        facet::Recipe r;
        r.track = v["track"]; r.whenMs = v["whenMs"]; r.buf = &buf;
        r.startSec = v["startSec"]; r.endSec = v.hasProperty ("endSec") ? (double) v["endSec"] : -1.0;
        r.rate = v["rate"]; r.gain = (float) (double) v["gain"]; r.pan = (float) (double) v["pan"]; r.slv = (float) (double) v["slv"];
        r.a = (float) (double) v["a"]; r.d = (float) (double) v["d"]; r.s = (float) (double) v["s"]; r.r = (float) (double) v["r"];
        r.gate = v["gate"]; r.useEnv = v["useEnv"]; r.stopSec = v["stopSec"];
        r.drvK = v["drvK"]; r.drvGain = (float) (double) v["drvGain"]; r.foldK = v["foldK"]; r.foldGain = (float) (double) v["foldGain"];
        r.crushBits = v["crushBits"]; r.crushGain = (float) (double) v["crushGain"];
        r.ftype = v["ftype"]; r.fq = (float) (double) v["fq"]; r.fc = (float) (double) v["fc"]; r.fStart = (float) (double) v["fStart"];
        r.fTau = (float) (double) v["fTau"]; r.fComp = (float) (double) v["fComp"]; r.vtone = (float) (double) v["vtone"]; r.shelfDb = (float) (double) v["shelfDb"];
        r.chokeOld = v["chokeOld"]; r.chokeTau = (float) (double) v["chokeTau"]; r.cap = v["cap"];
        if ((bool) v["clk"]) { r.clk = &buf; r.clkRate = (double) v["clkRate"]; r.clkGain = (float) (double) v["clkGain"]; }
        r.kfmHz = (float) (double) v["kfmHz"]; r.kfmI = (float) (double) v["kfmI"]; r.kfmTau = juce::jmax (.001f, (float) (double) v["kfmTau"]);
        r.dcv = (float) (double) v["dcv"]; r.dcvT = (double) v["dcvT"];
        eng.push (r);
    }
    if (auto* tr = js["tracks"].getArray()) for (auto& t : *tr) eng.setTrack (t["i"], (float) (double) t["vol"], (float) (double) t["hz"]);
    juce::AudioBuffer<float> out;
    eng.renderOffline (rate, 256, (int) (juce::String (argv[6]).getDoubleValue() * rate), out);
    juce::MemoryOutputStream mo;
    for (int i = 0; i < out.getNumSamples(); ++i) for (int c = 0; c < 2; ++c) { float x = out.getSample (c, i); mo.write (&x, 4); }
    juce::File (argv[5]).replaceWithData (mo.getData(), mo.getDataSize());
    printf ("late %d\n", eng.lateNotes());
    return 0;
}
