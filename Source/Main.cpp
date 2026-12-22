// Yda Facet 01 — native shell
// The app window holds the Web screen (facet.html) in the system web view.
// 0.1.0  window + Web screen + native Save dialog for exports
// 0.2.0  the Web screen updates itself from the YDA site (no rebuild needed)
// 0.3.0  MIDI (Web MIDI for the screen, through the Mac's MIDI), alert / confirm / prompt as Mac dialogs,
//        new app versions are fetched from GitHub into the "native" folder and announced with the same bar,
//        app icon, and recovery: the song is copied to disk every 30 s; after an unexpected end the app offers it back
// 0.4.0  native sound engine (test switch on the screen: ⚙ → "Play with the app's sound"): notes the engine can play are
//        sent as finished recipes and played on the Mac's output, tracks spread over several cores; the rest stays in the screen
// 0.5.0  the app sound also plays a track's insert EQ and its frequency ducker
// 0.5.1  fewer dropouts: helper cores only when one core is really busy, and the audio thread never waits for a helper that has not started
// 0.6.0  the SEND FX board in the app (DELAY, REVERB with the screen's own room, FILTER), so tracks with FX SEND can play here too
// 0.7.0  the track strip in the app: LOW / HIGH, RING and CHAOS (METAL, NATURE, AMBIENT, with WILD re-rolls and ring-outs)
// 0.8.0  the insert compressor in the app (the browser's dynamics compressor kernel, 6 ms look-ahead, knee 6 dB)
// 0.9.0  loop bake: a track left alone records two takes of its loop and plays them instead of computing (fader, EQ, comp, SEND stay live)
// 0.10.0 the four LFOs (PITCH, CUTOFF, AMP, PAN — waves, PHASE, FREE, S&H) play in the app
// 0.11.0 CHAOS SHRED and WARP in the app (the browser's 2x oversampled shaper and band-limited oscillators, measured); the screen can rest
// 0.33.0 long rooms are computed in small pieces (no more spike every 0.09 s), the hand-over between cores can no longer lose a job,
//        tiny numbers count as zero, and the screen gets the engine's real load and dropouts (facetNatStat pa / pt / over / gaps; facetSaved)
// 0.32.0 DRIVE / FOLD run through the browser's 2x oversampled shapers (they were rough on bright sounds); the screen can look at and capture
//        the app's sound: spectra, scopes, track meters, the visuals (facetNatTap) and LAB's SKIP BACK (facetNatBack) (engine 29)
// 0.31.0 the last sounds of the screen: a swapped / JAM sound with a strip of its own (its own lane, 128 tracks), CHOP SHAPE with drive, ACID
//        or a synth (5 bands inside one note), the metronome, the SCRATCH window, and the DJ headphone cue on a second output (engine 28)
// 0.30.0 the DJ decks play in the app (facetNatDeck), EVOLVE's one-shots / tape stop / backspin too (facetNatShot), and a SEND cable
//        back into the strip (engine 27)
// 0.29.0 XY FX in the app: the XY pads' effects (ECHO, REVERB, LPF, HPF, FLANGER, CRUSH, GATE) on the SEND return and the FORGE bus,
//        so JAM's XY and a moved XY pad no longer send every track back to the screen; SEND boards up to 32 slots / 8 outs (engine 26)
// 0.28.0 FX-lock notes in the app: track i + 32 is track i's lane (all into the SEND board, its own insert / strip); 64 tracks; the EQ
//        band solo is a band-pass the screen adds to the insert EQ (engine 25)
// 0.27.0 one output for everything: the app's sound follows the Mac's sound output (Bluetooth headphones connecting, etc.) or the
//        device picked on the screen (facetNatOut), so the app and the screen never play from two places (engine 24)
// 0.26.0 CHOP SHAPE in the app: a shaped slice comes as 5 voices (one per band, each from its own point on the cut); a CHOKE GROUP
//        cut stops all voices of the last note (engine 23)
// 0.25.0 a DRIVE / FOLD turned up less than one step plays in the app too (the screen's gentlest curve, sent as −1) (engine 22)
// 0.24.0 coloured cables on SEND / MASTER FX in the app (each is a small circuit of its own, up to 16 slots a board) and the app never
//        lets macOS or the web view slow it down when its window is behind others (late notes, the screen's clock catching up) (engine 21)
// 0.23.0 the circuit models (TUBE AMP, 不死鳥ブルース, Poko-chin) in the app: the screen describes its node graph (engine 20)
// 0.22.0 SEND / MASTER FX LPF / HPF / BPF, TREMOLO and COMP in the app (engine 19)
// 0.21.0 SEND / MASTER FX GRAIN and FLANGER in the app; the screen frees REVERB rooms it no longer uses (facetNatFree) (engine 18)
// 0.20.0 LIVE REC: the app records its own master while the screen's ● REC runs and hands the take back, lined up to the sample (engine 17)
// 0.19.0 the master path in the app (SMP EQ, master EQ / filter, MASTER FX, bus comp, GLUE, isolator, master comp + clipper) and its meter (engine 16)
// 0.18.0 the XY PAD (pitch / mod wheels: BEND, VIB, FILTER, TREM) and recorded step MOD in the app (engine 15)
// 0.17.0 KEY notes in the app: held notes are released by the key-up (facetNatRel) (engine 14)
// 0.16.0 GLIDE and PITCH ENV in the app (engine 13)
// 0.15.0 SYNTH 2 in the app: SUPER, NOISE, FM, DIRT (wave + shaper), RANDOM and USER (engine 12)
// 0.14.0 SYNTH in the app: sine / triangle / square / saw oscillators (unison, drift) and SUB (engine 11)
// 0.13.0 CHOP, reverse and LOOP notes in the app (engine 10)
// 0.12.0 SEND FX DRIVE, CRUSH and SPRING in the app; the SEND return's safety curve is now the browser's real 2x oversampled one

#include <JuceHeader.h>
#include "NativeEngine.h"

#if JUCE_MAC
bool facetInstallJsDialogs (void* peerView, bool autoOK);   // Source/MacBits.mm
const char* facetKeepAwake (void* peerView);                  // Source/MacBits.mm (0.24.0)
#endif

namespace facet
{
//==============================================================================
// Where things live
static juce::File bundledPage()   // the copy inside the .app (macOS) or next to the program (elsewhere)
{
    auto exe = juce::File::getSpecialLocation (juce::File::currentExecutableFile);
   #if JUCE_MAC
    auto f = exe.getParentDirectory().getParentDirectory().getChildFile ("Resources/facet.html");
    if (f.existsAsFile()) return f;
   #endif
    return exe.getParentDirectory().getChildFile ("facet.html");
}

static juce::File supportDir()
{
   #if JUCE_MAC
    auto d = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)   // ~/Library on macOS
               .getChildFile ("Application Support/Yda Facet");
   #else
    auto d = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Yda Facet");
   #endif
    d.createDirectory();
    return d;
}

// The page is always opened from this one place, so saved songs and settings (browser storage) stay put across updates.
static juce::File livePage() { return supportDir().getChildFile ("web/facet.html"); }

//==============================================================================
// Versions: "2.77.0" style, compared number by number
static juce::String pageVersion (const juce::String& html)
{
    // <meta name="facet-version" content="2.77.0"> (written by the build and by the updater); older files: APP_VER='2.77.0'
    auto m = html.indexOf ("name=\"facet-version\" content=\"");
    if (m >= 0 && m < 4000) return html.substring (m + 30, html.indexOfChar (m + 30, '"')).trim();
    auto i = html.indexOf ("APP_VER='");
    if (i < 0) return {};
    return html.substring (i + 9, html.indexOfChar (i + 9, '\'')).trim();
}

static int compareVersions (const juce::String& a, const juce::String& b)
{
    juce::StringArray x, y;
    x.addTokens (a, ".", {});
    y.addTokens (b, ".", {});
    for (int i = 0; i < juce::jmax (x.size(), y.size()); ++i)
    {
        auto p = x[i].getIntValue(), q = y[i].getIntValue();
        if (p != q) return p < q ? -1 : 1;
    }
    return 0;
}

static bool writeAtomically (const juce::File& f, const juce::String& text)
{
    f.getParentDirectory().createDirectory();
    juce::TemporaryFile tmp (f);
    if (! tmp.getFile().replaceWithText (text, false, false, "\n")) return false;
    return tmp.overwriteTargetFileWithTemporary();
}

// Make sure livePage() holds the newest of: what came with the app, what was downloaded before.
static juce::String preparePage()
{
    auto live = livePage();
    auto liveVer = live.existsAsFile() ? pageVersion (live.loadFileAsString()) : juce::String();
    auto bundled = bundledPage();
    if (bundled.existsAsFile())
    {
        auto b = bundled.loadFileAsString();
        auto bVer = pageVersion (b);
        if (liveVer.isEmpty() || compareVersions (liveVer, bVer) < 0)
            if (writeAtomically (live, b)) liveVer = bVer;
    }
    return liveVer;
}

//==============================================================================
// App update (0.3.0): GitHub builds the app every time something changes (Releases → latest).
// When a newer app is out, it is downloaded into the "native" folder (Desktop/Yda facet/native, else Downloads)
// and the screen shows a bar with a button that opens that folder.
static const char* releasesApi   = "https://api.github.com/repos/yda-facet/yda-facet-native/releases/latest";
static const char* trustedAssets = "https://github.com/yda-facet/yda-facet-native/releases/download/";

static juce::File nativeFolder()
{
    auto d = juce::File::getSpecialLocation (juce::File::userDesktopDirectory).getChildFile ("Yda facet/native");
    if (d.isDirectory()) return d;
    return juce::File::getSpecialLocation (juce::File::userHomeDirectory).getChildFile ("Downloads");
}

