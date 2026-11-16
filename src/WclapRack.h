// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
// WclapRack — a wclap-rack BUNDLE as one engine of the Synth.is plugin: an optional source instrument
// plus a serial chain of WCLAP audio effects, hosted through the wclap-bridge (same Wasmtime as
// WclapEngine/FaustEngine). A rack bundle therefore becomes a plugin PRESET: the session stores the
// rack document plus every device's clap.state, and setStateInformation restores the whole rack.
//
// Bundle layout on disk (the extracted form of a .wclap-rack.tar.gz — the web/test-host form):
//   <rackdir>/rack.json            the wclap-rack document (source + devices)
//   <rackdir>/MANIFEST.json        { key: { path, sha256 of module.wasm } }
//   <rackdir>/bundles/<key>/       extracted WCLAP bundle dirs (module.wasm, ui/, …)
// The MANIFEST sha256 of each bundles/<key>/module.wasm is verified before opening; a mismatch is a
// load failure (spec: hosts MUST refuse).
//
// Compiled only with -DSYNTHIS_WCLAP_HOST=ON (cmake/WclapBridge.cmake). Threads: load/saveState/
// loadState/unload/reactivate/setDeviceBypassed on the message thread with the processor suspended or
// under the rack lock; process() on the audio thread, try-locked like WclapEngine (silence rather than
// wait).
//
// Realtime semantics follow the spec: devices run serially in process(), frames are NOT dropped; the
// summed clap.latency of the active devices is reported upward via reportedLatency() so the host/DAW
// can compensate (the processor passes it to setLatencySamples). No restore()-style resets exist
// natively — each device is its own plugin instance.
//
// process() neither allocates nor frees (synthis-uhm.19): every per-block buffer is sized on the
// message thread at load/reactivate. Capacities: kMaxEventsPerBlock note/MIDI events into the source
// per block, kMaxPendingParams queued parameter sets per device between two blocks; beyond those,
// events are dropped and counted (droppedEvents()), never grown. A host block longer than the block
// the devices were activated with is processed in chunks of at most that size (CLAP forbids more).

#pragma once

#if KROMOSYNTH_HAS_WCLAP

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

#include <atomic>
#include <memory>
#include <vector>

#include "WclapGuiHost.h"

class WclapRack
{
public:
    WclapRack();
    ~WclapRack();

    struct LoadResult
    {
        bool ok = false;
        juce::String detail;       ///< why not
        int numDevices = 0;        ///< source (if any) + effects, bypassed included
        bool hasSource = false;
        double loadMs = 0.0;
    };

    /** @param rackDir  a wclap-rack bundle directory (rack.json + MANIFEST.json + bundles/<key>/)
        @param dataDir  writable; per-bundle presets/, cache/, var/ are created under it */
    LoadResult load (const juce::File& rackDir, const juce::File& dataDir,
                     double sampleRate, int maxBlock);

    bool reactivate (double sampleRate, int maxBlock);
    void unload();
    bool isLoaded() const noexcept { return loaded_.load(); }

    /** buffer holds the input audio (or is ignored when the rack has a source); after the call it
        holds the rack output. MIDI becomes CLAP note/midi events for the SOURCE device only. */
    void process (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi);

    /** Preset blob: JSON { rack: <rack.json>, devices: [ { index, state: base64 } ] }. */
    bool saveState (juce::MemoryBlock& dest);
    bool loadState (const void* data, size_t size);

    int numDevices() const noexcept { return (int) deviceNames_.size(); }
    juce::String deviceName (int index) const;        ///< the guest's display name (descriptor), fallback plugin id
    juce::String devicePluginId (int index) const;
    juce::File deviceBundleDir (int index) const;      ///< bundles/<key>/ — the device view serves its ui/ from here
    bool deviceIsSource (int index) const;
    bool deviceBypassed (int index) const;
    /** Runtime bypass toggle (the shell's device-line on/off). Message thread. process() skips
        bypassed devices; the change is written into the saved rack document by saveState. */
    void setDeviceBypassed (int index, bool bypassed);

    /** Sum of clap.latency over active (not bypassed) devices, re-read from the guests after load,
        reactivate, loadState and every bypass change. Message thread to keep it current; any thread to read. */
    uint32_t reportedLatency() const noexcept { return latencySum_.load (std::memory_order_relaxed); }

    /** Note/MIDI events and queued parameter sets dropped because a block exceeded the fixed
        capacities above (process() never grows its storage). Diagnostic; any thread. */
    uint32_t droppedEvents() const noexcept;

    juce::String rackName() const { return rackName_; }

    // ── per-device parameters (editor sliders, MIDI CC mapping, host automation later) ──────────────
    struct ParamInfo
    {
        juce::uint32 id = 0;
        juce::String name;
        double minValue = 0, maxValue = 1, defaultValue = 0;
        bool hidden = false, readOnly = false, stepped = false;
    };
    /** Message thread (takes the rack lock). -1 when the device has no clap.params. */
    int numParams (int device);
    bool paramInfo (int device, int paramIndex, ParamInfo& out);
    bool paramValue (int device, juce::uint32 id, double& out);
    /** Message OR audio thread; delivered as CLAP_EVENT_PARAM_VALUE at the start of the next process(). */
    void queueParam (int device, juce::uint32 id, double value);

    // ── one device's own editor page (rack device overlay) ───────────────────────────────────────────
    // Same clap.webview relay as WclapEngine's gui (see WclapEngine.h): the guest's ui/ page talks to
    // the device through WclapGuiHost, and WclapEngineView renders the page. Message thread only,
    // except the PageSink, which may be called from the audio thread and must only queue.
    using PageSink = WclapGuiHost::PageSink;
    using GuiOpenResult = WclapGuiHost::GuiOpenResult;
    GuiOpenResult guiOpen (int device, PageSink toPage);
    void guiClose (int device);
    bool guiReceive (int device, const void* data, size_t size);
    /** Runs due guest main-thread callbacks for every device. Cheap when nothing is due. */
    void guiService();
    /** Bumped on load / unload / reactivate: a view built for an older generation is stale. */
    int generation() const noexcept { return generation_.load(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_ { false };
    std::atomic<int> generation_ { 0 };
    juce::String rackName_;
    std::vector<juce::String> deviceNames_;
    std::vector<juce::String> deviceIds_;
    std::vector<bool> deviceSource_, deviceBypassed_;
    std::atomic<uint32_t> latencySum_ { 0 };
};

#endif // KROMOSYNTH_HAS_WCLAP
