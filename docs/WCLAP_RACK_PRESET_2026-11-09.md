# Rack bundles as plugin presets (WclapRack, synthis-et4 follow-up)

2026-11-09, laptop session. A wclap-rack bundle (see `~/Developer/apps/WCLAP/wclap-rack/SPEC.md`)
can now be one engine of the Synth.is plugin, so a whole rack — optional source instrument plus a
serial chain of WCLAP effects — loads as a single instrument and its state rides in the plugin's
session like any other preset.

## Layout on disk

An instrument library entry whose folder is an **extracted** rack bundle:

```
<id>/rack.json                 the wclap-rack document (source + devices)
<id>/MANIFEST.json             { key: { path, sha256 of module.wasm } }
<id>/bundles/<key>/module.wasm extracted WCLAP bundle dirs (+ ui/, LICENSE, …)
```

`InstrumentLibrary::resolve` returns `Kind::wclapRack` for such a folder (checked before the
`instrument.wclap` probe). MANIFEST sha256 of each `bundles/<key>/module.wasm` is verified before
opening (vendored SHA-256 in WclapRack.cpp — juce_cryptography is deliberately not linked, see
`hashFile` in PluginProcessor.cpp); a mismatch fails the load.

## Code

- `src/WclapRack.{h,cpp}` — the engine, behind `-DSYNTHIS_WCLAP_HOST=ON`. One `wclap_open_with_dirs` per
  bundle (cached by key), one `clap_plugin` per device (source first when present), activate +
  param flush from rack.json + the Six Sines settle block, all mirroring WclapEngine.cpp.
  `process()` runs the source from MIDI events (no audio inputs) then each non-bypassed device
  serially into scratch buffers; try-locked like WclapEngine (silence rather than wait behind a
  state save). Realtime semantics per spec: no frames dropped; `reportedLatency()` sums the active
  devices' `clap.latency` for the host to compensate.
  `saveState`/`loadState` = JSON `{ rack: <rack.json>, devices: [{ index, state: base64 }] }` —
  that blob is the preset.
- `src/PluginProcessor.{h,cpp}` — `Active::wclapRack`, `wclapRack_`, `kStateWclapRack` /
  `pendingWclapRackState_`, load branch (mirrors the wclap branch, data dir `wclap-rack-data/<id>`),
  process dispatch, unload paths.
- `src/CMakeLists.txt` — sources added under `SYNTHIS_WCLAP_HOST`.

## Verification tonight

- `WclapRack.cpp` and `InstrumentLibrary.cpp` pass `clang++ -fsyntax-only` against the vendored
  JUCE + clap + wclap-bridge headers (0 errors). The vendored SHA-256 matches the `abc`/empty
  vectors. `PluginProcessor.cpp` shows 0 rack-related errors under the same ad-hoc flags (the 10
  remaining errors are pre-existing KROMOSYNTH_* macro mismatches from the ad-hoc defines, in
  untouched code — the real gate is the CMake build with generated AppConfig, not done tonight).
- Full plugin build + a headless render-vs-JS-fingerprint comparison (wclap-probe style) is the
  remaining proof step — needs the bridge built on this machine (Studio has it).

## Not done yet