//==============================================================================
// Update check. The YDA page carries a <script src> to the Web screen on the store's file CDN:
//   https://cdn.shopify.com/s/files/1/0691/7098/7296/files/yda-facet-01-2.77.0.js?v=…
// That file is   (function(){var h="<html>…";document.write(h)})()   — the screen as one JSON string.
// Only that CDN folder is trusted, and the result must look like the Facet screen before it is used.
static const char* updatePage   = "https://ydajewelry.com/pages/yda-facet?preview_theme_id=193809809696";
static const char* trustedPrefix = "https://cdn.shopify.com/s/files/1/0691/7098/7296/files/yda-facet-01-";

class Updater final : public juce::Thread
{
public:
    Updater (juce::String currentVersion, std::function<void (juce::String)> onReady)
        : Thread ("facet-update"), current (std::move (currentVersion)), ready (std::move (onReady)) {}

    ~Updater() override { stopThread (20000); }

    std::function<void (juce::String, juce::File)> appReady;

    void run() override
    {
        checkScreen();
        if (! threadShouldExit()) checkApp();
    }

    // Is there a newer app on GitHub? Download it into the native folder (once) and say so.
    void checkApp()
    {
        auto api = juce::SystemStats::getEnvironmentVariable ("FACET_APP_API", releasesApi);
        auto assets = juce::SystemStats::getEnvironmentVariable ("FACET_APP_ASSETS", trustedAssets);
        if (assets != trustedAssets && ! assets.startsWith ("http://127.0.0.1:")) assets = trustedAssets;   // tests only

        auto json = juce::JSON::parse (fetch (api, "Accept: application/vnd.github+json"));
        auto tag = json["tag_name"].toString();                                   // app-0.3.0-screen-2.78.0
        auto ver = tag.fromFirstOccurrenceOf ("app-", false, false).upToFirstOccurrenceOf ("-screen", false, false);
        if (ver.isEmpty() || ! ver.containsOnly ("0123456789.")) { log ("app check: no release found"); return; }
        if (compareVersions (ProjectInfo::versionString, ver) >= 0) { log ("app up to date (" + ver + ")"); return; }

        juce::String url;
        if (auto* list = json["assets"].getArray())
            for (auto& a : *list)
                if (a["name"].toString() == "YdaFacet01-mac.zip") url = a["browser_download_url"].toString();
        if (! url.startsWith (assets)) { log ("app check: unexpected download " + url); return; }

        auto dest = nativeFolder().getChildFile ("v" + ver + "_YdaFacet01-mac.zip");
        if (! dest.existsAsFile())
        {
            juce::MemoryBlock mb;
            int status = 0;
            if (auto in = juce::URL (url).createInputStream (juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                                                               .withConnectionTimeoutMs (30000).withStatusCode (&status)
                                                               .withExtraHeaders ("User-Agent: YdaFacet01")))
                in->readIntoMemoryBlock (mb);
            const auto* b = static_cast<const char*> (mb.getData());
            if (status >= 400 || mb.getSize() < 100000 || b[0] != 'P' || b[1] != 'K') { log ("app download failed (" + juce::String (status) + ")"); return; }
            juce::TemporaryFile tmp (dest);
            if (! tmp.getFile().replaceWithData (mb.getData(), mb.getSize()) || ! tmp.overwriteTargetFileWithTemporary())
            { log ("could not write " + dest.getFullPathName()); return; }
            log ("app " + ver + " saved to " + dest.getFullPathName());
        }
        if (appReady) appReady (ver, dest);
    }

    void checkScreen()
    {
        auto pageUrl = juce::SystemStats::getEnvironmentVariable ("FACET_UPDATE_URL", updatePage);
        auto prefix  = juce::SystemStats::getEnvironmentVariable ("FACET_UPDATE_PREFIX", trustedPrefix);
        if (prefix != trustedPrefix && ! prefix.startsWith ("http://127.0.0.1:")) prefix = trustedPrefix;   // tests only, on this machine
        log ("check " + pageUrl + " (have " + current + ")");

        auto page = fetch (pageUrl);
        if (page.isEmpty()) { log ("page not reachable"); return; }

        // find the newest  <prefix>X.Y.Z.js?v=N  on the page
        juce::String best, bestUrl;
        for (int i = page.indexOf (prefix); i >= 0; i = page.indexOf (i + 1, prefix))
        {
            auto end = i;
            while (end < page.length() && ! juce::String ("\"' <>").containsChar (page[end])) ++end;
            auto url = page.substring (i, end).replace ("&amp;", "&");
            auto ver = url.fromFirstOccurrenceOf (prefix, false, false).upToFirstOccurrenceOf (".js", false, false);
            if (ver.containsOnly ("0123456789.") && (best.isEmpty() || compareVersions (best, ver) < 0)) { best = ver; bestUrl = url; }
        }
        if (best.isEmpty()) { log ("no screen found on the page"); return; }
        if (compareVersions (current, best) >= 0) { log ("up to date (" + best + ")"); return; }
        if (threadShouldExit()) return;

        auto js = fetch (bestUrl);
        auto a = js.indexOf ("var h="), b = js.lastIndexOf (";document.write(h)");
        if (a < 0 || b <= a) { log ("unexpected file " + bestUrl); return; }

        auto arr = juce::JSON::parse ("[" + js.substring (a + 6, b) + "]");   // wrapped: the parser wants an array or object at the top
        auto parsed = arr.isArray() && arr.size() == 1 ? arr[0] : juce::var();
        auto html = parsed.toString();
        // the file names its version in its first line:  /* Yda Facet 01 v2.77.0 — … */
        auto head = js.substring (0, 200);
        if (! parsed.isString() || ! head.contains ("Yda Facet 01 v" + best + " ") || ! html.contains ("Yda Facet 01") || html.length() < 100000)
        { log ("check failed " + bestUrl + " (string " + juce::String ((int) parsed.isString()) + ", head " + juce::String ((int) head.contains ("Yda Facet 01 v" + best + " "))
                 + ", name " + juce::String ((int) html.contains ("Yda Facet 01")) + ", size " + juce::String (html.length()) + ")"); return; }

        if (pageVersion (html) != best)
        {
            auto h = html.indexOfIgnoreCase ("<head>");
            if (h < 0) { log ("no <head> in " + bestUrl); return; }
            html = html.substring (0, h + 6) + "\n<meta name=\"facet-version\" content=\"" + best + "\">" + html.substring (h + 6);
        }
        if (! html.trimStart().startsWithIgnoreCase ("<!doctype")) html = "<!doctype html>" + html;
        auto next = livePage().getSiblingFile ("facet-next.html");
        if (! writeAtomically (next, html)) { log ("could not write"); return; }
        log ("downloaded " + best);
        ready (best);
    }

    static void log (const juce::String& s)
    {
        supportDir().getChildFile ("update.txt")
            .appendText (juce::Time::getCurrentTime().toISO8601 (true) + "  " + s + "\n");
    }

private:
    static juce::String fetch (const juce::String& u, const juce::String& extraHeaders = {})
    {
        int status = 0;
        auto in = juce::URL (u).createInputStream (juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                                                     .withConnectionTimeoutMs (15000)
                                                     .withExtraHeaders ("User-Agent: YdaFacet01" + (extraHeaders.isNotEmpty() ? "\r\n" + extraHeaders : juce::String()))
                                                     .withStatusCode (&status));
        if (in == nullptr || status >= 400) return {};
        return in->readEntireStreamAsString();
    }

    juce::String current;
    std::function<void (juce::String)> ready;
};

