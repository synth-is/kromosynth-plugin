// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
// WclapRack — see WclapRack.h. The bridge calls mirror WclapEngine.cpp's Impl (one clap_host_t per
// device, host_data finds the device; settle block after activate/load per the Six Sines finding).

#if KROMOSYNTH_HAS_WCLAP

#include "WclapRack.h"
#include "WclapEngine.h" // wclapBridgeAcquire/Release (shared bridge init)

#include <juce_events/juce_events.h> // MessageManager::callAsync in Host::request_callback

#include <clap/clap.h>
#include <clap/ext/draft/webview.h>
#include "wclap-bridge.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <map>

// Compact SHA-256 (public-domain-style implementation) for MANIFEST verification. The plugin
// deliberately does not link juce_cryptography just for hashing (see hashFile in
// PluginProcessor.cpp), but a rack MANIFEST sha256 is a licence-provenance check, so it gets a
// real digest. Verified against the "abc" vector in tools/wclap-probe.
namespace sha256mini
{
struct Ctx { std::array<uint32_t, 8> h; std::array<uint8_t, 64> buf; size_t buflen = 0; uint64_t total = 0; };
inline uint32_t rotr (uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline void block (Ctx& c, const uint8_t* p)
{
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t) p[i*4] << 24 | (uint32_t) p[i*4+1] << 16 | (uint32_t) p[i*4+2] << 8 | p[i*4+3];
    for (int i = 16; i < 64; ++i)
    {
        const uint32_t s0 = rotr (w[i-15], 7) ^ rotr (w[i-15], 18) ^ (w[i-15] >> 3);
        const uint32_t s1 = rotr (w[i-2], 17) ^ rotr (w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a = c.h[0], b = c.h[1], cc = c.h[2], d = c.h[3], e = c.h[4], f = c.h[5], g = c.h[6], hh = c.h[7];
    for (int i = 0; i < 64; ++i)
    {
        const uint32_t S1 = rotr (e, 6) ^ rotr (e, 11) ^ rotr (e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
        const uint32_t S0 = rotr (a, 2) ^ rotr (a, 13) ^ rotr (a, 22);
        const uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c.h[0] += a; c.h[1] += b; c.h[2] += cc; c.h[3] += d; c.h[4] += e; c.h[5] += f; c.h[6] += g; c.h[7] += hh;
}
inline void init (Ctx& c)
{
    c.h = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
}
inline void update (Ctx& c, const uint8_t* p, size_t n)
{
    c.total += n;
    while (n > 0)
    {
        const size_t take = std::min (n, 64 - c.buflen);
        std::memcpy (c.buf.data() + c.buflen, p, take);
        c.buflen += take; p += take; n -= take;
        if (c.buflen == 64) { block (c, c.buf.data()); c.buflen = 0; }
    }
}
inline std::array<uint8_t, 32> finish (Ctx& c)
{
    const uint64_t bits = c.total * 8;
    const uint8_t pad = 0x80;
    update (c, &pad, 1);
    const uint8_t zero = 0;
    while (c.buflen != 56) update (c, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = (uint8_t) (bits >> (56 - i * 8));
    update (c, len, 8);
    std::array<uint8_t, 32> out;
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j) out[i*4+j] = (uint8_t) (c.h[i] >> (24 - j * 8));
    return out;
}
inline std::string hex (const void* data, size_t size)
{
    Ctx c; init (c); update (c, (const uint8_t*) data, size);
    const auto d = finish (c);
    static const char* h = "0123456789abcdef";
    std::string out;
    for (const auto b : d) { out += h[b >> 4]; out += h[b & 15]; }
    return out;
}
} // namespace sha256mini

namespace
{
constexpr int kSettleFrames = 512; // as WclapEngine

// Fixed per-block capacities (see WclapRack.h): process() fills storage reserved at load and drops,
// rather than grows, past these. 1024 note/MIDI events in one block is far beyond any real MIDI
// stream (a dense 16-channel CC sweep is ~100); 512 queued parameter sets covers a CC-mapped knob
// moved through all 128 values four times over between two blocks.
constexpr size_t kMaxEventsPerBlock = 1024;
constexpr size_t kMaxPendingParams = 512;

struct Mem { juce::MemoryBlock* out = nullptr; const char* in = nullptr; size_t size = 0, rd = 0; };

struct Device
{
    void* module = nullptr;                 // wclap_open handle (one per bundle, shared via cache)
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_params_t* params = nullptr;
    const clap_plugin_state_t* state = nullptr;
    const clap_plugin_latency_t* latencyExt = nullptr;
    const clap_plugin_gui_t* gui = nullptr;         // clap.gui, webview api (per-device editor page)
    const clap_plugin_webview_t* webview = nullptr; // clap.webview draft ext (frame relay)

    juce::String bundleKey, pluginId, name;
    bool isSource = false, bypassed = false;
    uint32_t latency = 0;
    uint32_t inChannels = 2, outChannels = 2; // from clap.audio-ports at create

    // gui relay (message thread; toPage may be called from the audio thread and must only queue)
    bool guiCreated = false;
    juce::SpinLock sinkLock;
    WclapGuiHost::PageSink toPage;
    std::atomic<bool> mainThreadWanted { false };
    std::shared_ptr<bool> alive;            // Impl-level: cleared when the rack is torn down

    // queued param sets (message or audio thread), flushed as PARAM_VALUE events at the start of the
    // next process(). A fixed array, not a vector: the audio thread may queue (MIDI CC mapping) and
    // process() drains, and neither may allocate.
    juce::SpinLock paramLock;
    std::array<std::pair<clap_id, double>, kMaxPendingParams> pendingParams {};
    size_t pendingCount = 0;

    // per-block storage for process(), sized once in createDevice() (message thread) and only
    // cleared and refilled within its capacity on the audio thread, so it never reallocates
    std::vector<const float*> inPtrs;  // one entry per input channel (clap.audio-ports)
    std::vector<float*> outPtrs;       // one entry per output channel
    std::vector<clap_event_note_t> noteEvents;
    std::vector<clap_event_midi_t> midiEvents;
    std::vector<clap_event_param_value_t> paramEvents;
    std::vector<clap_event_header_t*> evPtrs; // this block's input events, in time order
    juce::AudioBuffer<float> scratch { 2, 0 };
    juce::int64 steady = 0;
};

// push_back that never reallocates: false (and nothing added) when the reserved capacity is full.
template <typename V, typename T>
bool pushWithinCapacity (V& v, const T& value) noexcept
{
    if (v.size() >= v.capacity()) return false;
    v.push_back (value); // size < capacity: the standard guarantees no reallocation
    return true;
}

struct Host
{
    clap_host_t host;
    Host (Device* d)
    {
        host.clap_version = CLAP_VERSION;
        host.host_data = d;
        host.name = "Synth.is";
        host.vendor = "Synth.is";
        host.url = "https://synth.is";
        host.version = "0";
        // clap.webview host side: the guest pushes binary frames to the device's page sink (the rack
        // device overlay's WclapEngineView). Same shape as WclapEngine's host extension.
        host.get_extension = [] (const clap_host_t* h, const char* id) -> const void*
        {
            if (id != nullptr && std::strcmp (id, CLAP_EXT_WEBVIEW) == 0)
            {
                static const clap_host_webview_t ext {
                    [] (const clap_host_t* hh, const void* buf, uint32_t size) -> bool
                    {
                        auto* d = static_cast<Device*> (hh->host_data);
                        const juce::SpinLock::ScopedLockType l (d->sinkLock);
                        if (! d->toPage) return false;   // fail while no page is open, per the extension
                        d->toPage (buf, size);
                        return true;
                    } };
                return &ext;
            }
            (void) h;
            return nullptr;
        };
        host.request_restart = [] (const clap_host_t*) {};
        host.request_process = [] (const clap_host_t*) {};
        // request_callback makes the guest's page updates timely: without it the guest falls back
        // to sending from inside process(), on the audio thread. Runs on the message thread; the
        // alive flag keeps the lambda off a torn-down rack (unload/destruction also run there).
        host.request_callback = [] (const clap_host_t* h)
        {
            auto* d = static_cast<Device*> (h->host_data);
            if (d->mainThreadWanted.exchange (true)) return;   // one callback in flight is enough
            auto alive = d->alive;
            juce::MessageManager::callAsync ([d, alive]
            {
                if (*alive && d->plugin != nullptr)
                {
                    d->mainThreadWanted = false;
                    d->plugin->on_main_thread (d->plugin);
                }
            });
        };
    }
};

} // namespace

struct WclapRack::Impl
{
    juce::CriticalSection lock;
    bool bridgeHeld = false;
    std::deque<Device> devices; // deque: Device is not movable (atomics/spinlocks) and needs stable addresses (Host holds Device*)
    std::vector<std::unique_ptr<Host>> hosts; // keep the clap_host_t addresses stable
    std::map<juce::String, void*> modules;     // bundleKey -> wclap_open handle
    juce::var rackJson;
    juce::File rackDir;
    double rate = 48000.0;
    int maxBlock = 512;
    bool hasSource = false;
    std::shared_ptr<bool> alive = std::make_shared<bool> (true); // guards the request_callback lambda
    juce::AudioBuffer<float> chain { 2, 0 }; // the effects' ping-pong buffer, (2, maxBlock), sized off the audio thread
    std::atomic<uint32_t> dropped { 0 };     // events/param sets dropped at the fixed capacities

    static void closeModule (void* m) { if (m != nullptr) wclap_close (m); }

    // Message thread (clap.latency get is [main-thread & active]). Re-reads every device's latency,
    // which a guest may change on activate or state load, and sums the ones not bypassed.
    uint32_t sumLatency()
    {
        uint32_t sum = 0;
        for (auto& d : devices)
        {
            if (d.plugin != nullptr && d.latencyExt != nullptr) d.latency = d.latencyExt->get (d.plugin);
            if (! d.bypassed) sum += d.latency;
        }
        return sum;
    }

    // Audio thread. Moves the queued param sets into this block's PARAM_VALUE events.
    void drainParams (Device& d) noexcept
    {
        d.paramEvents.clear();
        const juce::SpinLock::ScopedLockType l (d.paramLock);
        for (size_t i = 0; i < d.pendingCount; ++i)
        {
            clap_event_param_value_t e {};
            e.header.size = sizeof e;
            e.header.time = 0;
            e.header.type = CLAP_EVENT_PARAM_VALUE;
            e.param_id = d.pendingParams[i].first;
            e.value = d.pendingParams[i].second;
            e.note_id = -1;
            e.port_index = -1;
            e.channel = -1;
            if (! pushWithinCapacity (d.paramEvents, e)) dropped.fetch_add (1, std::memory_order_relaxed);
        }
        d.pendingCount = 0;
    }

    // Audio thread. The source's input events for the chunk [start, start + n) of a host block of
    // `total` frames: the param sets first (time 0 of the first chunk), then the MIDI in buffer order,
    // which is time order, so no sort (std::stable_sort allocates). Read straight from the MIDI
    // metadata: constructing a juce::MidiMessage allocates for long (sysex) messages.
    void buildSourceEvents (Device& d, const juce::MidiBuffer& midi, int start, int n, int total, bool first) noexcept
    {
        d.noteEvents.clear();
        d.midiEvents.clear();
        d.evPtrs.clear();
        if (first)
            for (auto& e : d.paramEvents)
                if (! pushWithinCapacity (d.evPtrs, &e.header)) dropped.fetch_add (1, std::memory_order_relaxed);

        for (const auto meta : midi)
        {
            // events past the end of the host block land in its last frame (as before chunking)
            const int pos = std::min (total - 1, std::max (0, meta.samplePosition));
            if (pos < start || pos >= start + n) continue;
            const auto* raw = meta.data;
            const int size = meta.numBytes;
            if (size < 1) continue;
            const int status = raw[0] & 0xF0;
            const auto t = (uint32_t) (pos - start);
            if ((status == 0x90 || status == 0x80) && size >= 3)
            {
                if (d.noteEvents.size() >= d.noteEvents.capacity() || d.evPtrs.size() >= d.evPtrs.capacity())
                {
                    dropped.fetch_add (1, std::memory_order_relaxed);
                    continue;
                }
                const bool on = status == 0x90 && raw[2] > 0; // note-on with velocity 0 is a note-off
                clap_event_note_t e {};
                e.header.size = sizeof e;
                e.header.time = t;
                e.header.type = on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
                e.note_id = -1;
                e.port_index = 0;
                e.channel = (int16_t) (raw[0] & 0x0F); // CLAP channels are 0-15 (juce getChannel() is 1-16)
                e.key = (int16_t) raw[1];
                e.velocity = on ? (double) (raw[2] * (1.0f / 127.0f)) : 0.0; // as juce getFloatVelocity()
                d.noteEvents.push_back (e);                // within capacity (checked above)
                d.evPtrs.push_back (&d.noteEvents.back().header); // stable: noteEvents never reallocates
            }
            else if (size <= 3 && status != 0xF0)
            {
                if (d.midiEvents.size() >= d.midiEvents.capacity() || d.evPtrs.size() >= d.evPtrs.capacity())
                {
                    dropped.fetch_add (1, std::memory_order_relaxed);
                    continue;
                }
                clap_event_midi_t e {};
                e.header.size = sizeof e;
                e.header.time = t;
                e.header.type = CLAP_EVENT_MIDI;
                e.port_index = 0;
                std::memcpy (e.data, raw, std::min (sizeof e.data, (size_t) size));
                d.midiEvents.push_back (e);
                d.evPtrs.push_back (&d.midiEvents.back().header);
            }
        }
    }

    void closeDeviceGui (Device& d)
    {
        {
            const juce::SpinLock::ScopedLockType l (d.sinkLock);
            d.toPage = nullptr;
        }
        if (d.guiCreated && d.gui != nullptr && d.plugin != nullptr)
            d.gui->destroy (d.plugin);
        d.guiCreated = false;
    }

    ~Impl()
    {
        *alive = false; // the request_callback lambdas must not touch devices after this
        // order matters: wclap_global_deinit ABORTS while a WCLAP is still open, so plugins are
        // destroyed and modules closed BEFORE the bridge refcount is released
        for (auto& d : devices)
        {
            closeDeviceGui (d);
            if (d.plugin != nullptr)
            {
                d.plugin->stop_processing (d.plugin);
                d.plugin->deactivate (d.plugin);
                d.plugin->destroy (d.plugin);
                d.plugin = nullptr;
            }
        }
        for (auto& [k, m] : modules) closeModule (m);
        modules.clear();
        if (bridgeHeld) { wclapBridgeRelease(); bridgeHeld = false; }
    }

    void* openBundle (const juce::String& key, const juce::File& bundleDir, const juce::File& dataDir,
                      juce::String& why)
    {
        if (auto it = modules.find (key); it != modules.end()) return it->second;
        auto presets = dataDir.getChildFile ("presets");
        auto cache = dataDir.getChildFile ("cache");
        auto var = dataDir.getChildFile ("var");
        // the bridge preopens these WASI dirs, so they must exist before wclap_open_with_dirs
        for (const auto* d : { &presets, &cache, &var })
            d->createDirectory();
        void* m = wclap_open_with_dirs (bundleDir.getFullPathName().toRawUTF8(),
                                        presets.getFullPathName().toRawUTF8(),
                                        cache.getFullPathName().toRawUTF8(),
                                        var.getFullPathName().toRawUTF8());
        char err[512] = {};
        if (m != nullptr && wclap_get_error (m, err, sizeof err)) { why = err; closeModule (m); return nullptr; }
        if (m == nullptr) { why = "wclap_open_with_dirs failed"; return nullptr; }
        modules[key] = m;
        return m;
    }

    // Build the param-value events from rack.json's params map and flush them (host-side param set).
    bool applyParams (Device& d, const juce::var& paramsVar, juce::String& why)
    {
        if (d.params == nullptr || ! paramsVar.isObject()) return true;
        std::vector<clap_event_param_value_t> evs;
        const auto* obj = paramsVar.getDynamicObject();
        const auto& props = obj->getProperties();
        for (int pi = 0; pi < props.size(); ++pi)
        {
            const auto id = props.getName (pi);
            const auto pid = id.toString().getIntValue();
            clap_event_param_value_t e {};
            e.header.size = sizeof e;
            e.header.time = 0;
            e.header.type = CLAP_EVENT_PARAM_VALUE;
            e.param_id = (clap_id) pid;
            e.value = (double) paramsVar[id];
            evs.push_back (e);
        }
        if (evs.empty()) return true;
        clap_input_events_t in { &evs,
            [] (const clap_input_events_t* x) -> uint32_t { return (uint32_t) ((std::vector<clap_event_param_value_t>*) x->ctx)->size(); },
            [] (const clap_input_events_t* x, uint32_t i) -> const clap_event_header_t*
            { return &(*((std::vector<clap_event_param_value_t>*) x->ctx))[i].header; } };
        clap_output_events_t out { nullptr, [] (const clap_output_events_t*, const clap_event_header_t*) { return true; } };
        d.params->flush (d.plugin, &in, &out); // CLAP flush returns void
        return true;
    }

    bool createDevice (Device& d, void* module, const juce::var& devVar, juce::String& why)
    {
        hosts.push_back (std::make_unique<Host> (&d));
        auto& host = *hosts.back();
        const auto* factory = (const clap_plugin_factory_t*) wclap_get_factory (module, CLAP_PLUGIN_FACTORY_ID);
        if (factory == nullptr) { why = "no clap.plugin-factory in bundle " + d.bundleKey; return false; }
        d.pluginId = devVar["plugin"].toString();
        d.plugin = factory->create_plugin (factory, &host.host, d.pluginId.toRawUTF8());
        if (d.plugin == nullptr) { why = "create_plugin failed for " + d.pluginId; return false; }
        if (! d.plugin->init (d.plugin)) { why = "init failed " + d.pluginId; return false; }
        if (! d.plugin->activate (d.plugin, rate, 1, (uint32_t) maxBlock)) { why = "activate failed " + d.pluginId; return false; }
        d.state = (const clap_plugin_state_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_STATE);
        d.params = (const clap_plugin_params_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_PARAMS);
        d.latencyExt = (const clap_plugin_latency_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_LATENCY);
        d.gui = (const clap_plugin_gui_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_GUI);
        d.webview = (const clap_plugin_webview_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_WEBVIEW);
        d.alive = alive;
        // display name from the factory descriptor (the rack UI shows this, not the raw id)
        for (uint32_t di = 0; di < factory->get_plugin_count (factory); ++di)
        {
            const auto* desc = factory->get_plugin_descriptor (factory, di);
            if (desc != nullptr && d.pluginId == juce::String::fromUTF8 (desc->id))
            {
                d.name = juce::String::fromUTF8 (desc->name);
                break;
            }
        }
        if (const auto* ports = (const clap_plugin_audio_ports_t*) d.plugin->get_extension (d.plugin, CLAP_EXT_AUDIO_PORTS))
        {
            const auto nIn = ports->count (d.plugin, true);
            const auto nOut = ports->count (d.plugin, false);
            clap_audio_port_info_t info {};
            if (nIn > 0 && ports->get (d.plugin, 0, true, &info)) d.inChannels = info.channel_count;
            if (nOut > 0 && ports->get (d.plugin, 0, false, &info)) d.outChannels = info.channel_count;
        }
        // all per-block storage, once, here on the message thread (process() never grows it)
        d.inPtrs.assign (d.inChannels, nullptr);
        d.outPtrs.assign (d.outChannels, nullptr);
        d.noteEvents.reserve (kMaxEventsPerBlock);
        d.midiEvents.reserve (kMaxEventsPerBlock);
        d.paramEvents.reserve (kMaxPendingParams);
        d.evPtrs.reserve (kMaxEventsPerBlock + kMaxPendingParams);
        d.plugin->start_processing (d.plugin);
        applyParams (d, devVar["params"], why);
        d.latency = d.latencyExt != nullptr ? d.latencyExt->get (d.plugin) : 0;
        d.scratch.setSize (2, maxBlock);
        renderSilence (d, kSettleFrames); // the Six Sines settle block
        return true;
    }

    // render  of silence in maxBlock-sized chunks: a single process() call must never
    // exceed the block size the plugin was activated with (activate(sr, 1, maxBlock))
    void renderSilence (Device& d, int frames)
    {
        for (int done = 0; done < frames; done += maxBlock)
            renderSilenceChunk (d, std::min (maxBlock, frames - done));
    }

    void renderSilenceChunk (Device& d, int frames)
    {
        clap_audio_buffer_t in {};
        float* inCh[2] = { d.scratch.getWritePointer (0), d.scratch.getWritePointer (1) };
        in.channel_count = 2;
        in.data32 = inCh;
        clap_audio_buffer_t out {};
        float* outCh[2] = { d.scratch.getWritePointer (0), d.scratch.getWritePointer (1) };
        out.channel_count = 2;
        out.data32 = outCh;
        clap_input_events_t inEv { nullptr,
            [] (const clap_input_events_t*) -> uint32_t { return 0; },
            [] (const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; } };
        clap_output_events_t outEv { nullptr, [] (const clap_output_events_t*, const clap_event_header_t*) { return true; } };
        clap_process_t pr {};
        pr.steady_time = d.steady;
        pr.frames_count = (uint32_t) frames;
        pr.audio_inputs = &in;
        pr.audio_inputs_count = 1;
        pr.audio_outputs = &out;
        pr.audio_outputs_count = 1;
        pr.in_events = &inEv;
        pr.out_events = &outEv;
        d.scratch.clear();
        d.plugin->process (d.plugin, &pr);
        d.steady += frames;
    }

    // One process() chunk of one device: in -> out (separate buffers; in-place is not assumed). The
    // channel-pointer arrays are the device's own, sized at create: no allocation here. Channels past
    // the second all point at the left buffer, as before.
    void runDevice (Device& d, const float* inL, const float* inR, float* outL, float* outR, int frames,
                    const std::vector<clap_event_header_t*>& events) noexcept
    {
        clap_audio_buffer_t in {};
        clap_audio_buffer_t* inPtr = nullptr;
        if (inL != nullptr && ! d.inPtrs.empty())
        {
            std::fill (d.inPtrs.begin(), d.inPtrs.end(), inL);
            if (d.inPtrs.size() > 1) d.inPtrs[1] = inR;
            in.channel_count = (uint32_t) d.inPtrs.size();
            in.data32 = const_cast<float**> (d.inPtrs.data());
            inPtr = &in;
        }
        clap_audio_buffer_t out {};
        std::fill (d.outPtrs.begin(), d.outPtrs.end(), outL);
        if (d.outPtrs.size() > 1) d.outPtrs[1] = outR;
        out.channel_count = (uint32_t) d.outPtrs.size();
        out.data32 = d.outPtrs.data();
        clap_input_events_t inEv { (void*) &events,
            [] (const clap_input_events_t* x) -> uint32_t { return (uint32_t) ((std::vector<clap_event_header_t*>*) x->ctx)->size(); },
            [] (const clap_input_events_t* x, uint32_t i) -> const clap_event_header_t*
            { return (*((std::vector<clap_event_header_t*>*) x->ctx))[i]; } };
        clap_output_events_t outEv { nullptr, [] (const clap_output_events_t*, const clap_event_header_t*) { return true; } };
        clap_process_t pr {};
        pr.steady_time = d.steady;
        pr.frames_count = (uint32_t) frames;
        pr.audio_inputs = inPtr;
        pr.audio_inputs_count = inPtr != nullptr ? 1 : 0;
        pr.audio_outputs = &out;
        pr.audio_outputs_count = 1;
        pr.in_events = &inEv;
        pr.out_events = &outEv;
        d.plugin->process (d.plugin, &pr);
        d.steady += frames;
    }
};

WclapRack::WclapRack() : impl_ (std::make_unique<Impl>()) {}
WclapRack::~WclapRack() { unload(); }

WclapRack::LoadResult WclapRack::load (const juce::File& rackDir, const juce::File& dataDir,
                                       double sampleRate, int maxBlock)
{
    unload();
    LoadResult r;
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    auto& s = *impl_;
    const juce::ScopedLock sl (s.lock);
    if (! s.bridgeHeld)
    {
        if (! wclapBridgeAcquire (r.detail)) return r;   // wclap_global_init on first use, shared with WclapEngine
        s.bridgeHeld = true;
    }
    s.rate = sampleRate;
    s.maxBlock = std::max (64, maxBlock);
    s.chain.setSize (2, s.maxBlock);
    s.dropped = 0;

    const auto rackFile = rackDir.getChildFile ("rack.json");
    const auto manifestFile = rackDir.getChildFile ("MANIFEST.json");
    if (! rackFile.existsAsFile() || ! manifestFile.existsAsFile())
    {
        r.detail = "not a wclap-rack bundle (no rack.json / MANIFEST.json)";
        return r;
    }
    auto rack = juce::JSON::parse (rackFile);
    auto manifest = juce::JSON::parse (manifestFile);
    if (! rack.isObject() || ! manifest.isObject()) { r.detail = "rack.json / MANIFEST.json not objects"; return r; }
    if (rack["format"].toString() != "wclap-rack") { r.detail = "rack.format is not wclap-rack"; return r; }
    s.rackJson = rack;
    s.rackDir = rackDir;
    rackName_ = rack["name"].toString();

    // sha256-verify each bundle's module.wasm against the MANIFEST before opening
    auto verifyBundle = [&] (const juce::String& key, juce::String& why) -> bool
    {
        const auto entry = manifest[juce::Identifier (key)];
        const auto sha = entry["sha256"].toString();
        const auto wasm = rackDir.getChildFile ("bundles").getChildFile (key).getChildFile ("module.wasm");
        if (! wasm.existsAsFile()) { why = "missing bundles/" + key + "/module.wasm"; return false; }
        juce::MemoryBlock mb;
        if (! wasm.loadFileAsData (mb)) { why = "cannot read module.wasm for " + key; return false; }
        const auto hex = sha256mini::hex (mb.getData(), mb.getSize());
        if (sha.isNotEmpty() && juce::String (hex) != sha) { why = "sha256 mismatch for bundle " + key; return false; }
        return true;
    };

    // source first (if any), then devices in order
    std::vector<std::pair<juce::var, bool>> plan; // (device var, isSource)
    if (rack["source"].isObject()) plan.emplace_back (rack["source"], true);
    if (rack["devices"].isArray())
        for (const auto& d : *rack["devices"].getArray())
            plan.emplace_back (d, false);

    for (auto& [devVar, isSource] : plan)
    {
        s.devices.emplace_back();
        Device& d = s.devices.back();
        d.bundleKey = devVar["bundle"].toString();
        d.isSource = isSource;
        d.bypassed = devVar["on"].isBool() && ! (bool) devVar["on"];
        juce::String why;
        if (! verifyBundle (d.bundleKey, why)) { r.detail = why; return r; }
        const auto bundleDir = rackDir.getChildFile ("bundles").getChildFile (d.bundleKey);
        void* module = s.openBundle (d.bundleKey, bundleDir, dataDir.getChildFile (d.bundleKey), why);
        if (module == nullptr) { r.detail = why; return r; }
        if (! s.createDevice (d, module, devVar, why)) { r.detail = why; return r; }
        deviceNames_.push_back (d.name.isNotEmpty() ? d.name : d.pluginId);
        deviceIds_.push_back (d.pluginId);
        deviceSource_.push_back (isSource);
        deviceBypassed_.push_back (d.bypassed);
    }

    s.hasSource = rack["source"].isObject();
    latencySum_ = s.sumLatency();

    loaded_ = true;
    generation_.fetch_add (1);
    r.ok = true;
    r.numDevices = (int) s.devices.size();
    r.hasSource = s.hasSource;
    r.loadMs = juce::Time::getMillisecondCounterHiRes() - t0;
    return r;
}

bool WclapRack::reactivate (double sampleRate, int maxBlock)
{
    // state carries over only via saveState/loadState; a fresh rate re-creates the plugins
    juce::MemoryBlock state;
    const bool had = saveState (state);
    const juce::ScopedLock sl (impl_->lock);
    for (auto& d : impl_->devices) impl_->closeDeviceGui (d); // guest instances are re-created below
    generation_.fetch_add (1);
    impl_->rate = sampleRate;
    impl_->maxBlock = std::max (64, maxBlock);
    impl_->chain.setSize (2, impl_->maxBlock);
    for (auto& d : impl_->devices)
    {
        if (d.plugin == nullptr) continue;
        d.plugin->stop_processing (d.plugin);
        d.plugin->deactivate (d.plugin);
        if (! d.plugin->activate (d.plugin, sampleRate, 1, (uint32_t) impl_->maxBlock)) return false;
        d.plugin->start_processing (d.plugin);
        d.scratch.setSize (2, impl_->maxBlock);
        d.steady = 0;
        impl_->renderSilence (d, kSettleFrames);
    }
    if (had && state.getSize() > 0) loadState (state.getData(), state.getSize());
    latencySum_ = impl_->sumLatency(); // a guest may report a different latency at a new rate
    return true;
}

void WclapRack::unload()
{
    const juce::ScopedLock sl (impl_->lock);
    auto& s = *impl_;
    // destroy plugins and close modules BEFORE releasing the bridge (deinit aborts otherwise)
    for (auto& d : s.devices)
    {
        s.closeDeviceGui (d);
        if (d.plugin != nullptr)
        {
            d.plugin->stop_processing (d.plugin);
            d.plugin->deactivate (d.plugin);
            d.plugin->destroy (d.plugin);
            d.plugin = nullptr;
        }
    }
    s.devices.clear();
    s.hosts.clear();
    for (auto& [k, m] : s.modules) Impl::closeModule (m);
    s.modules.clear();
    if (s.bridgeHeld) { wclapBridgeRelease(); s.bridgeHeld = false; }
    impl_->rackJson = juce::var();
    impl_->rackDir = juce::File();
    loaded_ = false;
    generation_.fetch_add (1);
    rackName_.clear();
    deviceNames_.clear();
    deviceIds_.clear();
    deviceSource_.clear();
    deviceBypassed_.clear();
    latencySum_ = 0;
}

void WclapRack::process (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    if (! loaded_) { buffer.clear(); return; }
    auto& s = *impl_;
    // Hold the lock for the WHOLE process() call: load/unload/state run on the message thread and
    // destroy plugins + close modules under the same lock. Try-lock: behind a load, render silence
    // rather than wait (same discipline as WclapEngine).
    juce::ScopedTryLock tl (s.lock);
    if (! tl.isLocked()) { buffer.clear(); return; }

    // No allocation or free below this line (synthis-uhm.19): every container used here was sized
    // on the message thread, and pushWithinCapacity drops rather than grows.
    const int total = buffer.getNumSamples();
    if (total <= 0 || buffer.getNumChannels() < 1) return;
    auto* src = s.hasSource && ! s.devices.empty() ? &s.devices[0] : nullptr;

    // Flush queued param sets (queueParam, message or audio thread) into per-device PARAM_VALUE
    // events at time 0 of this block. Drained here, under the rack lock, so a queueParam racing
    // this call lands in the next block instead of being lost mid-flight.
    for (auto& d : s.devices)
        s.drainParams (d);

    // The source renders from MIDI events, not audio input. Clear BEFORE taking the write pointers:
    // juce::AudioBuffer::clear() sets an is-clear flag that only getWritePointer() resets, so the
    // other order leaves a buffer the host and JUCE treat as silent even after the source wrote it.
    if (src != nullptr) buffer.clear();
    float* L = buffer.getWritePointer (0);
    float* R = buffer.getNumChannels() > 1 ? buffer.getWritePointer (1) : L;

    // A device may not be handed more frames than it was activated with (activate(rate, 1, maxBlock)):
    // a host block longer than that runs in maxBlock chunks. Param sets go into the first chunk.
    for (int start = 0; start < total; start += s.maxBlock)
    {
        const int n = std::min (s.maxBlock, total - start);
        const bool first = start == 0;

        if (src != nullptr)
        {
            s.buildSourceEvents (*src, midi, start, n, total, first);
            s.runDevice (*src, nullptr, nullptr, L + start, R + start, n, src->evPtrs);
        }

        // effects in series, ping-ponging between the host buffer and the rack's chain buffer
        float* curL = L + start;
        float* curR = R + start;
        float* nextL = s.chain.getWritePointer (0);
        float* nextR = s.chain.getWritePointer (1);
        for (auto& d : s.devices)
        {
            if (d.isSource || d.bypassed) continue;
            d.evPtrs.clear();
            if (first)
                for (auto& e : d.paramEvents)
                    if (! pushWithinCapacity (d.evPtrs, &e.header)) s.dropped.fetch_add (1, std::memory_order_relaxed);
            s.runDevice (d, curL, curR, nextL, nextR, n, d.evPtrs);
            std::swap (curL, nextL);
            std::swap (curR, nextR);
        }
        // copy back if the chain ended in the chain buffer
        if (curL != L + start)
        {
            std::memcpy (L + start, curL, sizeof (float) * (size_t) n);
            if (R != L) std::memcpy (R + start, curR, sizeof (float) * (size_t) n);
        }
    }
}

uint32_t WclapRack::droppedEvents() const noexcept
{
    return impl_->dropped.load (std::memory_order_relaxed);
}

bool WclapRack::saveState (juce::MemoryBlock& dest)
{
    const juce::ScopedLock sl (impl_->lock);
    juce::Array<juce::var> devs;
    for (size_t i = 0; i < impl_->devices.size(); ++i)
    {
        auto& d = impl_->devices[i];
        juce::MemoryBlock st;
        if (d.state != nullptr)
        {
            Mem m; m.out = &st;
            clap_ostream_t os { &m, [] (const clap_ostream_t* s, const void* p, uint64_t n) -> int64_t
                { ((Mem*) s->ctx)->out->append (p, (size_t) n); return (int64_t) n; } };
            if (! d.state->save (d.plugin, &os)) continue;
        }
        auto* o = new juce::DynamicObject();
        o->setProperty ("index", (int) i);
        o->setProperty ("state", juce::Base64::toBase64 (st.getData(), st.getSize()));
        devs.add (juce::var (o));
    }
    // The saved rack document carries the CURRENT bypass flags, so a toggled device stays
    // bypassed when the preset/session is reloaded.
    juce::var rackOut = impl_->rackJson.isVoid() ? juce::var (new juce::DynamicObject()) : impl_->rackJson;
    if (rackOut.isObject() && ! impl_->devices.empty())
    {
        auto copy = juce::JSON::parse (juce::JSON::toString (rackOut)); // deep copy
        const size_t off = impl_->hasSource ? 1 : 0; // devices[] in the doc excludes the source
        auto withOnFlag = [] (const juce::var& obj, bool on) // juce::var chained []= does not compile; copy the object
        {
            auto* out = new juce::DynamicObject();
            if (auto* o = obj.getDynamicObject())
                for (const auto& p : o->getProperties())
                    out->setProperty (p.name, p.value);
            out->setProperty ("on", on);
            return juce::var (out);
        };
        if (auto* rootObj = copy.getDynamicObject())
            for (size_t i = 0; i < impl_->devices.size(); ++i)
            {
                const bool on = ! impl_->devices[i].bypassed;
                if (impl_->devices[i].isSource)
                {
                    if (copy["source"].isObject())
                        rootObj->setProperty ("source", withOnFlag (copy["source"], on));
                }
                else if (auto* devs = copy["devices"].getArray())
                {
                    const size_t arr = i - off;
                    if (arr < (size_t) devs->size() && (*devs)[(int) arr].isObject())
                        devs->set ((int) arr, withOnFlag ((*devs)[(int) arr], on));
                }
            }
        rackOut = copy;
    }
    juce::DynamicObject* root = new juce::DynamicObject();
    root->setProperty ("rack", rackOut);
    root->setProperty ("devices", devs);
    const auto json = juce::JSON::toString (juce::var (root));
    dest.reset();
    dest.append (json.toRawUTF8(), json.getNumBytesAsUTF8());
    return true;
}

bool WclapRack::loadState (const void* data, size_t size)
{
    const juce::ScopedLock sl (impl_->lock);
    const auto v = juce::JSON::parse (juce::String::fromUTF8 ((const char*) data, (int) size));
    if (! v.isObject()) return false;
    const auto devs = v["devices"];
    if (! devs.isArray()) return false;
    bool any = false;
    for (const auto& dv : *devs.getArray())
    {
        const int index = (int) dv["index"];
        if (index < 0 || (size_t) index >= impl_->devices.size()) continue;
        auto& d = impl_->devices[(size_t) index];
        if (d.state == nullptr) continue;
        juce::MemoryBlock st;
        {
            juce::MemoryOutputStream mos (st, false);
            juce::Base64::convertFromBase64 (mos, dv["state"].toString());
            mos.flush();
        }
        Mem m; m.in = (const char*) st.getData(); m.size = st.getSize();
        clap_istream_t is { &m, [] (const clap_istream_t* s, void* p, uint64_t n) -> int64_t
            { auto* mm = (Mem*) s->ctx;
              const auto k = std::min<size_t> ((size_t) n, mm->size - mm->rd);
              std::memcpy (p, mm->in + mm->rd, k); mm->rd += k; return (int64_t) k; } };
        if (d.state->load (d.plugin, &is)) { impl_->renderSilence (d, kSettleFrames); any = true; }
    }
    latencySum_ = impl_->sumLatency(); // a loaded patch may change a guest's latency (e.g. lookahead)
    return any;
}

juce::String WclapRack::deviceName (int index) const
{
    return (index >= 0 && (size_t) index < deviceNames_.size()) ? deviceNames_[(size_t) index] : juce::String();
}
juce::String WclapRack::devicePluginId (int index) const
{
    return (index >= 0 && (size_t) index < deviceIds_.size()) ? deviceIds_[(size_t) index] : juce::String();
}
juce::File WclapRack::deviceBundleDir (int index) const
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || index < 0 || (size_t) index >= impl_->devices.size()) return {};
    return impl_->rackDir.getChildFile ("bundles").getChildFile (impl_->devices[(size_t) index].bundleKey);
}
bool WclapRack::deviceIsSource (int index) const
{
    return (index >= 0 && (size_t) index < deviceSource_.size()) && deviceSource_[(size_t) index];
}
bool WclapRack::deviceBypassed (int index) const
{
    return (index >= 0 && (size_t) index < deviceBypassed_.size()) && deviceBypassed_[(size_t) index];
}

void WclapRack::setDeviceBypassed (int index, bool bypassed)
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || index < 0 || (size_t) index >= impl_->devices.size()) return;
    auto& d = impl_->devices[(size_t) index];
    if (d.bypassed == bypassed) return;
    d.bypassed = bypassed;
    deviceBypassed_[(size_t) index] = bypassed;
    // a bypassed device is skipped entirely in process(), so its latency leaves the sum; the
    // processor passes the new sum to the DAW (KromosynthAudioProcessor::rackSetDeviceBypassed)
    latencySum_ = impl_->sumLatency();
}