- Editor UI for racks (per-device panels in WclapEngineView's style) — the audio/preset path is
  complete; the UI is presentation only.
- The burst-side exporter that turns a qvq rack genome into a rack bundle directory (the "save from
  Synth.is" hop), and openDAW-side import (schema mapping is in wclap-rack SPEC.md §6).
- Companion piece shipped in the same session: `@kromosynth/strudel-rack`
  (kromosynth-composing/packages/strudel-rack) — loads a rack bundle in Strudel as
  `note("c3").s("wclap-rack").rack("<bundle.tar.gz>")`, verified live in Chrome.

## Field report 2026-11-09 (Standalone app): two bugs found and fixed

- "sampled" label: the shell page mapped every non-faust kind to "sampled"
  (PluginEditor.cpp kind mapping lacked wclapRack; ShellPage.h label too). Now: wclap-rack -> "rack".
- "wclap_open_with_dirs failed": WclapRack never called wclap_global_init — the bridge's
  process-wide Wasmtime engine was only initialised by WclapEngine, so opening a rack without a
  prior single-WCLAP engine failed (\ bridge prints "WASM engine not configured"). Fixed by
  sharing the refcount: wclapBridgeAcquire/Release now live at global scope in WclapEngine.cpp,
  declared in WclapEngine.h, used by WclapRack too. Also: the bridge preopens the WASI
  presets/cache/var dirs, so they are createDirectory()-ed before wclap_open_with_dirs.
  Reproduced and verified headlessly against build/stage1's libkromosynth_wclap_bridge.a +
  libwasmtime.a: without global_init the open returns null; with it, handle + factory resolve.

## Field report 2026-11-09 (cont.): audio-thread EXC_BAD_ACCESS in the bridge buffer copy

lldb bt: audio IOThread -> WclapRack::process -> bridge pluginProcess -> memmove from ~0x200.
Root causes fixed in WclapRack.cpp:

- renderSilence() issued ONE process() of kSettleFrames=512 regardless of the block size the
  plugin was activated with (wclapBlock_ = the host block, can be < 512) — plugins sized their
  internals for maxBlock and overflowed them at settle -> the heap corruption seen in the first
  crash report. Now chunked at maxBlock (renderSilenceChunk), as WclapEngine::renderBlocks does.
- process() released the lock immediately after tryEnter (ScopedUnlock) and then ran unlocked —
  a concurrent load/unload on the message thread could destroy plugins mid-process. Now
  ScopedTryLock holds the lock for the whole call (silence if busy), same discipline as WclapEngine.
- runDevice now sizes the channel-pointer arrays from each device's clap.audio-ports channel
  counts (read at create) instead of hardcoding 2, and keeps the input array alive for the call.

Headless probe (bridge libs from build/stage1) runs the identical sequence clean under
MallocScribble, incl. source with audio_inputs_count=0.

## Rack device UI + parameter control (2026-11-09, later)

The shell's instrument list gives a wclap-rack entry an expandable "devices" toggle: one line per
plugin in the rack (name from the CLAP descriptor, source/off badges). Loading a rack auto-expands
its lines once.

- Clicking a device line (or its "ui" button) opens THAT plugin's own editor page over the whole
  plugin view: a native WclapEngineView (WKWebView serving the bundle's ui/ over clap.webview) with
  an X button in a 30 px strip above it (native webviews can't overlap, so the shell's webview gets a
  zero rectangle while the overlay is up). One device at a time; closing (X or loading another
  instrument) emits `rackDeviceClosed` to the page. WclapEngineView now takes any WclapGuiHost
  (new src/WclapGuiHost.h) — WclapEngine and a per-device WclapRack adapter both implement it.
  WclapRack grew per-device guiOpen/guiClose/guiReceive/guiService (clap.gui webview api +
  clap.webview relay through a per-device host extension, request_callback -> on_main_thread).
- Each line's "params" expands sliders for the device's CLAP params (numParams/paramInfo/paramValue,
  set via queueParam -> CLAP_EVENT_PARAM_VALUE at the next process() start). Each param has a "cc"
  learn button: arm, send a MIDI CC, and the mapping is stored (processor rackCc_ table, persisted in
  the session under wclapRackCcMappings). Mapped CCs are routed in processBlock
  (applyRackCcMappings, 0..1 denormalised with the range captured at bind time) and consumed before
  the rack's source sees them as raw MIDI. Click a learned badge to unlearn.
- Native functions for the shell: rackDevices, rackOpenDevice, rackCloseDevice, rackDeviceOpen,
  rackParams, rackSetParam, rackCcMappings, rackLearnCc, rackClearCc.

Build verified with KROMOSYNTH_WCLAP_HOST=ON scripts/build.sh (verify-nocopy, 0 errors).

## Device bypass toggle + shell fixes (2026-11-09, latest)

- Each device line has an on/off toggle (same as the Strudel rack viz panel): native
  `rackSetDeviceOn` -> `WclapRack::setDeviceBypassed` (process() skips bypassed devices,
  latency sum recomputed). The flag is written into the saved rack document by saveState
  (`on` in rack.json), so a bypassed device stays bypassed across preset/session reload.
- Fixed: clicking a device line bubbled to the row's load() and the reload bumped the rack
  generation, closing the just-opened overlay (the "blink") — the line now stopPropagation()s.
- Fixed: the devices toggle showed mojibake — literal ▸/▾ in the C++-served page; now \u25b8/\u25be
  escapes like the rest of the page.
- Probe: CHECK_RACK_BYPASS_SET/CLEAR added; `wclap-host-probe rack my-rack` is 14/14 PASS.