//==============================================================================
// MIDI bridge (0.3.0). The Mac's web view has no Web MIDI, so the screen gets a stand-in (see userScript) and the
// app does the real work: lists the Mac's MIDI ports, forwards incoming messages, and sends outgoing ones on time
// (each output has its own timing thread, so MIDI clock and notes scheduled ahead leave exactly when asked).
class MidiBridge final : private juce::MidiInputCallback,
                         private juce::AsyncUpdater,
                         private juce::Timer
{
public:
    std::function<void (const juce::Identifier&, juce::var)> emit;   // called on the message thread

    ~MidiBridge() override
    {
        stopTimer();
        cancelPendingUpdate();
        for (auto& i : ins) if (i.dev) i.dev->stop();
        ins.clear();
        outs.clear();
    }

    void start()                { refresh (true); startTimer (1500); }   // device list is checked every 1.5 s (plug / unplug)
    void hello()                { refresh (true); }

    // [[id, delayMs, byte, byte, …], …]
    void send (const juce::var& v)
    {
        auto* list = v["m"].getArray();
        if (list == nullptr) return;
        for (auto& item : *list)
        {
            auto* a = item.getArray();
            if (a == nullptr || a->size() < 3) continue;
            auto* out = outputFor ((*a)[0].toString());
            if (out == nullptr) continue;
            juce::HeapBlock<juce::uint8> bytes ((size_t) (a->size() - 2));
            for (int k = 2; k < a->size(); ++k) bytes[k - 2] = (juce::uint8) (int) (*a)[k];
            juce::MidiMessage msg (bytes.get(), a->size() - 2);
            const double delay = (*a)[1];
            if (delay < 1.0)
                out->sendMessageNow (msg);
            else
            {
                juce::MidiBuffer b;
                b.addEvent (msg, 0);
                out->sendBlockOfMessages (b, juce::Time::getMillisecondCounterHiRes() + delay, 1000.0);
            }
        }
    }

private:
    struct In  { juce::String id, name; std::unique_ptr<juce::MidiInput> dev; };
    struct Out { juce::String id, name; std::unique_ptr<juce::MidiOutput> dev; };
    struct Rx  { juce::String id; juce::MemoryBlock data; double t; };

    std::vector<In> ins;
    std::vector<Out> outs;
    juce::String lastSig;
    juce::CriticalSection lock;
    std::vector<Rx> rx;

    void timerCallback() override { refresh (false); }

    void refresh (bool force)
    {
        auto ia = juce::MidiInput::getAvailableDevices();
        auto oa = juce::MidiOutput::getAvailableDevices();
        juce::String sig;
        for (auto& d : ia) sig << "i" << d.identifier << "|";
        for (auto& d : oa) sig << "o" << d.identifier << "|";
        if (! force && sig == lastSig) return;
        lastSig = sig;

        // inputs: keep the open ones that are still there, open the new ones
        std::vector<In> keep;
        for (auto& d : ia)
        {
            auto it = std::find_if (ins.begin(), ins.end(), [&] (const In& x) { return x.id == d.identifier; });
            if (it != ins.end()) { keep.push_back (std::move (*it)); continue; }
            In in { d.identifier, d.name, juce::MidiInput::openDevice (d.identifier, this) };
            if (in.dev) in.dev->start();
            keep.push_back (std::move (in));
        }
        for (auto& i : ins) if (i.dev) i.dev->stop();
        ins = std::move (keep);

        // outputs are opened when first used; forget the ones that went away
        std::vector<Out> keepOut;
        for (auto& d : oa)
        {
            auto it = std::find_if (outs.begin(), outs.end(), [&] (const Out& x) { return x.id == d.identifier; });
            if (it != outs.end()) keepOut.push_back (std::move (*it));
            else keepOut.push_back ({ d.identifier, d.name, nullptr });
        }
        outs = std::move (keepOut);

        auto* o = new juce::DynamicObject();
        juce::Array<juce::var> vi, vo;
        for (auto& i : ins)  { auto* p = new juce::DynamicObject(); p->setProperty ("id", i.id); p->setProperty ("name", i.name); vi.add (juce::var (p)); }
        for (auto& x : outs) { auto* p = new juce::DynamicObject(); p->setProperty ("id", x.id); p->setProperty ("name", x.name); vo.add (juce::var (p)); }
        o->setProperty ("ins", vi);
        o->setProperty ("outs", vo);
        if (emit) emit ("facetMidiPorts", juce::var (o));
    }

    juce::MidiOutput* outputFor (const juce::String& id)
    {
        auto it = std::find_if (outs.begin(), outs.end(), [&] (const Out& x) { return x.id == id; });
        if (it == outs.end()) return nullptr;
        if (it->dev == nullptr)
        {
            it->dev = juce::MidiOutput::openDevice (id);
            if (it->dev) it->dev->startBackgroundThread();
        }
        return it->dev.get();
    }

    // MIDI thread: keep it short, hand over to the message thread
    void handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& m) override
    {
        {
            const juce::ScopedLock sl (lock);
            rx.push_back ({ source->getIdentifier(), juce::MemoryBlock (m.getRawData(), (size_t) m.getRawDataSize()),
                            juce::Time::getMillisecondCounterHiRes() });
        }
        triggerAsyncUpdate();
    }

    void handleAsyncUpdate() override
    {
        std::vector<Rx> batch;
        {
            const juce::ScopedLock sl (lock);
            batch.swap (rx);
        }
        if (! emit || batch.empty()) return;
        const auto now = juce::Time::getMillisecondCounterHiRes();
        juce::Array<juce::var> list;
        for (auto& r : batch)
        {
            juce::Array<juce::var> bytes;
            for (size_t k = 0; k < r.data.getSize(); ++k) bytes.add ((int) static_cast<const juce::uint8*> (r.data.getData())[k]);
            auto* p = new juce::DynamicObject();
            p->setProperty ("id", r.id);
            p->setProperty ("data", bytes);
            p->setProperty ("age", now - r.t);
            list.add (juce::var (p));
        }
        auto* o = new juce::DynamicObject();
        o->setProperty ("m", list);
        emit ("facetMidiIn", juce::var (o));
    }
};

//==============================================================================
// Runs before the page's own code:
//  1. reports what the web view supports (secure context, AudioWorklet, storage) for diagnosis
//  2. turns "download" links (how the app saves WAV / ZIP / .facet) into a native Save dialog,
//     because the system web view has no download manager. Big files go across in 2 MB pieces.
//  3. shows a small bar when a newer screen has been downloaded (switch now, or next launch),
//     or when a newer app has been put into the native folder (open the folder)
//  4. gives the screen Web MIDI (navigator.requestMIDIAccess) backed by the app's MIDI bridge
static const char* userScript = R"JS(
(function(){
  var B=function(){return window.__JUCE__&&window.__JUCE__.backend};
  var send=function(id,o){var b=B();if(b)b.emitEvent(id,o)};
  var on=function(id,f){var b=B();if(b)b.addEventListener(id,f)};
  window.__FACET_NATIVE__={shell:'0.33.0',engine:30,send:send,on:on};
  /* ---- Web MIDI stand-in ---- */
  if(!navigator.requestMIDIAccess){
    var MI=new Map(),MO=new Map(),acc=null,ready=null,res=null,q=[],qt=false;
    var flush=function(){qt=false;if(q.length){send('facetMidiOut',{m:q});q=[]}};
    var port=function(p,type){var o={id:p.id,name:p.name,manufacturer:'',version:'',type:type,state:'connected',connection:'open',onstatechange:null,_l:[],
      addEventListener:function(t,f){if(t==='midimessage')this._l.push(f)},removeEventListener:function(t,f){this._l=this._l.filter(function(x){return x!==f})},
      open:function(){return Promise.resolve(this)},close:function(){return Promise.resolve(this)}};
      if(type==='output'){o.send=function(data,ts){var d=ts?Math.max(0,ts-performance.now()):0;q.push([this.id,d].concat(Array.prototype.slice.call(data)));if(!qt){qt=true;Promise.resolve().then(flush)}};o.clear=function(){}}
      return o};
    var sync=function(map,list,type){var seen={},ch=[];list.forEach(function(p){seen[p.id]=1;if(!map.has(p.id)){var o=port(p,type);map.set(p.id,o);ch.push(o)}});
      Array.from(map.keys()).forEach(function(k){if(!seen[k]){var o=map.get(k);o.state='disconnected';map.delete(k);ch.push(o)}});return ch};
    on('facetMidiPorts',function(o){var ch=sync(MI,o.ins||[],'input').concat(sync(MO,o.outs||[],'output'));
      if(acc&&acc.onstatechange)ch.forEach(function(p){try{acc.onstatechange({port:p})}catch(e){console.error(e)}});if(res){res();res=null}});
    on('facetMidiIn',function(o){(o.m||[]).forEach(function(r){var p=MI.get(r.id);if(!p)return;
      var ev={type:'midimessage',data:new Uint8Array(r.data),timeStamp:performance.now()-(r.age||0),target:p,currentTarget:p};
      try{if(p.onmidimessage)p.onmidimessage(ev);p._l.forEach(function(f){f(ev)})}catch(e){console.error(e)}})});
    navigator.requestMIDIAccess=function(){
      if(!ready)ready=new Promise(function(r){res=r;send('facetMidiHello',{});setTimeout(function(){if(res){res();res=null}},2500)})
        .then(function(){acc={inputs:MI,outputs:MO,sysexEnabled:true,onstatechange:null,addEventListener:function(){},removeEventListener:function(){}};return acc});
      return ready};
  }
  /* ---- after an unexpected end: offer the last copy on disk ---- */
  on('facetCrash',function(o){var go=function(){
    var en=/^en/i.test(document.documentElement.getAttribute('lang')||'')||document.body.classList.contains('en');
    var d=document.getElementById('facet-crash')||document.createElement('div');d.id='facet-crash';
    d.style.cssText='position:fixed;left:50%;top:14px;transform:translateX(-50%);z-index:2147483646;display:flex;gap:10px;align-items:center;padding:8px 10px 8px 14px;border-radius:18px;background:#1c1b19;color:#f6f4ee;font:12px/1.4 ui-monospace,Menlo,monospace;box-shadow:0 4px 16px rgba(0,0,0,.3)';
    var bt='border:0;border-radius:12px;padding:5px 10px;font:inherit;cursor:pointer;';
    d.innerHTML='<span>'+(en?'Facet ended unexpectedly last time. Restore the song saved at '+o.time+'?':'前回は途中で終了しました。'+o.time+' の自動保存から曲を戻しますか？')+'</span>'+
      '<button id="facet-crash-go" style="'+bt+'background:#e2401a;color:#fff">'+(en?'Restore':'戻す')+'</button>'+
      '<button id="facet-crash-no" style="'+bt+'background:#3a3833;color:#f6f4ee">'+(en?'Keep as is':'今のまま')+'</button>';
    document.body.appendChild(d);
    document.getElementById('facet-crash-go').onclick=function(){d.remove();send('facetRestore',{})};
    document.getElementById('facet-crash-no').onclick=function(){d.remove()};
  };if(document.body)go();else addEventListener('DOMContentLoaded',go)});
  /* ---- new app in the native folder ---- */
  on('facetAppUpdate',function(o){var go=function(){
    var en=/^en/i.test(document.documentElement.getAttribute('lang')||'')||document.body.classList.contains('en');
    var d=document.getElementById('facet-app')||document.createElement('div');d.id='facet-app';
    d.style.cssText='position:fixed;left:50%;bottom:58px;transform:translateX(-50%);z-index:2147483646;display:flex;gap:10px;align-items:center;padding:8px 10px 8px 14px;border-radius:18px;background:#1c1b19;color:#f6f4ee;font:12px/1.4 ui-monospace,Menlo,monospace;box-shadow:0 4px 16px rgba(0,0,0,.3)';
    var bt='border:0;border-radius:12px;padding:5px 10px;font:inherit;cursor:pointer;';
    d.innerHTML='<span>'+(en?'New app v'+o.ver+' is in the '+o.folder+' folder':'新しいアプリ v'+o.ver+' があります（'+o.folder+' フォルダに置きました）')+'</span>'+
      '<button id="facet-app-go" style="'+bt+'background:#e2401a;color:#fff">'+(en?'Open folder':'フォルダを開く')+'</button>'+
      '<button id="facet-app-later" style="'+bt+'background:#3a3833;color:#f6f4ee">'+(en?'Later':'あとで')+'</button>';
    document.body.appendChild(d);
    document.getElementById('facet-app-go').onclick=function(){d.remove();send('facetOpenFolder',{})};
    document.getElementById('facet-app-later').onclick=function(){d.remove()};
  };if(document.body)go();else addEventListener('DOMContentLoaded',go)});
  addEventListener('DOMContentLoaded',function(){
    var ls=false,idb=!!window.indexedDB;
    try{localStorage.setItem('__t','1');ls=localStorage.getItem('__t')==='1';localStorage.removeItem('__t')}catch(e){}
    send('facetBoot',{secure:!!window.isSecureContext,worklet:!!window.AudioWorkletNode,
      localStorage:ls,indexedDB:idb,ua:navigator.userAgent,href:location.href});
    var b=B();if(b)b.addEventListener('facetUpdate',function(o){
      var en=/^en/i.test(document.documentElement.getAttribute('lang')||'')||document.body.classList.contains('en');
      var d=document.getElementById('facet-upd')||document.createElement('div');d.id='facet-upd';
      d.style.cssText='position:fixed;left:50%;bottom:16px;transform:translateX(-50%);z-index:2147483646;display:flex;gap:10px;align-items:center;padding:8px 10px 8px 14px;border-radius:18px;background:#1c1b19;color:#f6f4ee;font:12px/1.4 ui-monospace,Menlo,monospace;box-shadow:0 4px 16px rgba(0,0,0,.3)';
      var bt='border:0;border-radius:12px;padding:5px 10px;font:inherit;cursor:pointer;';
      d.innerHTML='<span>'+(en?'New screen v'+o.ver+' is ready':'新しい画面 v'+o.ver+' があります')+'</span>'+
        '<button id="facet-upd-go" style="'+bt+'background:#e2401a;color:#fff">'+(en?'Switch now':'いま切り替える')+'</button>'+
        '<button id="facet-upd-later" style="'+bt+'background:#3a3833;color:#f6f4ee">'+(en?'Next launch':'次の起動で')+'</button>';
      document.body.appendChild(d);
      document.getElementById('facet-upd-go').onclick=function(){d.remove();send('facetReload',{})};
      document.getElementById('facet-upd-later').onclick=function(){d.remove()};
    });
  });
  var seq=0;
  var b64=function(u8){var s='',k=0x8000;for(var i=0;i<u8.length;i+=k)s+=String.fromCharCode.apply(null,u8.subarray(i,i+k));return btoa(s)};
  var save=function(href,name){
    fetch(href).then(function(r){return r.arrayBuffer()}).then(function(ab){
      var u8=new Uint8Array(ab),id=++seq,P=2*1024*1024,n=Math.max(1,Math.ceil(u8.length/P));
      for(var i=0;i<n;i++)send('facetSave',{id:id,name:name,i:i,n:n,data:b64(u8.subarray(i*P,Math.min(u8.length,(i+1)*P)))});
    }).catch(function(e){console.warn('facet save failed',e)});
  };
  var click=HTMLAnchorElement.prototype.click;
  HTMLAnchorElement.prototype.click=function(){
    if(B()&&this.hasAttribute('download')&&/^(blob:|data:)/.test(this.href)){save(this.href,this.getAttribute('download')||'facet-export');return}
    return click.apply(this,arguments);
  };
})();
)JS";