// ── per-device parameters ────────────────────────────────────────────────────────────────────────────

int WclapRack::numParams (int device)
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || device < 0 || (size_t) device >= impl_->devices.size()) return -1;
    auto& d = impl_->devices[(size_t) device];
    return d.params != nullptr ? (int) d.params->count (d.plugin) : -1;
}

bool WclapRack::paramInfo (int device, int paramIndex, ParamInfo& out)
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || device < 0 || (size_t) device >= impl_->devices.size()) return false;
    auto& d = impl_->devices[(size_t) device];
    if (d.params == nullptr) return false;
    clap_param_info_t info {};
    if (! d.params->get_info (d.plugin, (uint32_t) paramIndex, &info)) return false;
    out.id = info.id;
    out.name = juce::String::fromUTF8 (info.name);
    out.minValue = info.min_value;
    out.maxValue = info.max_value;
    out.defaultValue = info.default_value;
    out.hidden = (info.flags & CLAP_PARAM_IS_HIDDEN) != 0;
    out.readOnly = (info.flags & CLAP_PARAM_IS_READONLY) != 0;
    out.stepped = (info.flags & CLAP_PARAM_IS_STEPPED) != 0;
    return true;
}

bool WclapRack::paramValue (int device, juce::uint32 id, double& out)
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || device < 0 || (size_t) device >= impl_->devices.size()) return false;
    auto& d = impl_->devices[(size_t) device];
    return d.params != nullptr && d.params->get_value (d.plugin, (clap_id) id, &out);
}

