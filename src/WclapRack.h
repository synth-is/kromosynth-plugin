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
// Compiled only with -DSYNTHIS_WCLAP_HOST=ON (cmake/WclapBridge.cmake); the shipping build never sees
// this file. Threads: load/saveState/loadState/unload on the message thread with the processor
// suspended; process() on the audio thread, try-locked like WclapEngine (silence rather than wait).
//
// Realtime semantics follow the spec: devices run serially in process(), frames are NOT dropped; the
// summed clap.latency of the active devices is reported upward via reportedLatency() so the host/DAW
// can compensate. No restore()-style resets exist natively — each device is its own plugin instance.

#pragma once

#if KROMOSYNTH_HAS_WCLAP

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

#include <atomic>
#include <memory>
#include <vector>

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
    juce::String deviceName (int index) const;
    bool deviceIsSource (int index) const;
    bool deviceBypassed (int index) const;

    /** Sum of clap.latency over active devices (the source counts when it has audio output). */
    uint32_t reportedLatency() const noexcept { return latencySum_; }

    juce::String rackName() const { return rackName_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_ { false };
    juce::String rackName_;
    std::vector<juce::String> deviceNames_;
    std::vector<bool> deviceSource_, deviceBypassed_;
    uint32_t latencySum_ = 0;
};

#endif // KROMOSYNTH_HAS_WCLAP