//==============================================================================
//==============================================================================
// Native engine bridge (0.4.0). The screen sends:
//   facetNatOn {on}            start / stop the engine          → facetNatState {on, sr, lat, cores, err}
//   facetNatSample {id,i,n,ch,sr,len,data}  a sample in pieces (float32, channel after channel, base64) → facetNatHave {id}
//   facetNatVoice {v:[[…]]}    finished notes (fixed field order, see onVoices)
//   facetNatDuck {d:[[track, whenMs, depth]]}
//   facetNatRel {r:[[track, whenMs, nid]]}
//   facetNatPm {p:[[track, whenMs, bend, vib, vibHz, vibTau, trem, cut]]}  (XY PAD bus)  (KEY: a key-up releases note nid)
//   facetNatTracks {t:[[i, vol, hz, send, board]], m}
//   facetNatFx {on, kill, b:[…], m}  the SEND FX board(s) and the MASTER FX board — see FxHost in NativeEngine.h
//   facetNatMaster {eq, peq, flt, bc, sg, glue, iso, sf, mg, soft}  the master path (see setMasterDesc)
//   facetNatXy {b, w, dry, u}  the XY FX on the SEND return (b 0), the FORGE bus (b 1) or a DJ deck (b 2–5, engine 27) (engine 26, see setXy)
//   facetNatDeck {d, c, p}  a DJ deck's commands and strip;  facetNatShot {k, w, id, g, dur}  a one-shot on the FORGE bus (engine 27)
//   facetNatPlate {c}  the SCRATCH window;  facetNatClick {c}  the metronome;  facetNatCue {dev, mix}  the DJ headphone cue on a second output (engine 28)
//   facetNatTap {k:[keys], pk}  what the screen looks at → facetNatTapData {k, sr, d} (int16) and tp in facetNatMeter;  facetNatBack {}  the last 30 s → facetNatBackData {i, n, sr, frames, d} (engine 29)
//   facetNatCurve {k, d}       a wave-shaper curve for the circuit models (float32, base64), sent once
//   facetNatFree {ids:[…]}     samples the screen no longer uses (old REVERB rooms) are dropped
//   facetNatRec {on, w}         LIVE REC from browser time w / stop → facetNatRecData {i, n, sr, frames, dropped, d} (int16 stereo, base64, in pieces)
//   facetNatBake {i, on, w, len}   bake a track's loop from the loop starting at w (len seconds) / back to live
//   facetNatSh {n, st, v:[…]}   the screen's S&H steps for the LFO (one value per st samples of an n-sample second)
//   facetNatStrip {i, on, lo, hi, ring, rhz}   a track's strip;  facetNatCx {i, w, q, chp, tail, st:[…]}  a CHAOS (re)build at time w
//   facetNatEq {i, b, out, dk, cmp}   a track's insert EQ, frequency ducker and compressor [threshold, ratio, attack s, release s, make-up];  facetNatDk {d:[[track, whenMs, gainDb, release]]}
//   facetNatPing {j}           → facetNatPong {j, n}: the screen works out the clock offset and sends facetNatClock {off}
// While on, facetNatStat {cpu, voices, late, lat, sr} goes back twice a second, and facetNatMeter {p, gr} (master peak, bus comp dB) 30 times.
class NatBridge final : private juce::Timer
{
public:
    std::function<void (const juce::Identifier&, juce::var)> emit;

    ~NatBridge() override { stopTimer(); engine.reset(); }

    void onOn (const juce::var& v)
    {
        const bool want = (bool) v["on"];
        auto* o = new juce::DynamicObject();
        if (want)
        {
            if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
            juce::String err;
            const bool ok = engine->start (err, v.hasProperty ("buf") ? (int) v["buf"] : 256);
            o->setProperty ("on", ok);
            o->setProperty ("err", err);
            if (ok) { engine->applyOutput (wantOut); startTimer (33); }   // 30 Hz: the master meter; the stats every 15th tick
        }
        else
        {
            stopTimer();
            if (engine != nullptr) engine->stop();
            o->setProperty ("on", false);
        }
        if (engine != nullptr)
        {
            o->setProperty ("sr", engine->getSampleRate());
            o->setProperty ("lat", engine->latencyMs());
            o->setProperty ("buf", engine->bufferSize());
        }
        o->setProperty ("cores", (int) std::thread::hardware_concurrency());
        if (emit) emit ("facetNatState", juce::var (o));
        emitOut();
    }

    void onSample (const juce::var& v)
    {
        const int id = v["id"], i = v["i"], n = v["n"];
        auto& p = parts[id];
        if (i == 0) { p.reset(); p.ch = v["ch"]; p.len = v["len"]; p.sr = v["sr"]; }
        juce::MemoryOutputStream mo;
        juce::Base64::convertFromBase64 (mo, v["data"].toString());
        p.bytes.append (mo.getData(), mo.getDataSize());
        if (i + 1 < n) return;
        const int ch = juce::jlimit (1, 2, p.ch), len = p.len;
        if ((int) v["f"] == 16 && len > 0 && (juce::int64) p.bytes.getSize() >= (juce::int64) ch * len * 2)   // 0.30.0 a DJ track: 16-bit, half the traffic
        {
            auto b = std::make_unique<facet::SampleBuf>(); b->sampleRate = p.sr > 0 ? p.sr : 48000.0; b->data.setSize (ch, len);
            auto* f = static_cast<const juce::int16*> (p.bytes.getData());
            for (int c = 0; c < ch; ++c) { float* d = b->data.getWritePointer (c); const auto* q = f + (size_t) c * (size_t) len; for (int k = 0; k < len; ++k) d[k] = q[k] / 32767.f; }
            bufs[id] = std::move (b);
            auto* o = new juce::DynamicObject(); o->setProperty ("id", id);
            if (emit) emit ("facetNatHave", juce::var (o));
        }
        else if (len > 0 && (int) p.bytes.getSize() >= ch * len * 4)
        {
            auto b = std::make_unique<facet::SampleBuf>();
            b->sampleRate = p.sr > 0 ? p.sr : 48000.0;
            b->data.setSize (ch, len);
            auto* f = static_cast<const float*> (p.bytes.getData());
            for (int c = 0; c < ch; ++c) b->data.copyFrom (c, 0, f + (size_t) c * (size_t) len, len);
            bufs[id] = std::move (b);   // kept for the session: a voice may still be reading an older one
            auto* o = new juce::DynamicObject();
            o->setProperty ("id", id);
            if (emit) emit ("facetNatHave", juce::var (o));
        }
        parts.erase (id);
    }