void WclapRack::queueParam (int device, juce::uint32 id, double value)
{
    // Try-lock: called from the audio thread (MIDI CC mapping), and behind a load/unload the queued
    // value is moot anyway — dropping beats waiting on the message thread.
    juce::ScopedTryLock tl (impl_->lock);
    if (! tl.isLocked() || ! loaded_ || device < 0 || (size_t) device >= impl_->devices.size()) return;
    auto& d = impl_->devices[(size_t) device];
    const juce::SpinLock::ScopedLockType l (d.paramLock);
    if (d.pendingCount < d.pendingParams.size())
        d.pendingParams[d.pendingCount++] = { (clap_id) id, value };
    else
        impl_->dropped.fetch_add (1, std::memory_order_relaxed); // full until the next process() drains it
}

// ── one device's own editor page (rack device overlay) ──────────────────────────────────────────────

WclapRack::GuiOpenResult WclapRack::guiOpen (int device, PageSink toPage)
{
    GuiOpenResult r;
    const juce::ScopedLock sl (impl_->lock);
    auto& s = *impl_;
    if (! loaded_ || device < 0 || (size_t) device >= s.devices.size())
    { r.detail = "no such device / rack not loaded"; return r; }
    auto& d = s.devices[(size_t) device];
    if (d.gui == nullptr || d.webview == nullptr) { r.detail = "the guest has no clap.gui / clap.webview"; return r; }
    if (d.guiCreated) { d.gui->destroy (d.plugin); d.guiCreated = false; }
    {
        const juce::SpinLock::ScopedLockType l (d.sinkLock);
        d.toPage = nullptr;
    }

    // get_uri before anything else: clap.webview says the host must call it before messages flow.
    char uri[1024] = {};
    const auto n = d.webview->get_uri (d.plugin, uri, (uint32_t) sizeof (uri));
    if (n <= 0 || n > (int32_t) sizeof (uri)) { r.detail = "get_uri failed (" + juce::String (n) + ")"; return r; }
    r.uri = juce::String::fromUTF8 (uri);

    if (! d.gui->is_api_supported (d.plugin, CLAP_WINDOW_API_WEBVIEW, false))
    { r.detail = "gui api \"webview\" not supported"; return r; }

    {
        const juce::SpinLock::ScopedLockType l (d.sinkLock);
        d.toPage = std::move (toPage);
    }
    if (! d.gui->create (d.plugin, CLAP_WINDOW_API_WEBVIEW, false))
    {
        const juce::SpinLock::ScopedLockType l (d.sinkLock);
        d.toPage = nullptr;
        r.detail = "gui create(webview) failed";
        return r;
    }
    d.guiCreated = true;
    uint32_t w = 0, h = 0;
    if (d.gui->get_size (d.plugin, &w, &h)) { r.width = w; r.height = h; }
    r.ok = true;
    return r;
}

void WclapRack::guiClose (int device)
{
    const juce::ScopedLock sl (impl_->lock);
    if (! loaded_ || device < 0 || (size_t) device >= impl_->devices.size()) return;
    impl_->closeDeviceGui (impl_->devices[(size_t) device]);
}

bool WclapRack::guiReceive (int device, const void* data, size_t size)
{
    // Message thread, like unload: no lock needed against teardown, the bridge serialises the call.
    if (! loaded_ || device < 0 || (size_t) device >= impl_->devices.size() || size == 0) return false;
    auto& d = impl_->devices[(size_t) device];
    if (! d.guiCreated || d.webview == nullptr || d.plugin == nullptr) return false;
    return d.webview->receive (d.plugin, data, (uint32_t) size);
}

void WclapRack::guiService()
{
    // Message thread, like unload — no lock: the device vector is only mutated on this thread, and
    // the bridge serialises the guest call itself. Runs due request_callback work for every device.
    if (! loaded_) return;
    for (auto& d : impl_->devices)
        if (d.mainThreadWanted.exchange (false) && d.plugin != nullptr)
            d.plugin->on_main_thread (d.plugin);
}

#endif // KROMOSYNTH_HAS_WCLAP
