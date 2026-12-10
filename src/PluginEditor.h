// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
// ─────────────────────────────────────────────────────────────────────────────
// DISPOSABLE. Rewrite or delete without ceremony.
//
// Stage 0 editor: a WebBrowserComponent pointed at the deployed synth.is web
// app, plus enough instrumentation to answer the Stage 0 gate questions with
// data instead of impressions.
//
// There is no bridge class, no message protocol, no state sync. Native
// integration is deliberately OFF — see src/CMakeLists.txt for why.
// ─────────────────────────────────────────────────────────────────────────────

#pragma once

#include <atomic>
#include "PluginProcessor.h"
#include "ArtifactAcquisition.h"
#include "AuthSentinel.h"
// The render-progress sentinel and the activity list it feeds
// (docs/RENDER_PROGRESS_DESIGN.md, synthis-7o3.2). Header-only, like
// AuthSentinel.h.
#include "ProgressSentinel.h"
#include "UpdateCheck.h"
#include "ActivityList.h"
// Desktop only inside, and it declares nothing on iOS. See the header for why
// that is the platform's decision rather than ours.
#include "RenderList.h"
// For kStripHeight, which seeds stripHeight_ below. The page owns that number;
// this header only needs its fallback.
#include "ShellPage.h"

#include <juce_gui_extra/juce_gui_extra.h>
// For juce::MidiKeyboardComponent, the standalone on-screen keyboard
// (synthis-o2a.1). The module header, not the gui sub-header: JUCE module
// sub-headers rely on the module's own include order. juce_audio_utils is
// linked by the plugin target on every platform, iOS included.
#include <juce_audio_utils/juce_audio_utils.h>

#if KROMOSYNTH_HAS_WCLAP
#include "WclapEngineView.h"
#endif