    // [track, whenMs, buf, startSec, endSec, rate, gain, pan, slv, a, d, s, r, gate, useEnv, stopSec,
    //  drvK, drvGain, foldK, foldGain, crushBits, crushGain, ftype, fq, fc, fStart, fTau, fComp, vtone, shelfDb, chokeOld, chokeTau, cap,
    //  clkBuf, clkRate, clkGain, kfmHz, kfmI, kfmTau, dcv, dcvT, 4 × LFO [d, w, kind, Hz, phase], loopStart, loopEnd, fadeAt,
    //  nOsc, oscW, oscG, oscHz, drHz, drC, subG, sampleStop, nOsc × [detune, phase],
    //  fmR, fmI, fmTau, nzBuf, nzRate, nzOff, nzG, dType, dDrv, dGain, dPost, H, re × H, im × H, glR0, glT, peC, peTau, peK, peT, nid, pm, mdT, mdD, mdHz]
    void onVoices (const juce::var& v)
    {
        if (engine == nullptr || ! engine->isRunning()) return;
        if (auto* arr = v["v"].getArray())
            for (auto& e : *arr)
            {
                auto* a = e.getArray();
                if (a == nullptr || a->size() < 33) continue;
                auto F = [a] (int k) { return (double) (*a)[k]; };
                auto it = bufs.find ((int) F (2));
                const bool synth = a->size() >= 72 && (F (64) > 0 || F (70) > 0);   // SYNTH: oscillators / sub may play without a sample
                if (it == bufs.end() && ! (synth && (int) F (2) == 0)) continue;
                facet::Recipe r;
                r.track = (int) F (0); r.whenMs = F (1); r.buf = it != bufs.end() ? it->second.get() : nullptr;
                r.startSec = F (3); r.endSec = F (4); r.rate = F (5); r.gain = (float) F (6); r.pan = (float) F (7); r.slv = (float) F (8);
                r.a = (float) F (9); r.d = (float) F (10); r.s = (float) F (11); r.r = (float) F (12); r.gate = F (13); r.useEnv = F (14) != 0; r.stopSec = F (15);
                r.drvK = (int) F (16); r.drvGain = (float) F (17); r.foldK = (int) F (18); r.foldGain = (float) F (19); r.crushBits = (int) F (20); r.crushGain = (float) F (21);
                r.ftype = (int) F (22); r.fq = (float) F (23); r.fc = (float) F (24); r.fStart = (float) F (25); r.fTau = (float) F (26); r.fComp = (float) F (27);
                r.vtone = (float) F (28); r.shelfDb = (float) F (29); r.chokeOld = F (30) != 0; r.chokeTau = (float) F (31); r.cap = (int) F (32);
                if (a->size() >= 41)   // DRUM: click sample, FM thump, DECAY shape
                {
                    if (auto c = bufs.find ((int) F (33)); c != bufs.end()) { r.clk = c->second.get(); r.clkRate = F (34); r.clkGain = (float) F (35); }
                    r.kfmHz = (float) F (36); r.kfmI = (float) F (37); r.kfmTau = juce::jmax (.001f, (float) F (38)); r.dcv = (float) F (39); r.dcvT = F (40);
                }
                if (a->size() >= 61)   // LFO: PITCH, CUTOFF, AMP, PAN — each [depth, wave, kind, Hz, start phase]
                    for (int k = 0; k < 4; ++k)
                    {
                        auto& L = r.lfo[k]; const int o = 41 + k * 5;
                        L.d = (float) F (o); L.w = juce::jlimit (0, 4, (int) F (o + 1)); L.kind = (int) F (o + 2); L.f = F (o + 3); L.ph = F (o + 4);
                    }
                if (a->size() >= 64) { r.loopStart = F (61); r.loopEnd = F (62); r.fadeAt = F (63); }   // CHOP / LOOP: loop start, loop end, slice-end fade
                if (a->size() >= 72)   // SYNTH: oscillators, wave, level, Hz, drift Hz / cents, sub, the sample's own stop, then [detune, start phase] per oscillator
                    { r.nOsc = juce::jlimit (0, 8, (int) F (64)); r.oscW = juce::jlimit (0, 6, (int) F (65)); r.oscG = (float) F (66); r.oscHz = F (67); r.drHz = F (68); r.drC = (float) F (69); r.subG = (float) F (70); r.sampleStop = F (71); for (int k = 0; k < r.nOsc && 73 + 2 * k < (int) a->size(); ++k) { r.oDet[k] = (float) F (72 + 2 * k); r.oPh[k] = (float) F (73 + 2 * k); } }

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

                {   // PITCH: [glR0, glT, peC, peTau, peK, peT, nid, pm, mdT, mdD, mdHz] after the synth fields
                    int g = 72 + 2 * r.nOsc;
                    if ((int) a->size() >= g + 12) g += 12 + 2 * (int) F (g + 11);
                    if ((int) a->size() >= g + 6) { r.glR0 = (float) F (g); r.glT = F (g + 1); r.peC = (float) F (g + 2); r.peTau = juce::jmax (.001f, (float) F (g + 3)); r.peK = (float) F (g + 4); r.peT = juce::jmax (.01, F (g + 5)); }
                    if ((int) a->size() >= g + 7) r.nid = (int) F (g + 6);   // KEY: the note's id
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
                }   // XY PAD / MOD
                }
                engine->push (r);
            }
    }

    // XY PAD: {p:[[track, whenMs, bend cents, vib cents, vib Hz, vib-rate time constant, trem depth, filter cents]]}
    void onPm (const juce::var& v)
    {
        if (engine == nullptr) return;
        if (auto* arr = v["p"].getArray())
            for (auto& e : *arr)
                if (auto* a = e.getArray(); a != nullptr && a->size() >= 8)
                {
                    auto F = [a] (int k) { return (float) (double) (*a)[k]; };
                    engine->pushPm ({ (int) (*a)[0], (double) (*a)[1], F (2), F (3), F (4), F (5), F (6), F (7) });
                }
    }

    // KEY: {r:[[track, whenMs, nid]]} — the key went up: release that note
    void onRelease (const juce::var& v)
    {
        if (engine == nullptr) return;
        if (auto* arr = v["r"].getArray())
            for (auto& e : *arr)
                if (auto* a = e.getArray(); a != nullptr && a->size() >= 3)
                    engine->pushRelease ({ (int) (*a)[0], (double) (*a)[1], (int) (*a)[2] });
    }

    void onDucks (const juce::var& v)
    {
        if (engine == nullptr) return;
        if (auto* arr = v["d"].getArray())
            for (auto& e : *arr)
                if (auto* a = e.getArray(); a != nullptr && a->size() >= 3)
                    engine->pushDuck ({ (int) (*a)[0], (double) (*a)[1], (float) (double) (*a)[2] });
    }

    void onTracks (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        if (auto* arr = v["t"].getArray())
            for (auto& e : *arr)
                if (auto* a = e.getArray(); a != nullptr && a->size() >= 3)
                    engine->setTrack ((int) (*a)[0], (float) (double) (*a)[1], (float) (double) (*a)[2],
                                      a->size() >= 5 ? (float) (double) (*a)[3] : 0.f, a->size() >= 5 ? (int) (*a)[4] : -1);
        if (v.hasProperty ("m")) engine->setMaster ((float) (double) v["m"]);
    }

    // facetNatEq {i, b:[[type, f, q, gainDb]…], out, dk:[f, q] | null}  — type: 1 LP, 2 HP, 4 high shelf, 5 low shelf, 6 peaking
    void onEq (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        facet::InsertEq e;
        if (auto* b = v["b"].getArray())
            for (auto& x : *b)
                if (auto* a = x.getArray(); a != nullptr && a->size() >= 4 && e.n < facet::InsertEq::maxBands)
                {
                    e.type[e.n] = (int) (*a)[0]; e.f[e.n] = (float) (double) (*a)[1]; e.q[e.n] = (float) (double) (*a)[2]; e.g[e.n] = (float) (double) (*a)[3];
                    ++e.n;
                }
        e.out = v.hasProperty ("out") ? (float) (double) v["out"] : 1.f;
        if (auto* d = v["dk"].getArray(); d != nullptr && d->size() >= 2) { e.dk = true; e.dkF = (float) (double) (*d)[0]; e.dkQ = (float) (double) (*d)[1]; }
        if (auto* c = v["cmp"].getArray(); c != nullptr && c->size() >= 5) { e.cmp = true; e.cth = (float) (double) (*c)[0]; e.cra = (float) (double) (*c)[1]; e.cat = (float) (double) (*c)[2]; e.cre = (float) (double) (*c)[3]; e.cmk = (float) (double) (*c)[4]; }
        engine->setEq ((int) v["i"], e);
    }

    // facetNatDk {d:[[track, whenMs, gainDb, release]]}: another track hit → this track's ducker band dips
    void onDk (const juce::var& v)
    {
        if (engine == nullptr) return;
        if (auto* arr = v["d"].getArray())
            for (auto& e : *arr)
                if (auto* a = e.getArray(); a != nullptr && a->size() >= 4)
                    engine->pushDk ({ (int) (*a)[0], (double) (*a)[1], (float) (double) (*a)[2], (float) (double) (*a)[3] });
    }

    void onStrip (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        facet::StripSet ss; ss.lo = (float) (double) v["lo"]; ss.hi = (float) (double) v["hi"]; ss.ring = (float) (double) v["ring"]; ss.rhz = (float) (double) v["rhz"];
        engine->setStrip ((int) v["i"], ss, (bool) v["on"]);
    }

    void onSh (const juce::var& v)
    {
        std::vector<float> vals;
        if (auto* a = v["v"].getArray()) for (auto& x : *a) vals.push_back ((float) (double) x);
        facet::NativeEngine::setSh ((int) v["n"], (int) v["st"], vals);
    }

    void onBake (const juce::var& v)
    {
        if (engine == nullptr) return;
        engine->setBake ((int) v["i"], (bool) v["on"], (double) v["w"], (double) v["len"]);
    }

    void onCx (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        engine->pushCx ((int) v["i"], (double) v["w"], v);
    }

    // facetNatFx: the SEND FX board plan (REVERB rooms are samples sent with facetNatSample)
    void onFx (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        engine->setFx (v, [this] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
    }

    // facetNatCurve: a wave-shaper curve the circuit models use (sent once per curve)
    void onCurve (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        juce::MemoryOutputStream mo; juce::Base64::convertFromBase64 (mo, v["d"].toString());
        std::vector<float> d (mo.getDataSize() / 4); std::memcpy (d.data(), mo.getData(), d.size() * 4);
        engine->setCurve (v["k"].toString(), std::move (d));
    }

    // facetNatFree: drop samples the screen no longer uses (REVERB rooms replaced after a SIZE change; the built rooms keep their own copy)
    void onFree (const juce::var& v)
    {
        if (auto* a = v["ids"].getArray()) for (auto& x : *a) { bufs.erase ((int) x); parts.erase ((int) x); }
    }

    // facetNatRec: start the app's own take at the screen recorder's first sample, or stop it (the take then goes back in pieces)
    void onRec (const juce::var& v)
    {
        if (engine == nullptr) return;
        if ((bool) v["on"]) { recSending = false; engine->recStart ((double) v["w"]); }
        else engine->recStop();
    }

    // facetNatMaster: the master path (the glue's room is a sample sent with facetNatSample)
    void onMaster (const juce::var& v)
    {
        if (engine == nullptr) engine = std::make_unique<facet::NativeEngine>();
        engine->setMasterDesc (v, [this] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
    }

    // v0.29.0 facetNatXy: the XY FX on a bus (see NativeEngine::setXy; an XY REVERB's room is a sample sent with facetNatSample)
    void onXy (const juce::var& v)
    {
        if (engine == nullptr) return;
        engine->setXy (v, [this] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); });
    }

    std::function<const facet::SampleBuf* (int)> bufOf() { return [this] (int id) -> const facet::SampleBuf* { auto it = bufs.find (id); return it == bufs.end() ? nullptr : it->second.get(); }; }
    void onDeck (const juce::var& v) { if (engine != nullptr) engine->deckVar (v, bufOf()); }   // v0.30.0 facetNatDeck
    void onShot (const juce::var& v) { if (engine != nullptr) engine->shotVar (v, bufOf()); }   // v0.30.0 facetNatShot

    void onPlate (const juce::var& v) { if (engine != nullptr) engine->plateVar (v, bufOf()); }   // v0.31.0 facetNatPlate
    void onClick (const juce::var& v) { if (engine != nullptr) engine->clickVar (v); }              // v0.31.0 facetNatClick
    // v0.31.0 facetNatCue {dev?, mix:[decks, master, level]?, list?}: the DJ headphone cue on a second output → facetNatCueState {dev, err, list}
    void onCue (const juce::var& v)
    {
        if (engine == nullptr) return;
        if (auto* m = v["mix"].getArray(); m != nullptr && m->size() >= 3) engine->setCueMix ((float) (double) (*m)[0], (float) (double) (*m)[1], (float) (double) (*m)[2]);
        juce::String err; const auto n = v["dev"].toString();
        if (v.hasProperty ("dev") && n != engine->cue.want)
        {
            if (n.isNotEmpty() && n == engine->outputName()) { engine->cue.close(); err = "same"; }
            else err = engine->isRunning() ? engine->cue.open (n) : juce::String ("off");
        }
        if (v.hasProperty ("dev") || (bool) v["list"]) emitCue (err);
    }
    void emitCue (const juce::String& err)
    {
        if (! emit) return;
        auto* o = new juce::DynamicObject(); juce::Array<juce::var> l; const auto mainOut = engine->outputName();
        for (auto& n : engine->outputNames()) if (n != mainOut) l.add (n);
        o->setProperty ("dev", engine->cue.want); o->setProperty ("err", err); o->setProperty ("list", l);
        emit ("facetNatCueState", juce::var (o));
    }

    void onTap (const juce::var& v)   // v0.32.0
    {
        if (engine == nullptr) return;
        taps.clear(); if (auto* a = v["k"].getArray()) for (auto& x : *a) taps.push_back ((int) x);
        tapPk = (bool) v["pk"]; tapAt = 0; engine->setTaps (taps, tapPk);
    }
    void onBack (const juce::var&) { if (engine == nullptr) return; backD = engine->lastOutput(); backI = 0; backSend = true; }
    void sendTaps()
    {
        for (int k = 0; k < juce::jmin (4, (int) taps.size()); ++k)   // at most 4 windows a tick; more take turns
        {
            const int key = taps[(size_t) (tapAt++ % (int) taps.size())]; const auto w = engine->readTap (key);
            std::vector<int16_t> q (w.size()); float p = 0; for (size_t i = 0; i < w.size(); ++i) { q[i] = facet::BackRing::q (w[i]); p = juce::jmax (p, std::abs (w[i])); }
            auto* m = new juce::DynamicObject(); m->setProperty ("k", key); m->setProperty ("sr", engine->getSampleRate());
            m->setProperty ("d", p > 0 ? juce::Base64::toBase64 (q.data(), q.size() * 2) : juce::String());
            emit ("facetNatTapData", juce::var (m));
        }
        if (backSend)
        {
            const int P = 65536, F = (int) (backD.size() / 2), nP = juce::jmax (1, (F + P - 1) / P);
            for (int k = 0; k < 2 && backSend; ++k)
            {
                const int a = backI * P, b = juce::jmin (F, a + P); auto* m = new juce::DynamicObject();
                m->setProperty ("i", backI); m->setProperty ("n", nP); m->setProperty ("sr", engine->getSampleRate()); m->setProperty ("frames", F);
                m->setProperty ("d", b > a ? juce::Base64::toBase64 (backD.data() + (size_t) a * 2, (size_t) (b - a) * 4) : juce::String());
                emit ("facetNatBackData", juce::var (m)); if (++backI >= nP) { backSend = false; backD = {}; }
            }
        }
    }
    std::vector<int> taps; bool tapPk = false, backSend = false; int tapAt = 0, backI = 0; std::vector<int16_t> backD;

    void onPing (const juce::var& v)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("j", v["j"]);
        o->setProperty ("n", juce::Time::getMillisecondCounterHiRes());
        if (emit) emit ("facetNatPong", juce::var (o));
    }

    void onClock (const juce::var& v) { if (engine != nullptr) engine->setClockOffset ((double) v["off"]); }

    // facetNatOut {name}: where the app's sound goes ("" = the Mac's sound output, followed when it changes). 0.27.0
    void onOut (const juce::var& v)
    {
        wantOut = v["name"].toString();
        if (engine != nullptr) engine->applyOutput (wantOut);
        emitOut();
    }
    void emitOut()
    {
        if (engine == nullptr || ! emit) return;
        auto* o = new juce::DynamicObject();
        o->setProperty ("name", engine->outputName()); o->setProperty ("want", wantOut);
        o->setProperty ("lat", engine->latencyMs()); o->setProperty ("sr", engine->getSampleRate());
        emit ("facetNatOut", juce::var (o));
    }