class KromosynthAudioProcessorEditor : public juce::AudioProcessorEditor,
                                       private juce::Timer
{
public:
    explicit KromosynthAudioProcessorEditor (KromosynthAudioProcessor&);
    ~KromosynthAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void focusLost (juce::Component::FocusChangeType) override;

    /** Standalone only: Z/X (octave) and C/V (velocity) when the JUCE side has
        keyboard focus. The page forwards the same keys when the web view has
        it (handleKeyEvent); without this, a Z pressed while the on-screen
        keyboard or the window had focus reached nothing and macOS beeped. */
    bool keyPressed (const juce::KeyPress&) override;

private:
    // Subclassed only to hook the lifecycle virtuals. Every one of them feeds
    // the log file — page loads, navigations, and failures are exactly the
    // events the Stage 0 gate is asking about.
    class InstrumentedBrowser : public juce::WebBrowserComponent
    {
    public:
        std::function<void (const kromosynth::auth::State&)> onAuthState;

        /** Set on the site component only: a parsed progress sentinel
            (synthis-7o3.2). Checked BEFORE the acquisition branch in
            pageAboutToLoad, like auth's.
        */
        std::function<void (const kromosynth::progress::Event&)> onProgress;

        /** Set on the site component only: the site view finished a full load,
            which means its document was replaced and every follower on it
            died — every non-terminal activity entry is lost at once.
        */
        std::function<void()> onSiteReloaded;

        InstrumentedBrowser (const Options& options, KromosynthAudioProcessor& p)
            : juce::WebBrowserComponent (options), proc_ (p) {}

        /** Restricts navigation to a single origin.

            STAGE 1 CHANGE, and the reason matters. At Stage 0 this returned
            true unconditionally, with the comment "allow everything; we want
            to see the real app". That was right for observation and is wrong
            the moment `window.__JUCE__.backend` exists on this component: an
            off-origin navigation would carry the native function surface with
            it. A sign-in redirect to a third-party identity provider is the
            obvious path, and JUCE's own documentation warns about exactly this.

            So this is now a security boundary rather than an observation
            point. Anything off-origin is blocked and handed to the system
            browser, which is also what WP section 7 Stage 1 already wanted for
            auth ("system browser + PKCE").

            Empty allowedOrigin means "allow everything", retained only for the
            site component where native integration is OFF and the plugin is
            acting as a plain browser.
        */
        juce::String allowedOrigin;

        /** Set on the site component only.

            When true, pageAboutToLoad checks for an acquisition sentinel BEFORE
            the origin check and before anything is logged unredacted. The order
            matters twice over: the sentinel's scheme is not the allowed origin,
            so an origin-first check would hand it to launchInDefaultBrowser and
            leak the ticket to whatever the OS opens; and the log line at the top
            of the handler would otherwise write the ticket to disk.
        */
        bool interceptsSentinels = false;

        bool pageAboutToLoad (const juce::String& url) override;
        void pageFinishedLoading (const juce::String& url) override;
        bool pageLoadHadNetworkError (const juce::String& errorInfo) override;
        void windowCloseRequest() override;
        void newWindowAttemptingToLoad (const juce::String& url) override;

    private:
        KromosynthAudioProcessor& proc_;
    };

    KromosynthAudioProcessor& proc_;

    // The shell: local, resource-provider served, native bridge ON.
    std::unique_ptr<InstrumentedBrowser> browser_;

    // The site: https://synth.is, native bridge OFF, sentinel interception ON.
    // Two components rather than one, per WP section 12: a single component
    // cannot be both trusted enough for window.__JUCE__ and open enough to
    // follow a sign-in redirect.
    std::unique_ptr<InstrumentedBrowser> site_;

    /** Adds site_ to the editor the first time it is needed. Until then it has
        no parent, hence no native peer, hence no WebView2 -- see the comment
        in the constructor for why that matters. */
    void attachSiteIfNeeded();

    /** Swaps which surface is visible. */
    void showSite (bool shouldShowSite);

    /** Shows the site and navigates it to a site-relative path.

        Separate from showSite because that one loads lazily and ONCE, so a
        reopen keeps whatever the user had reached, including a half-completed
        sign-in. A deep link is the case where replacing that is the request.
    */
    void navigateSiteTo (const juce::String& path);

    bool siteVisible_ = false;

    /** The strip's height in logical pixels, AS REPORTED BY THE PAGE.

        Not a constant, because the page's own bar is kStripHeight plus
        env(safe-area-inset-top) and neither this process nor this platform can
        tell us the second term for the rectangle we actually occupy. Measured
        2026-09-11: 62pt in the standalone on an iPhone 17 Pro simulator, and
        0 in the AUv3 under AUM on an iPhone 13 Pro Max. BOTH ENDS MEASURED --
        the AUv3 figure was an expectation for one build and is not any more:
        `chrome_height reported=51` once, with no second report, because there
        was no inset to land. A host-framed view does not touch the top of the
        screen. 51 not 50 is the border-bottom.

        Seeded with kStripHeight so a page that never reports degrades to a
        strip that is too short -- the bug this replaces -- rather than to one
        of zero height, which would hide the chrome completely.
    */
    int stripHeight_ = kromosynth::shell::kStripHeight;

    /** Who the site last said you are.

        NOT AUTHORITATIVE, and the page is told so. This is the last thing the
        site volunteered over a sentinel; the site's own session remains the
        only source of truth. Starts `unknown` rather than `none`, because
        "signed out" is a claim and "I have not been told" is not -- a bar that
        asserts signed-out before the first sentinel arrives is lying during
        every cold start.
    */
    kromosynth::auth::State authState_;

    /** The render-activity list the shell page pulls through getActivity
        (docs/RENDER_PROGRESS_DESIGN.md §4, synthis-7o3.2). One entry per render
        job; fed by the progress sentinel and by AcquisitionRunner finishing.
        Stored by the editor, like authState_ — nothing is pushed from a worker
        thread. The clock is the plugin's own monotonic milliseconds.
    */
    kromosynth::activity::List activity_ { [] { return (int64_t) juce::Time::getMillisecondCounter(); } };

    /** Applies one parsed progress sentinel to the activity list and pushes
        activityChanged when it changed.
    */
    void onProgressEvent (const kromosynth::progress::Event& ev);

    /** The landed push: AcquisitionRunner finished an acquisition. Joins on
        the artefact id; an acquisition with no known job still lands, titled
        from the request's name.
    */
    void onAcquisitionFinished (const juce::String& artifactId, bool ok,
                                const juce::String& name,
                                kromosynth::acquisition::Verb verb);

    /** Content-free push, the same shape as rendersChanged: the page pulls
        getActivity. A lost or throttled event costs one stale frame, never
        wrong state.
    */
    void pushActivity();

    // "A newer build exists" (UpdateCheck.h): answered from the on-disk cache, refreshed at most
    // once a day on a background thread; the shell shows a badge and opens the download page.
    kromosynth::update::Info currentUpdate() const;
    juce::var updateInfoVar() const;
    void startUpdateFetchIfDue();
    std::atomic<bool> updateFetchStarted_ { false };

    // WebBrowserComponent has no URL getter in JUCE 9 -- goToURL only, no
    // getCurrentURL -- so "has the site been navigated yet" is tracked here
    // rather than asked of the component.
    bool siteLoaded_ = false;

    // ---------------------------------------------------------------------
    // DISPOSABLE DIAGNOSTIC — delete once §A3.1c has an owner.
    //
    // Built only when KROMOSYNTH_EDITOR_STUB=1. Replaces the
    // WebBrowserComponent with a plain juce::Component while leaving
    // setResizable / setResizeLimits / setSize and all logging byte-identical,
    // so the ONLY variable is whether the editor contains a native NSView.
    //
    //   AU stub resizes in Live  -> WebBrowserComponent is the problem (upstream JUCE)
    //   AU stub still dead       -> our AU editor configuration (ours to fix)
    // ---------------------------------------------------------------------
    class StubContent : public juce::Component
    {
    public:
        void paint (juce::Graphics&) override;
    };

    std::unique_ptr<StubContent> stub_;

   #if ! JUCE_IOS
    /** The native strip a render can be dragged out of.

        NATIVE, because WebKit will not put a usable local-file reference on
        the drag pasteboard from a remote origin, and a SEPARATE RECTANGLE,
        because a native webview obliterates anything drawn over it. Both
        measured; both recorded in RenderList.h and C45.

        Desktop only: performExternalDragDropOfFiles is `jassertfalse` on iOS,
        where the delivery route is the Files placement instead.
    */
    std::unique_ptr<RenderList> renderList_;
   #endif

    /** Whether the Library's Sounds sub-tab owns the body.

        Set from the page, which is the only thing that knows which sub-tab is
        showing. Drives the same shrink-the-shell-to-its-strip move that
        siteVisible_ does, with a native component in the remainder instead of
        a second webview -- see RenderList.h on why that list has to be native
        and why non-overlapping matters.
    */
    bool soundsVisible_ = false;

    /** The on-screen keyboard, STANDALONE ONLY (synthis-o2a.1).

        Constructed only when proc_.wrapperType is wrapperType_Standalone — in
        AU, VST3 and AUv3 it never exists, because a DAW host owns the MIDI
        input there. The component holds no state of its own: the
        MidiKeyboardState lives in the processor (proc_.keyboardState), so it
        survives this editor being destroyed and recreated, and resized() gives
        the component a strip at the bottom of the editor.
    */
    std::unique_ptr<juce::MidiKeyboardComponent> keyboard_;

    /** Height of the keyboard strip reserved at the bottom in resized(). */
    static constexpr int kKeyboardHeight = 80;

    /** Readout of the octave the computer keyboard currently plays, drawn at
        the right end of the keyboard strip — immediately beside the keyboard
        component's own up-octave scroll button (synthis-o2a.5).

        STANDALONE ONLY, constructed together with keyboard_ under the same
        wrapperType guard.
    */
    std::unique_ptr<juce::Label> octaveLabel_;

    /** Width of the octave readout inside the keyboard strip. */
    static constexpr int kOctaveLabelWidth = 116;

    /** The octave computer-keyboard notes are played in: note = 12 * keyOctave_
        + offset, the same arithmetic MidiKeyboardComponent uses for its own
        key mapping (setKeyPressBaseOctave). Starts at 3 because the on-screen
        keyboard's lowest visible key is 36 (C2), so a QWERTY 'a' and a click
        on the visible C2 sound the same note. Changed by Z (down) and X (up),
        clamped to [0, 9] — the playable range, since the highest mapped key
        (';', offset 16) must stay within MIDI's 0..127.
    */
    int keyOctave_ = 3;

    /** How many key events are still written to the log. A test of the
        computer keyboard needs to show WHICH view received a key (the page or
        the native side), and a log that records every key press would be noise. */
    int keyLogBudget_ = 40;

    /** Auto-repeat guard for the native Z/X path: JUCE gives no repeat flag. */
    juce::uint32 lastOctaveKeyMs_ = 0;

    /** The keyboard takes focus once, shortly after the first layout. */
    bool keyboardFocusRequested_ = false;

    /** Velocity used for computer-keyboard note-ons. C lowers it, V raises it
        (optional extra from synthis-o2a.5), clamped to [0.1, 1.0]. */
    float keyVelocity_ = 1.0f;

    /** The note each physical computer key is currently sounding, keyed by the
        lower-case key char. Remembered at key-down so that the key-up sends
        the note-off for the note that key actually started — even if Z/X moved
        the octave in between — and so key repeat can be ignored and a lost
        window focus can release everything. */
    juce::HashMap<juce::String, int> heldKeyNotesByKey_;

    /** Handles one forwarded key event from the shell page (synthis-o2a.5).

        down: key pressed (true) or released (false). key: the lower-case
        KeyboardEvent.key. repeat: the browser's auto-repeat flag, which must
        not retrigger a note that is already on.
    */
    void handleKeyEvent (bool down, const juce::String& key, bool repeat);

    /** Moves the computer-keyboard octave by one, clamped, and keeps the
        on-screen keyboard (visible range + its own key mapping) and the octave
        readout on the same value. */
    void setKeyOctave (int octave);

    /** Rewrites the octave readout from keyOctave_. */
    void updateOctaveLabel();

    /** Sends a note-off for every note still held from the computer keyboard —
        called when the window loses focus, where no key-up will ever arrive. */
    void releaseHeldKeys();


   #if KROMOSYNTH_HAS_WCLAP
    /** The hosted engine's own editor page (synthis-et4.4), beside the shell. A native webview cannot be
        overlapped, so it takes a rectangle off the right of the editor, exactly as the Sounds list takes one
        off the bottom; the shell (and so the plugin's own macro controls) keeps the rest. Built when a WCLAP
        engine is the active one and torn down when it goes or is re-created: see syncEngineView. */
    std::unique_ptr<WclapEngineView> engineView_;
    int engineViewFailedGeneration_ = -1;
    void syncEngineView();
    static constexpr int kShellMinWidth = 480;

    /** Rack device overlay: one WCLAP device's OWN editor page taking over the plugin view (the shell's
        webview gets a zero rectangle while it is up — a native webview over another is invisible), with an
        X button top-right to close. One device at a time; the shell's rack device lines drive it through
        the rackOpenDevice / rackCloseDevice native functions. */
    class RackDeviceGuiHost;   // defined in the .cpp: forwards WclapGuiHost to WclapRack for one device index
    std::unique_ptr<RackDeviceGuiHost> rackHost_;
    std::unique_ptr<WclapEngineView> rackView_;
    std::unique_ptr<juce::TextButton> rackCloseBtn_;
    int rackViewDevice_ = -1;
    void openRackDevice (int device);
    void closeRackDevice();
    void syncRackDeviceView();
   #endif

    void timerCallback() override;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (KromosynthAudioProcessorEditor)
};