private:
    void timerCallback() override
    {
        if (engine == nullptr || ! emit) return;
        {
            const float pk = engine->takeMasterPeak();
            if (pk > 0 || meterLive || tapPk)
            {
                meterLive = pk > 0;
                auto* m = new juce::DynamicObject();
                m->setProperty ("p", std::round (pk * 10000.f) / 10000.0);
                m->setProperty ("gr", std::round (engine->masterGr() * 100.f) / 100.0);
                if (tapPk) { juce::Array<juce::var> a; for (int t = 0; t < 32; ++t) a.add (std::round (engine->takeTrackPeak (t) * 10000.f) / 10000.0); m->setProperty ("tp", a); }
                emit ("facetNatMeter", juce::var (m));
            }
            sendTaps();
        }
        if (++outTick >= 45) { outTick = 0; if (engine->applyOutput (wantOut)) emitOut();
            if (engine->cue.want.isNotEmpty() && (! engine->cue.ok (engine->cue.want) || engine->cue.want == engine->outputName())) { engine->cue.close(); emitCue ("gone"); } }   // every 1.5 s: did the Mac's output change?
        engine->recTopUp();
        if (engine->recDone())   // the take goes back: ~1.4 s of audio per tick (about 40 s of take per second)
        {
            const auto F = engine->recFrames(); const int P = 65536, nP = (int) juce::jmax ((juce::int64) 1, (F + P - 1) / P);
            if (! recSending) { recSending = true; recPiece = 0; }
            if (recPiece < nP)
            {
                const juce::int64 a = (juce::int64) recPiece * P, b = juce::jmin (F, a + P);
                juce::MemoryBlock mb ((size_t) ((b - a) * 4));
                auto* d = static_cast<int16_t*> (mb.getData());
                for (juce::int64 f = a; f < b; ++f) { const int16_t* s0 = engine->recBlock ((int) (f / facet::RecTake::blockFrames)) + 2 * (f % facet::RecTake::blockFrames); d[2 * (f - a)] = s0[0]; d[2 * (f - a) + 1] = s0[1]; }
                auto* m = new juce::DynamicObject();
                m->setProperty ("i", recPiece); m->setProperty ("n", nP); m->setProperty ("sr", engine->getSampleRate());
                m->setProperty ("frames", (double) F); m->setProperty ("dropped", engine->recDropped());
                m->setProperty ("d", juce::Base64::toBase64 (mb.getData(), mb.getSize()));
                emit ("facetNatRecData", juce::var (m));
                if (++recPiece >= nP) { engine->recClear(); recSending = false; }
            }
        }
        if (++tick < 15) return;
        tick = 0;
        engine->reapCx();
        auto* o = new juce::DynamicObject();
        o->setProperty ("cpu", engine->cpu());
        o->setProperty ("voices", engine->voicesPlaying());
        o->setProperty ("late", engine->lateNotes());
        o->setProperty ("lat", engine->latencyMs());
        o->setProperty ("sr", engine->getSampleRate());
        o->setProperty ("xruns", engine->xruns());
        o->setProperty ("load", engine->renderLoad());
        o->setProperty ("helpers", engine->helpersOn());
        {   // 0.33.0 share of a block per part [notes, tracks, SEND, master, all]: average, worst since the last message; late blocks
            juce::Array<juce::var> a, t; auto& P = engine->prof;
            for (int k = 0; k < facet::NativeEngine::Prof::nP; ++k) { a.add (std::round (P.avg[k].load() * 1000.f) / 1000.0); t.add (std::round (P.top[k].exchange (0) * 1000.f) / 1000.0); }
            o->setProperty ("pa", a); o->setProperty ("pt", t);
            o->setProperty ("over", P.over.load()); o->setProperty ("near", P.near.load()); o->setProperty ("gaps", P.gaps.load()); o->setProperty ("buf", engine->bufferSize());
        }
        emit ("facetNatStat", juce::var (o));
    }

    int tick = 0, outTick = 0; juce::String wantOut; bool meterLive = false; bool recSending = false; int recPiece = 0;
    struct Part { int ch = 1, len = 0; double sr = 48000; juce::MemoryBlock bytes; void reset() { bytes.reset(); } };
    std::unique_ptr<facet::NativeEngine> engine;
    std::map<int, std::unique_ptr<facet::SampleBuf>> bufs;
    // custom waves the screen sent, built once each (off the audio thread) and kept while voices may still read them
    std::map<std::string, std::pair<std::unique_ptr<facet::CustomWave>, juce::uint32>> waves;
    const facet::CustomWave* waveFor (const std::vector<float>& re, const std::vector<float>& im)
    {
        std::string key ((const char*) re.data(), re.size() * sizeof (float)); key.append ((const char*) im.data(), im.size() * sizeof (float));
        const auto now = juce::Time::getMillisecondCounter();
        if (auto it = waves.find (key); it != waves.end()) { it->second.second = now; return it->second.first.get(); }
        for (auto it = waves.begin(); it != waves.end();) { if (waves.size() > 48 && now - it->second.second > 120000) it = waves.erase (it); else ++it; }
        auto& slot = waves[key]; slot.first = std::make_unique<facet::CustomWave> (re, im); slot.second = now;
        return slot.first.get();
    }
    std::map<int, Part> parts;
};

class MainComponent final : public juce::Component,
                            private juce::Timer
{
public:
    MainComponent()
        : browser (juce::WebBrowserComponent::Options{}
                     .withNativeIntegrationEnabled()
                     .withKeepPageLoadedWhenBrowserIsHidden()
                     .withUserScript (userScript)
                     .withEventListener ("facetBoot",   [this] (juce::var v) { onBoot (v); })
                     .withEventListener ("facetSave",   [this] (juce::var v) { onSave (v); })
                     .withEventListener ("facetReload", [this] (juce::var)   { switchToNext(); })
                     .withEventListener ("facetMidiHello", [this] (juce::var)  { midi.hello(); })
                     .withEventListener ("facetMidiOut", [this] (juce::var v)  { midi.send (v); })
                     .withEventListener ("facetOpenFolder", [this] (juce::var) { if (appFile.exists()) appFile.revealToUser(); })
                     .withEventListener ("facetRestore", [this] (juce::var) { restoreSnapshot(); })
                     .withEventListener ("facetNatOn",     [this] (juce::var v) { nat.onOn (v); })
                     .withEventListener ("facetNatSample", [this] (juce::var v) { nat.onSample (v); })
                     .withEventListener ("facetNatVoice",  [this] (juce::var v) { nat.onVoices (v); })
                     .withEventListener ("facetNatDuck",   [this] (juce::var v) { nat.onDucks (v); })
                     .withEventListener ("facetNatRel",    [this] (juce::var v) { nat.onRelease (v); })
                     .withEventListener ("facetNatPm",     [this] (juce::var v) { nat.onPm (v); })
                     .withEventListener ("facetNatTracks", [this] (juce::var v) { nat.onTracks (v); })
                     .withEventListener ("facetNatPing",   [this] (juce::var v) { nat.onPing (v); })
                     .withEventListener ("facetNatEq",     [this] (juce::var v) { nat.onEq (v); })
                     .withEventListener ("facetNatDk",     [this] (juce::var v) { nat.onDk (v); })
                     .withEventListener ("facetNatClock",  [this] (juce::var v) { nat.onClock (v); })
                     .withEventListener ("facetNatFx",     [this] (juce::var v) { nat.onFx (v); })
                     .withEventListener ("facetNatMaster", [this] (juce::var v) { nat.onMaster (v); })
                     .withEventListener ("facetNatXy", [this] (juce::var v) { nat.onXy (v); })
                     .withEventListener ("facetNatDeck", [this] (juce::var v) { nat.onDeck (v); })
                     .withEventListener ("facetNatShot", [this] (juce::var v) { nat.onShot (v); })
                     .withEventListener ("facetNatTap", [this] (juce::var v) { nat.onTap (v); })
                     .withEventListener ("facetNatBack", [this] (juce::var v) { nat.onBack (v); })
                     .withEventListener ("facetNatPlate", [this] (juce::var v) { nat.onPlate (v); })
                     .withEventListener ("facetNatClick", [this] (juce::var v) { nat.onClick (v); })
                     .withEventListener ("facetNatCue", [this] (juce::var v) { nat.onCue (v); })
                     .withEventListener ("facetNatOut", [this] (juce::var v) { nat.onOut (v); })
                     .withEventListener ("facetNatOpenSound", [] (juce::var)   // OUTPUT: open the Mac's sound settings (0.27.0)
                         { if (! juce::URL ("x-apple.systempreferences:com.apple.Sound-Settings.extension").launchInDefaultBrowser())
                               juce::URL ("x-apple.systempreferences:com.apple.preference.sound").launchInDefaultBrowser(); })
                     .withEventListener ("facetNatRec",    [this] (juce::var v) { nat.onRec (v); })
                     .withEventListener ("facetNatFree",   [this] (juce::var v) { nat.onFree (v); })
                     .withEventListener ("facetNatCurve",  [this] (juce::var v) { nat.onCurve (v); })
                     .withEventListener ("facetNatStrip",  [this] (juce::var v) { nat.onStrip (v); })
                     .withEventListener ("facetNatCx",     [this] (juce::var v) { nat.onCx (v); })
                     .withEventListener ("facetNatBake",   [this] (juce::var v) { nat.onBake (v); })
                     .withEventListener ("facetNatSh",     [this] (juce::var v) { nat.onSh (v); })
                     .withEventListener ("facetTest", [] (juce::var v)
                     {
                         supportDir().getChildFile ("boot.txt").appendText ("test " + juce::JSON::toString (v, true) + "\n");
                     }))
    {
        addAndMakeVisible (browser);
        midi.emit = [this] (const juce::Identifier& id, juce::var v) { browser.emitEventIfBrowserIsVisible (id, v); };
        midi.start();
        nat.emit = [this] (const juce::Identifier& id, juce::var v) { browser.emitEventIfBrowserIsVisible (id, v); };
        snapTimer.fn = [this] { takeSnapshot(); };
        selfTest = juce::SystemStats::getEnvironmentVariable ("FACET_SELFTEST", {}).isNotEmpty();

        // a "running" mark that a normal quit removes: still there at start = the last run ended unexpectedly
        crashed = runningMark().existsAsFile() || juce::SystemStats::getEnvironmentVariable ("FACET_SIMULATE_CRASH", {}).isNotEmpty();
        runningMark().replaceWithText (juce::Time::getCurrentTime().toISO8601 (true));

        switchToNext (false);              // a screen downloaded last time is used from this launch
        version = preparePage();
        openPage();
        setSize (1440, 900);

        // check for a newer screen shortly after start, then every 6 hours
        if (juce::SystemStats::getEnvironmentVariable ("FACET_NO_UPDATE", {}).isEmpty())
            startTimer (selfTest ? 3000 : 8000);

        // FACET_SELFTEST=1: saves a 5 MB test file through the bridge into the support folder, then quits
        // FACET_SELFTEST=update: waits for the update bar, presses "switch now", quits once the new screen has started
        if (selfTest && juce::SystemStats::getEnvironmentVariable ("FACET_SELFTEST", {}) != "update")
        {
            juce::Timer::callAfterDelay (6000, [this]
            {
                browser.evaluateJavascript ("(function(){var u=new Uint8Array(5*1024*1024+7);for(var i=0;i<u.length;i++)u[i]=i*31&255;"
                                            "var a=document.createElement('a');a.href=URL.createObjectURL(new Blob([u]));a.download='selftest.bin';a.click();})()");
            });
        }
    }

    ~MainComponent() override
    {
        stopTimer();
        snapTimer.stopTimer();
        updater = nullptr;
        runningMark().deleteFile();   // normal quit
    }

    void resized() override { browser.setBounds (getLocalBounds()); }

private:
    void openPage()
    {
        auto page = livePage();
        if (page.existsAsFile())
            browser.goToURL (juce::URL (page).toString (false));
        else
            browser.goToURL ("data:text/html,<p style='font:14px sans-serif'>facet.html not found</p>");
    }

    void timerCallback() override
    {
        startTimer (6 * 60 * 60 * 1000);
        if (updater != nullptr && updater->isThreadRunning()) return;
        juce::Component::SafePointer<MainComponent> safe (this);
        updater = std::make_unique<Updater> (version, [safe] (juce::String ver)
        {
            juce::MessageManager::callAsync ([safe, ver]
            {
                if (safe == nullptr) return;
                safe->pendingVersion = ver;
                auto* o = new juce::DynamicObject();
                o->setProperty ("ver", ver);
                safe->browser.emitEventIfBrowserIsVisible ("facetUpdate", juce::var (o));
                if (safe->selfTest)
                    juce::Timer::callAfterDelay (1500, [safe]
                    {
                        if (safe != nullptr)
                            safe->browser.evaluateJavascript ("var b=document.getElementById('facet-upd-go');if(b)b.click();");
                    });
            });
        });
        updater->appReady = [safe] (juce::String ver, juce::File f)
        {
            juce::MessageManager::callAsync ([safe, ver, f]
            {
                if (safe == nullptr) return;
                safe->appFile = f;
                auto* o = new juce::DynamicObject();
                o->setProperty ("ver", ver);
                o->setProperty ("folder", f.getParentDirectory().getFileName());
                safe->browser.emitEventIfBrowserIsVisible ("facetAppUpdate", juce::var (o));
            });
        };
        updater->startThread();
    }

    // Use a downloaded screen. With reload=true the page is opened again right away.
    void switchToNext (bool reload = true)
    {
        auto next = livePage().getSiblingFile ("facet-next.html");
        if (! next.existsAsFile()) return;
        auto ver = pageVersion (next.loadFileAsString());
        if (ver.isNotEmpty() && next.moveFileTo (livePage()))
        {
            Updater::log ("switched to " + ver);
            version = ver;
            pendingVersion = {};
            if (reload) { switched = true; openPage(); }
        }
    }

    // The first run writes what the web view can do to "boot.txt" — handy when something is off.
    void onBoot (const juce::var& v)
    {
        if (! v["href"].toString().startsWith ("file:")) return;   // the blank page shown before ours
        if (crashed)
        {
            crashed = false;   // offer once
            auto snap = latestSnapshot();
            if (snap.existsAsFile())
            {
                auto* o = new juce::DynamicObject();
                o->setProperty ("time", snap.getLastModificationTime().toString (false, true, false, true));
                browser.emitEventIfBrowserIsVisible ("facetCrash", juce::var (o));
                if (selfTest)   // self-test: press "restore" once the bar is up
                    juce::Timer::callAfterDelay (1200, [this] { browser.evaluateJavascript ("var b=document.getElementById('facet-crash-go');if(b)b.click();"); });
            }
        }
        if (! snapTimer.isTimerRunning()) snapTimer.startTimer (selfTest ? 3000 : 30000);
        supportDir().getChildFile ("boot.txt")
            .replaceWithText (juce::Time::getCurrentTime().toISO8601 (true) + "  screen " + version + "\n" + juce::JSON::toString (v) + "\n");
       #if JUCE_MAC
        // alert / confirm / prompt as Mac dialogs (needs the web view, which exists once the page has started)
        if (auto* peer = getPeer())
            supportDir().getChildFile ("boot.txt").appendText (juce::String ("dialogs ")
                + (facetInstallJsDialogs (peer->getNativeHandle(), selfTest) ? "on" : "off") + "\n");
        if (auto* peer = getPeer())
            supportDir().getChildFile ("boot.txt").appendText (juce::String (facetKeepAwake (peer->getNativeHandle())) + "\n");
       #endif
        if (selfTest)
        {
            // checks for the automatic test: confirm() answers, and the MIDI stand-in resolves
           #if JUCE_MAC
            const char* c = "var c=confirm('selftest');";   // answered "OK" by the self-test dialogs
           #else
            const char* c = "var c='n/a';";                  // Linux shows its own dialog; nothing to answer it in a test
           #endif
            browser.evaluateJavascript (juce::String ("(function(){") + c + "var b=window.__JUCE__.backend;"
                                        "navigator.requestMIDIAccess().then(function(a){b.emitEvent('facetTest',{confirm:c,midiIn:a.inputs.size,midiOut:a.outputs.size})})})()");
            // the sound engine bridge: start → state, a tiny sample → acknowledged, ping → pong, then off again
            browser.evaluateJavascript ("(function(){var F=window.__FACET_NATIVE__,r={};"
                                        "F.on('facetNatState',function(o){if(!('on' in r)){r.on=!!o.on;r.err=o.err||'';r.cores=o.cores;r.sr=o.sr}});"
                                        "F.on('facetNatHave',function(o){r.have=o.id});F.on('facetNatPong',function(o){r.pong=typeof o.n==='number'});"
                                        "F.send('facetNatOn',{on:true});"
                                        "F.send('facetNatSample',{id:999,i:0,n:1,ch:1,len:4,sr:48000,data:btoa(String.fromCharCode.apply(null,new Uint8Array(new Float32Array([0,.5,-.5,0]).buffer)))});"
                                        "F.send('facetNatPing',{j:performance.now()});"
                                        "setTimeout(function(){F.send('facetNatOn',{on:false});F.send('facetTest',{nat:r})},1500)})()");
        }
        if (selfTest && switched)
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }

    //==========================================================================
    // Recovery copies of the song (what the screen keeps in its own storage under "touchdeck"):
    // every 30 s, only when it changed, into snapshots/ (the newest 12 are kept).
    static juce::File runningMark()  { return supportDir().getChildFile ("running.mark"); }
    static juce::File snapshotDir()  { auto d = supportDir().getChildFile ("snapshots"); d.createDirectory(); return d; }

    static juce::File latestSnapshot()
    {
        auto files = snapshotDir().findChildFiles (juce::File::findFiles, false, "song-*.json");
        juce::File best;
        for (auto& f : files) if (best == juce::File{} || f.getFileName() > best.getFileName()) best = f;
        return best;
    }

    void takeSnapshot()
    {
        juce::Component::SafePointer<MainComponent> safe (this);
        browser.evaluateJavascript ("localStorage.getItem('touchdeck')", [safe] (juce::WebBrowserComponent::EvaluationResult r)
        {
            if (safe == nullptr || r.getResult() == nullptr || ! r.getResult()->isString()) return;
            auto text = r.getResult()->toString();
            if (text.length() < 20) return;
            auto h = text.hashCode64();
            if (h == safe->lastSnapHash) return;
            safe->lastSnapHash = h;
            auto f = snapshotDir().getChildFile ("song-" + juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S") + ".json");
            writeAtomically (f, text);
            auto files = snapshotDir().findChildFiles (juce::File::findFiles, false, "song-*.json");
            std::sort (files.begin(), files.end(), [] (const juce::File& a, const juce::File& b) { return a.getFileName() > b.getFileName(); });
            for (int i = 12; i < files.size(); ++i) files.getReference (i).deleteFile();
        });
    }

    // Put the copy back: the screen's own "save on leave" is switched off for that key first, then the page reloads.
    void restoreSnapshot()
    {
        auto snap = latestSnapshot();
        if (! snap.existsAsFile()) return;
        auto text = snap.loadFileAsString();
        if (! juce::JSON::parse (text).isObject()) return;
        lastSnapHash = text.hashCode64();
        browser.evaluateJavascript ("(function(){var t=" + juce::JSON::toString (juce::var (text)) + ";"
                                    "var set=Storage.prototype.setItem;Storage.prototype.setItem=function(k,v){if(k==='touchdeck')return;return set.call(this,k,v)};"
                                    "set.call(localStorage,'touchdeck',t);location.reload();})()");
        Updater::log ("restored " + snap.getFileName());
    }

    struct SnapTimer final : public juce::Timer
    {
        std::function<void()> fn;
        void timerCallback() override { if (fn) fn(); }
    };

    struct Pending { juce::String name; int n = 0, got = 0; std::unique_ptr<juce::TemporaryFile> tmp; std::unique_ptr<juce::FileOutputStream> out; };

    void onSave (const juce::var& v)
    {
        const int id = v["id"], n = v["n"];
        auto& p = pending[id];
        if (p.tmp == nullptr)
        {
            p.name = v["name"].toString();
            p.n = n;
            p.tmp = std::make_unique<juce::TemporaryFile> (".part");
            p.out = std::make_unique<juce::FileOutputStream> (p.tmp->getFile());
        }
        juce::MemoryOutputStream mo;
        juce::Base64::convertFromBase64 (mo, v["data"].toString());   // pieces arrive in order
        p.out->write (mo.getData(), mo.getDataSize());
        if (++p.got < p.n) return;

        p.out->flush();
        p.out.reset();
        auto tmp = std::shared_ptr<juce::TemporaryFile> (p.tmp.release());
        auto name = p.name;
        pending.erase (id);

        if (selfTest)
        {
            tmp->getFile().copyFileTo (supportDir().getChildFile (name));
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
            return;
        }

        auto start = juce::File::getSpecialLocation (juce::File::userDesktopDirectory).getChildFile (name);
        chooser = std::make_unique<juce::FileChooser> ("Save", start);
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                | juce::FileBrowserComponent::warnAboutOverwriting,
                              [this, tmp] (const juce::FileChooser& fc)
                              {
                                  auto dest = fc.getResult();
                                  const bool picked = dest != juce::File{}, ok = picked && tmp->getFile().copyFileTo (dest);
                                  auto* o = new juce::DynamicObject();   // 0.33.0 the screen says "saved" only when it was
                                  o->setProperty ("ok", ok); o->setProperty ("err", picked && ! ok); o->setProperty ("name", dest.getFileName());
                                  browser.emitEventIfBrowserIsVisible ("facetSaved", juce::var (o));
                              });
    }

    juce::WebBrowserComponent browser;
    std::map<int, Pending> pending;
    std::unique_ptr<juce::FileChooser> chooser;
    std::unique_ptr<Updater> updater;
    MidiBridge midi;
    NatBridge nat;
    juce::File appFile;
    SnapTimer snapTimer;
    juce::int64 lastSnapHash = 0;
    bool crashed = false;
    juce::String version, pendingVersion;
    bool selfTest = false, switched = false;
};

//==============================================================================
class App final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override    { return "Yda Facet 01"; }
    const juce::String getApplicationVersion() override { return ProjectInfo::versionString; }
    bool moreThanOneInstanceAllowed() override          { return false; }

    void initialise (const juce::String&) override { window = std::make_unique<Window>(); }
    void shutdown() override                       { window = nullptr; }
    void systemRequestedQuit() override            { quit(); }

private:
    struct Window final : public juce::DocumentWindow
    {
        Window() : DocumentWindow ("Yda Facet 01", juce::Colour (0xff1c1b19), allButtons)
        {
            setUsingNativeTitleBar (true);
            setContentOwned (new MainComponent(), true);
            setResizable (true, true);
            setResizeLimits (900, 560, 10000, 10000);
            centreWithSize (getWidth(), getHeight());
            setVisible (true);
        }
        void closeButtonPressed() override { juce::JUCEApplication::getInstance()->systemRequestedQuit(); }
    };
    std::unique_ptr<Window> window;
};
} // namespace facet

START_JUCE_APPLICATION (facet::App)
