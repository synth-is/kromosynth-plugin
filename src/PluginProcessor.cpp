// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
// DISPOSABLE — see PluginProcessor.h.

#include "PluginProcessor.h"
#include "PluginEditor.h"
// For drain(), which the CONTAINER APP runs at launch to move renders the appex
// left in the App Group into a Documents folder the appex cannot reach.
#include "RenderOutbox.h"

#include <algorithm>

#ifndef KROMOSYNTH_MEASURE_EPOCH
 #define KROMOSYNTH_MEASURE_EPOCH 1
#endif

#if JUCE_MAC || JUCE_IOS || JUCE_LINUX
 // For the atomic log append below. juce::File cannot express O_APPEND, which
 // is the whole point -- see appendLineAtomically.
 #include <fcntl.h>
 #include <unistd.h>
 #include <cstring>
#endif

#if KROMOSYNTH_HAS_SAMPLER
 #include "SamplerEngine.h"
#endif

#if KROMOSYNTH_HAS_FAUST
 #include "FaustEngine.h"

// Fixed for the skeleton. §2.7's per-genome cap is the real answer -- measured
// single-voice RTF carried alongside the artefact, from which a per-platform
// cap follows arithmetically -- and nothing carries that number yet. 8 is the
// polyphony §3.3 asks about, so it is at least the figure the archive was
// characterised at rather than one picked here.
static constexpr int kFaustVoices = 8;

// Peak the plugin used to normalise a Faust instrument to.
//
// NO LONGER USED, and kept only so the reason is not lost: the plugin matches
// what the SITE delivers rather than normalising to a target of its own. The
// site is attenuate-only and never boosts, so a quiet elite sounds quiet;
// normalising to 0.25 here disagreed with the audition by however far a genome
// sat from that target, and on 01M1JD666ZTWGTCT4W2GDTVQMF by 31 dB at the very
// pitch the preview renders.
//
// Its last use was inside an implausibility guard, where it silently became the
// level of every hot instrument -- see the note beside that guard.
[[maybe_unused]] static constexpr float kFaustTargetPeak = 0.25f;

// Delivered level for one note at full velocity, matching renderFaustGenome's
// clip protection exactly: attenuate above full scale, never boost.
//
// Headroom for polyphony is deliberately NOT taken here. It would be a silent
// per-instrument level change that puts the plugin back out of step with the
// site, and the honest place for it is one control the user can see.
static constexpr float kFaustCeiling = 1.0f;
#endif

// The Output parameter's default. A named constant because a hosted WCLAP applies Output relative to it.
static constexpr float kOutputDefaultDb = -9.0f;

namespace
{
/** One of the pool of host parameters a Faust genome's sliders are mapped onto.

    A host reads an AU or VST3 parameter list once, but every genome publishes a
    different set of sliders -- 0 to 8 across the 41 installed instruments, 31
    distinct names across the first 22 seeds. Per-instrument named parameters
    are therefore impossible, and what is left is a fixed pool whose NAMES
    change on load. That the rename reaches the host was the open question
    (synthis-59r.4) and AUM answered it: a pool slot showed up as "bodyLvl"
    beside Attack..Output.

    ALWAYS 0..1, whatever the slider behind it. A pool slot cannot truthfully
    advertise the slider's own range, because the host may have cached the range
    of the instrument before this one, and an automation value read against a
    stale range is a wrong value rather than a wrong label. The real value is
    in the TEXT instead (getText), and the mapping onto it is linear -- the
    same as the web preview's sliders, which is the parity this exists for.

    CONTINUOUS, which AudioParameterFloat would not be if given an interval:
    its setValue snaps to the interval, and a default of (init - min)/(max - min)
    is almost never on a 0.001 grid. The processor tells a knob at its default
    from a moved one by exact equality with that number, so it has to survive a
    round trip through the parameter unaltered.
*/
class MacroParameter final : public juce::AudioParameterFloat
{
public:
    explicit MacroParameter (int slot)
        : juce::AudioParameterFloat (juce::ParameterID { "macro" + juce::String (slot + 1), 1 },
                                     "Macro " + juce::String (slot + 1),
                                     juce::NormalisableRange<float> { 0.0f, 1.0f }, 0.0f),
          unboundName_ ("Macro " + juce::String (slot + 1))
    {
    }

    juce::String getName (int maximumLength) const override
    {
        const juce::ScopedLock sl (lock_);
        return boundName_.isEmpty() ? unboundName_.substring (0, maximumLength)
                                    : boundName_.substring (0, maximumLength);
    }

    float getDefaultValue() const override
    {
        const juce::ScopedLock sl (lock_);
        return defaultNormalised_;
    }

    juce::String getText (float normalised, int maximumLength) const override
    {
        const juce::ScopedLock sl (lock_);

        // Unbound: the host sees 0..1 and there is nothing truer to say.
        const float real = boundName_.isEmpty() ? normalised
                                                : minimum_ + normalised * (maximum_ - minimum_);

        // More places below 1, where the useful slider ranges (att 0.0005..4)
        // live, fewer above it.
        const auto text = juce::String (real, std::abs (real) < 1.0f ? 4 : 3);
        return maximumLength > 0 ? text.substring (0, maximumLength) : text;
    }

    float getValueForText (const juce::String& text) const override
    {
        const juce::ScopedLock sl (lock_);
        const auto typed = (float) text.getDoubleValue();

        if (boundName_.isEmpty() || ! (maximum_ > minimum_))
            return juce::jlimit (0.0f, 1.0f, typed);

        return juce::jlimit (0.0f, 1.0f, (typed - minimum_) / (maximum_ - minimum_));
    }

    /** Message thread. Does not tell the host -- the caller does that once for
        the whole pool, which is one notification rather than sixteen. */
    void bind (const juce::String& displayName, float minimum, float maximum, float defaultNormalised)
    {
        const juce::ScopedLock sl (lock_);
        boundName_ = displayName;
        minimum_ = minimum;
        maximum_ = maximum;
        defaultNormalised_ = defaultNormalised;
    }

    void unbind()
    {
        const juce::ScopedLock sl (lock_);
        boundName_ = {};
        minimum_ = 0.0f;
        maximum_ = 1.0f;
        defaultNormalised_ = 0.0f;
    }

    bool isBound() const
    {
        const juce::ScopedLock sl (lock_);
        return boundName_.isNotEmpty();
    }

private:
    mutable juce::CriticalSection lock_;
    juce::String unboundName_, boundName_;
    float minimum_ = 0.0f, maximum_ = 1.0f, defaultNormalised_ = 0.0f;
};
} // namespace

KromosynthAudioProcessor::KromosynthAudioProcessor()
    : juce::AudioProcessor (BusesProperties()
          .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    // ORDER MATTERS HERE, which it did not before. With
    // JUCE_FORCE_LEGACY_PARAM_IDS the AudioUnit parameter id is the index, so
    // the order these are added is the order a host presents them. Attack,
    // Decay, Sustain, Release first, because that ordering is the whole
    // convention for these four; Output last, because it belongs to the
    // instrument rather than to the envelope.
    //
    // ENVELOPE. These multiply the genome's own rather than replacing it --
    // see FaustEngine::setEnvelope -- so they lengthen an attack but never
    // shorten one, and shorten a tail but never extend it.
    //
    // The defaults are chosen to leave the instrument sounding as it does
    // today, because the site's preview is the reference and an envelope that
    // reshaped every sound on load would break that on contact. A = 0, D = 0,
    // S = 1 is a flat envelope: while a key is held the genome is heard exactly
    // as rendered.
    //
    // R = 1.5 s is the exception, and it matches the grace period the forced
    // release already used, so gate-ignoring genomes stop about when they did
    // before -- but by decaying rather than by being cut off after a fixed wait.
    addParameter (attackS_ = new juce::AudioParameterFloat (
        juce::ParameterID { "attack", 1 }, "Attack",
        juce::NormalisableRange<float> { 0.0f, 5.0f, 0.001f, 0.4f }, 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("s")));

    addParameter (decayS_ = new juce::AudioParameterFloat (
        juce::ParameterID { "decay", 1 }, "Decay",
        juce::NormalisableRange<float> { 0.0f, 5.0f, 0.001f, 0.4f }, 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("s")));

    addParameter (sustain_ = new juce::AudioParameterFloat (
        juce::ParameterID { "sustain", 1 }, "Sustain",
        juce::NormalisableRange<float> { 0.0f, 1.0f, 0.001f }, 1.0f));

    addParameter (releaseS_ = new juce::AudioParameterFloat (
        juce::ParameterID { "release", 1 }, "Release",
        juce::NormalisableRange<float> { 0.005f, 10.0f, 0.001f, 0.4f }, 1.5f,
        juce::AudioParameterFloatAttributes().withLabel ("s")));

    // Output level, and the default is -9 dB because that is what the audition
    // actually delivers.
    //
    // THIS COMMENT USED TO SAY 0 dB, ON A CLAIM THAT WAS FALSE. It read:
    // "Matching the site's preview means one note at full velocity reaches full
    // scale -- that IS the preview's level", and rejected a -12 dB default as
    // one that "quietly contradicts the audition the user just heard". Both
    // halves are backwards. The claim was parity with renderFaustGenome's
    // OUTPUT BUFFER, and the web app never plays that buffer at its own peak: a
    // card's PLAY button puts it through 0.25 (usePreviewAudio's
    // DEFAULT_PREVIEW_VOLUME), then an 0.8 master, then a DynamicsCompressor
    // at -24/30/12. So 0 dB was levelled to a number nobody hears, and the
    // comment asserted an outcome this layer does not observe.
    //
    // MEASURED, 2026-09-13, by render-socket's measure-audition-parity.js over
    // 12 gate0 elites spanning 26 dB of raw peak: the plugin is 9.0 dB louder
    // than the card's PLAY button, median, with a spread of 0.7 dB
    // peak-to-peak. Both rules pre-registered before the run passed -- one
    // constant fixes it, and the difference does not depend on how loud the
    // genome is.
    //
    // NOT kFaustCeiling, which was the first proposal and is structurally
    // unable to carry this. trim is min(1, kFaustCeiling / reference), so
    // lowering the ceiling moves only genomes whose reference EXCEEDS it; half
    // that table sits below 0.354 and would have been left exactly where it
    // was. Attenuate-only is the point of that clamp. setOutputLevel applies
    // unconditionally and lands before the limiter, which is what this needs.
    //
    // -9 dB also lifts a single note off the 0.95 limiter, which every trimmed
    // genome previously rode on every key.
    //
    // The RANGE still reaches +6, so someone who wants the old behaviour has
    // it. The conflict the parameter exists for is real -- one note at the
    // audition level leaves room for roughly three, not for a held chord of
    // eight -- and a control is still the right answer to it. Only the default
    // was wrong.
    addParameter (outputLevelDb_ = new juce::AudioParameterFloat (
        juce::ParameterID { "output", 1 },
        "Output",
        juce::NormalisableRange<float> { -36.0f, 6.0f, 0.1f },
        kOutputDefaultDb,
        juce::AudioParameterFloatAttributes().withLabel ("dB")));

    // The macro pool, last so it cannot disturb the indices above. With legacy
    // param ids the AU id IS the index, so adding here leaves Attack..Output at
    // 0..4 and any automation on them intact. "macro1" is the id the
    // rename experiment used, so a session that already automated it keeps it.
    //
    // Inert until an instrument binds them -- see bindMacros.
    for (int i = 0; i < kNumMacros; ++i)
    {
        auto* macro = new MacroParameter (i);
        addParameter (macro);
        macros_[(size_t) i] = macro;
    }

    // One log file per host process AND per plug-in format.
    //
    // The host name alone was the original scheme, and it is not enough. Two
    // reasons, the first measured on a device:
    //
    //   - ON iOS IT IDENTIFIES NOTHING. hostApplicationPath is
    //     _NSGetExecutablePath() (juce_Files_mac.mm:238), the CURRENT process's
    //     executable. On desktop the plug-in lives in the host's process, so
    //     that is Logic or Live and the scheme works. An AUv3 runs in its OWN
    //     process, so it resolves to our appex -- and getFileNameWithoutExtension()
    //     then strips ".is" from "Synth.is", leaving "Synth". Every surface in
    //     every host wrote one "stage0-Synth.log".
    //     See AUV3_IOS_FINDINGS.md C3 and C12.
    //
    //   - ON DESKTOP IT COLLIDES TOO, latently and unnoticed: our AU and our
    //     VST3 loaded into the same host are one process writing one filename.
    //
    // hostName is kept, because where the plug-in really does share the host's
    // process it answers the actual Stage 0 question -- does this behave
    // differently in Logic vs Live vs Reaper vs Bitwig. It is simply no longer
    // trusted on its own.
    const auto hostName = juce::File::getSpecialLocation (
                              juce::File::hostApplicationPath).getFileNameWithoutExtension();

    logFile_ = juce::File::getSpecialLocation (juce::File::userHomeDirectory)
                   .getChildFile ("Library/Logs/Synth.is")
                   .getChildFile ("stage0-" + hostName + "-"
                                  + juce::AudioProcessor::getWrapperTypeDescription (wrapperType)
                                  + ".log");

    logFile_.getParentDirectory().createDirectory();

    // library= says which branch InstrumentLibrary::root() resolved through.
    // On iOS "appGroup" is the shared container the app and the AUv3 both read;
    // "privateContainer" means the App Group entitlement did NOT resolve and
    // this process is looking at its own Documents -- which presents as an
    // empty instrument list and is otherwise indistinguishable from a user who
    // has downloaded nothing. Logged once here so the two are never the same
    // silence.
    //
    // THE PATH, not only the origin. `library=appGroup` says which branch
    // rootDir() took; it does not say where the files are. On 2026-09-15 the
    // UI listed fifteen instruments while devicectl found no Instruments
    // directory in the app container, the appex container OR the App Group
    // container -- and the origin name was all the log had to offer, so the
    // question could not be answered without a rebuild. It can now.
    //
    // Also the count, because a resolvable path holding nothing and an
    // unresolvable path are different failures that look identical in a UI
    // showing an empty list.
    const auto libRoot = InstrumentLibrary::root();

    logEvent ("processor_constructed host=" + hostName
              + " wrapper=" + juce::AudioProcessor::getWrapperTypeDescription (wrapperType)
              + " library=" + InstrumentLibrary::rootOriginName()
              + " root=" + libRoot.getFullPathName()
              + " exists=" + (libRoot.isDirectory() ? "yes" : "no")
              + " entries=" + juce::String (libRoot.isDirectory()
                                            ? libRoot.getNumberOfChildFiles (juce::File::findFilesAndDirectories)
                                            : -1));

   #if JUCE_IOS
    // THE CONTAINER APP'S HALF of single-sound delivery (C41).
    //
    // The appex cannot write to this app's Documents, so a render saved from
    // AUM lands in <AppGroup>/Renders and waits. Opening Synth.is moves it into
    // Documents/Renders, where Files.app shows it and any iOS DAW can import
    // it. See RenderOutbox.h for why this MOVES rather than copies.
    //
    // wrapperType, not a compile-time switch: the appex is built from this same
    // source and its Documents is a different, invisible folder. Running this
    // there would scatter renders into a sandbox nobody opens -- and it would
    // look like it worked.
    //
    // AT LAUNCH ONLY, which is the staleness this design is being tried out to
    // measure: a render made in AUM while Synth.is is already open in the
    // background does not appear until the app is next launched cold. If that
    // turns out to feel wrong, the answer is a document picker from the appex
    // rather than more sync here.
    if (wrapperType == wrapperType_Standalone)
    {
        // Off the message thread. This is file I/O of unknown size on app
        // launch, and the one thing worse than a late render is a launch that
        // visibly stalls before the window appears.
        juce::Thread::launch ([this, weak = std::weak_ptr<int> (lifetime_)]
        {
            const auto drained = kromosynth::renders::drain();

            // Silence when there was nothing to do. A line every launch saying
            // zero would bury the launches where it did something.
            if (drained.moved == 0 && drained.failed == 0)
                return;

            juce::MessageManager::callAsync ([this, weak, drained]
            {
                if (weak.expired())
                    return;

                logEvent ("renders_drained moved=" + juce::String (drained.moved)
                          + " failed=" + juce::String (drained.failed)
                          + " first=" + (drained.firstName.isNotEmpty()
                                             ? drained.firstName.quoted()
                                             : juce::String ("none"))
                          + " to=" + kromosynth::renders::deliveredRoot().getFullPathName());
            });
        });
    }
   #endif

    // Two per second, and it writes nothing unless a MIDI counter moved. Slow
    // enough to be free, fast enough that a burst of notes is not averaged
    // into one line.
    startTimer (500);

    // ── OSC receiver (synthis-cda.2) ─────────────────────────────────────
    //
    // STANDALONE ONLY, and the wrapper type is the whole gate: in AU, VST3
    // and AUv3 no receiver is created here and no UDP port is ever opened.
    // The wrapper sets wrapperType (AudioProcessor::setTypeOfNextNewPlugin)
    // before this constructor runs, so the check below is the real one, not
    // a compile-time guess.
    //
    // The port comes from plugin state when a session restores it (see
    // setStateInformation); until then it is the default.
    if (wrapperType == wrapperType_Standalone)
    {
        oscReceiver_ = std::make_unique<juce::OSCReceiver> ("Synth.is OSC");
        oscReceiver_->addListener (this);
        setOscPort (oscPort_.load (std::memory_order_relaxed));
    }

    // A freshly acquired instrument becomes the ACTIVE one.
    //
    // The point of pressing "Add to plugin" from the site is to play the thing.
    // Without this the user has to leave the site, find it in the library and
    // click it -- and finding it was the problem they had in the first place.
    // With it, a MIDI keyboard plays the new instrument while they carry on
    // browsing.
    //
    // It DOES replace whatever was loaded, and that is the intended reading of
    // the request rather than an oversight: the plugin holds one instrument,
    // and the user just asked for this one. Only on success, so a failed
    // download never silences a working instrument.
    //
    // The weak_ptr is the guard that matters: the callback is dispatched from a
    // pool thread through the message queue, so the processor can be gone by
    // the time it runs.
    acquisitions_.setCompletionHandler (
        [this, weak = std::weak_ptr<int> (lifetime_)] (juce::String artifactId,
                                                       bool ok,
                                                       kromosynth::acquisition::Verb verb)
    {
        if (weak.expired() || ! ok || artifactId.isEmpty()) return;

        // A RENDER IS NOT AN INSTRUMENT. It is a file in the outbox; there is no
        // library directory under this id and nothing to make active. Logged
        // rather than silently skipped, so "I saved a render and the instrument
        // did not change" is answerable from the log instead of from the source.
        if (verb == kromosynth::acquisition::Verb::render)
        {
            logEvent ("render_saved id=" + artifactId);
            return;
        }

        logEvent ("acquisition_autoload id=" + artifactId);

        {
            const juce::ScopedLock sl (pendingLock_);
            pendingInstrumentId_ = artifactId;
        }

        // loadPendingInstrument needs an engine to load into. When the host has
        // not activated the plugin yet the id simply waits, and prepareToPlay
        // picks it up -- the same route setStateInformation uses.
        bool ready = false;
       #if KROMOSYNTH_HAS_FAUST
        ready = ready || faust_ != nullptr;
       #endif
       #if KROMOSYNTH_HAS_SAMPLER
        ready = ready || engine_ != nullptr;
       #endif

        if (ready)
            loadPendingInstrument();
    });
}

namespace
{

/** The current process id, for attributing lines that share a file. */
int currentProcessId()
{
   #if JUCE_MAC || JUCE_IOS || JUCE_LINUX
    return (int) ::getpid();
   #else
    return 0;
   #endif
}

/** Appends one line with ONE write(2) on an O_APPEND descriptor.

    NOT juce::File::appendText, which is what this used to be, and the
    difference is correctness rather than speed. appendText builds a
    FileOutputStream, and FileOutputStream::openHandle on POSIX opens with
    O_CREAT | O_RDWR -- no O_APPEND (juce_SharedCode_posix.h:581) -- then seeks
    to the end and writes at the offset it just remembered. Two processes each
    seek to EOF and then write THERE, so the second can land on top of the
    first's bytes. That is LOST lines, not merely interleaved ones.

    Live rather than theoretical: an AUv3's container is per extension, not per
    host, so every instance in every host shares one file and each instance is
    its own process. AUV3_IOS_FINDINGS.md C12.

    O_APPEND advances the offset and writes under the same inode lock, so one
    short write lands whole.
*/
void appendLineAtomically (const juce::File& file, const juce::String& line)
{
   #if JUCE_MAC || JUCE_IOS || JUCE_LINUX
    const auto* bytes = line.toRawUTF8();
    const auto length = std::strlen (bytes);

    // 4096 is the smallest PIPE_BUF any POSIX system promises. Past it a single
    // write is no longer guaranteed to land whole, and a TORN line is worse
    // than an out-of-order one -- it would be read as corruption rather than as
    // concurrency. So long lines go back to JUCE and keep the race, which is at
    // least the behaviour that was there before.
    if (length > 0 && length < 4096)
    {
        const int fd = ::open (file.getFullPathName().toRawUTF8(),
                               O_WRONLY | O_APPEND | O_CREAT, 0644);

        if (fd >= 0)
        {
            const auto written = ::write (fd, bytes, length);
            ::close (fd);
            juce::ignoreUnused (written);
            return;
        }
    }
   #endif

    file.appendText (line, false, false, "\n");
}

} // namespace

void KromosynthAudioProcessor::logEvent (const juce::String& event)
{
    // Timestamped, append-only, flushed per line. Slow and completely
    // acceptable: nothing here runs on the audio thread.
    //
    // pid= because the FILENAME now separates hosts and formats but not
    // INSTANCES. Two AUv3s in one AUM session are two processes sharing one
    // file, and without this a working instance and a failing one are
    // indistinguishable once their lines interleave.
    const auto line = juce::Time::getCurrentTime().toISO8601 (true)
                      + "  pid=" + juce::String (currentProcessId())
                      + "  " + event + "\n";
    appendLineAtomically (logFile_, line);
    DBG ("[stage0] " << event);
}

KromosynthAudioProcessor::~KromosynthAudioProcessor()
{
    // FIRST. juce::Timer's own destructor would stop it, but that runs after
    // this class's members are gone -- and timerCallback reads logFile_ and the
    // MIDI atomics. Stopping here closes the window rather than relying on
    // base-class destruction order.
    stopTimer();

    // The OSC receiver (synthis-cda.2) stops before its listener goes away.
    if (oscReceiver_ != nullptr)
    {
        oscReceiver_->removeListener (this);
        oscReceiver_->disconnect();
        oscReceiver_.reset();
    }

    // Unconditional, and before the engine-specific stats: this is the line
    // that says whether the OS ever pulled audio, which is a different question
    // from whether an engine rendered any.
    logEvent ("audio_callback blocks=" + juce::String (blocksSeen()) + " reason=destructor");

   #if KROMOSYNTH_HAS_SAMPLER
    logRenderStats ("destructor");
   #endif
}

#if KROMOSYNTH_HAS_SAMPLER

juce::File KromosynthAudioProcessor::sfzFile() const
{
    const juce::String path (KROMOSYNTH_SFZ_PATH);

    if (path.isEmpty())
        return {};

    return juce::File (path);
}

void KromosynthAudioProcessor::logRenderStats (const char* reason)
{
    // NOT once-only, and the first version of this was.
    //
    // The once-only guard existed to avoid a duplicate line in hosts that call
    // releaseResources before destroying. It instead LATCHED THE MEASUREMENT
    // AT ZERO: auval calls releaseResources during its property and
    // configuration passes, long before it renders anything, so the single
    // line it emitted read blocks=0 peak=0 for a plugin that went on to render
    // normally. A diagnostic that reports the failure it was built to detect,
    // for a healthy build, is worse than no diagnostic.
    //
    // The counters are cumulative for the lifetime of a load, so logging on
    // every call gives a monotonic series whose last line is the total. Noisier
    // and correct beats tidy and wrong.
    if (engine_ == nullptr)
        return;

    const auto s = engine_->stats();

    // The peak is the whole point. "blocks=4210 peak=0" is a loaded instrument
    // that rendered nothing audible, which is the F11 failure mode surviving
    // all the way to the audio thread; "blocks=0" is a plugin the host never
    // asked to render. Without this they are the same silence.
    logEvent (juce::String ("sampler_render_stats reason=") + reason
              + " blocks=" + juce::String (s.blocks)
              + " frames=" + juce::String (s.frames)
              + " peak=" + juce::String (s.peak, 6)
              + " max_host_block=" + juce::String (s.maxHostBlock)
              + " max_chunks=" + juce::String (s.maxChunks));
}

#endif

double KromosynthAudioProcessor::getTailLengthSeconds() const
{
   #if KROMOSYNTH_HAS_SAMPLER
    return engine_ != nullptr ? engine_->tailSeconds() : 0.0;
   #else
    return 0.0;
   #endif
}

KromosynthAudioProcessor::EngineState KromosynthAudioProcessor::engineState() const
{
    EngineState st;

    // Engine independent, because a load figure is meaningful whatever is or is
    // not loaded -- "nothing loaded and still at 40%" is worth seeing.
    //
    // exchange, not load: blockLoadRecent_ is a METER. Reading it clears it, so
    // each poll reports the worst block since the previous poll rather than the
    // worst since the plugin opened. const_cast because engineState() is const
    // and this is the one field it deliberately mutates.
    st.loadRecent = const_cast<std::atomic<float>&> (blockLoadRecent_)
                        .exchange (0.0f, std::memory_order_relaxed);
    st.loadMax    = blockLoadMax_.load (std::memory_order_relaxed);
    st.blocksOver = blocksOverBudget_.load (std::memory_order_relaxed);

    // THE FRAMES ACTUALLY DELIVERED, not getBlockSize().
    //
    // This read getBlockSize(), the host's declared maximum, while loadRecent
    // and loadMax beside it are fractions of the ACTUAL block. AUM declares
    // 2048 and delivers 256, so the editor showed "load 35% of 42.67 ms" for a
    // block whose real deadline was 5.33 ms -- a correct percentage next to a
    // denominator eight times too large, which is worse than either alone.
    //
    // Falls back to getBlockSize() only before the first block, where there is
    // no measured figure and the declared one is the best available.
    if (const auto rate = getSampleRate(); rate > 0.0)
    {
        const auto frames = lastBlockFrames_.load (std::memory_order_relaxed);
        st.budgetMs = (float) (1000.0 * (frames > 0 ? frames : getBlockSize()) / rate);
    }

   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr && faust_->isLoaded())
    {
        st.faust = true;
        st.notesOn = faust_->notesOn();
        st.notesOff = faust_->notesOff();
        st.activeVoices = faust_->activeVoices();
        st.forcedStops = faust_->forcedStops();
        const auto starts = faust_->voiceStarts();
        st.startsIdle = starts.idle;
        st.startsReused = starts.reused;
        st.startsStolen = starts.stolen;
        st.trimDb = 20.0f * std::log10 (juce::jmax (1.0e-9f, faustTrim_));
        st.rawPeak = faustRawPeak_;
        st.rtf = (float) faustRtf_;
        st.voiceCap = faustVoices_;

        // FaustEngine has exposed both of these since §4.2 -- "a synth that
        // renders silence never misses a deadline, never crashes, and passes
        // every validator" -- and until now nothing called either accessor.
        // The guard existed and reported to no one.
        st.renderPeak = faust_->peakSinceReset();
        st.renderBlocks = faust_->blocksRendered();
    }
   #endif
    return st;
}

// ── session state ───────────────────────────────────────────────────────────
//
// The tag and version are written so that a later reader can tell "this is not
// ours" from "this is an older ours". Without a version, the first schema
// change either breaks old sessions or has to guess.
static const juce::Identifier kStateTag ("SynthIsPluginState");
static const juce::Identifier kStateVersion ("version");
static const juce::Identifier kStateInstrument ("instrumentId");
static const juce::Identifier kStateMacros ("macros");
static const juce::Identifier kStateMacro ("macro");
static const juce::Identifier kStateMacroLabel ("label");
static const juce::Identifier kStateMacroValue ("value");
static const juce::Identifier kStateWclap ("wclapState");
static const juce::Identifier kStateWclapRack ("wclapRackState");
static const juce::Identifier kStateWclapRackCc ("wclapRackCcMappings");
static const juce::Identifier kStateWclapRackCcEntry ("cc");
static const juce::Identifier kStateRackCcNumber ("ccNumber");
static const juce::Identifier kStateRackCcChannel ("channel");
static const juce::Identifier kStateRackCcDevice ("device");
static const juce::Identifier kStateRackCcParam ("paramId");
static const juce::Identifier kStateRackCcMin ("min");
static const juce::Identifier kStateRackCcMax ("max");
static const juce::Identifier kStateCcMappings ("ccMappings");
static const juce::Identifier kStateCcMapping ("ccMapping");
static const juce::Identifier kStateCcTarget ("target");
static const juce::Identifier kStateCcSource ("source");
static const juce::Identifier kStateCcNumber ("cc");
static const juce::Identifier kStateCcChannel ("channel");
static const juce::Identifier kStateCcRangeMin ("rangeMin");
static const juce::Identifier kStateCcRangeMax ("rangeMax");
static const juce::Identifier kStateCcInvert ("invert");
static const juce::Identifier kStateCcSmoothing ("smoothing");
static const juce::Identifier kStateOscPort ("oscPort");

void KromosynthAudioProcessor::getStateInformation (juce::MemoryBlock& dest)
{
    juce::ValueTree tree (kStateTag);
    tree.setProperty (kStateVersion, 1, nullptr);

    // The OSC port (synthis-cda.2). Saved always; absent in a session saved
    // before the receiver existed means the default.
    tree.setProperty (kStateOscPort, oscPort_.load (std::memory_order_relaxed), nullptr);

    // current_.id is set on a successful load only, so a failed load does not
    // get saved and then fail again on every reopen.
    tree.setProperty (kStateInstrument, current_.ok ? current_.id : juce::String(), nullptr);

    // The macro positions, by slider LABEL and in the slider's own units, so a
    // session survives a genome that has since gained or lost a slider, and so
    // it does not depend on a host also saving and restoring parameter values
    // (hosts differ, and an AUv3 in AUM keeps its own).
    //
    // Only for the instrument the pool is actually bound to: between a load
    // starting and its measurement finishing current_ still names the previous
    // one, and its id with this one's knobs would restore the wrong thing.
    if (current_.ok && current_.id.isNotEmpty() && current_.id == macroInstrumentId_)
    {
        juce::ValueTree macros (kStateMacros);
        macros.setProperty (kStateInstrument, macroInstrumentId_, nullptr);

        for (int i = 0; i < kNumMacros; ++i)
        {
            const auto b = macroBinding (i);
            if (b.label.isEmpty()) continue;

            juce::ValueTree m (kStateMacro);
            m.setProperty (kStateMacroLabel, b.label, nullptr);
            m.setProperty (kStateMacroValue, (double) b.value, nullptr);
            macros.appendChild (m, nullptr);
        }

        tree.appendChild (macros, nullptr);
        logMacroValues ("state_saved");
    }

    // The CC mapping table, by SLOT. Written only when at least one mapping
    // exists; a session saved before mappings existed has no such child and
    // restores as "no mappings".
    {
        juce::ValueTree cc (kStateCcMappings);

        for (int t = 0; t < kNumCcTargets; ++t)
        {
            const auto m = ccMapping (t);
            if (! m.mapped) continue;

            juce::ValueTree e (kStateCcMapping);
            e.setProperty (kStateCcTarget, t, nullptr);
            e.setProperty (kStateCcSource, m.source, nullptr);
            e.setProperty (kStateCcNumber, m.ccNumber, nullptr);
            e.setProperty (kStateCcChannel, m.channel, nullptr);
            e.setProperty (kStateCcRangeMin, (double) m.rangeMin, nullptr);
            e.setProperty (kStateCcRangeMax, (double) m.rangeMax, nullptr);
            e.setProperty (kStateCcInvert, m.invert, nullptr);
            e.setProperty (kStateCcSmoothing, (double) m.smoothing, nullptr);
            cc.appendChild (e, nullptr);
        }

        if (cc.getNumChildren() > 0)
            tree.appendChild (cc, nullptr);
    }
   #if KROMOSYNTH_HAS_WCLAP
    // A hosted guest's own clap.state rides in the session beside the instrument id: the id names the
    // bundle, the state is the patch. Written only while that guest is the active engine.
    if (active_ == Active::wclap && wclap_ != nullptr && current_.ok)
    {
        juce::MemoryBlock clapState;
        if (wclap_->saveState (clapState))
            tree.setProperty (kStateWclap, clapState, nullptr);
    }
    if (active_ == Active::wclapRack && wclapRack_ != nullptr && current_.ok)
    {
        // a rack bundle preset: the rack document plus every device's clap.state
        juce::MemoryBlock rackState;
        if (wclapRack_->saveState (rackState))
            tree.setProperty (kStateWclapRack, rackState, nullptr);
    }

    // Rack device CC mappings (device index + param id are stable per rack document, so the table
    // survives instrument reloads; written whenever at least one mapping exists).
    {
        juce::ValueTree cc (kStateWclapRackCc);
        for (int s = 0; s < kMaxRackCcMappings; ++s)
        {
            const auto& m = rackCc_[(size_t) s];
            if (! m.mapped.load()) continue;
            juce::ValueTree e (kStateWclapRackCcEntry);
            e.setProperty (kStateRackCcNumber, m.ccNumber.load(), nullptr);
            e.setProperty (kStateRackCcChannel, m.channel.load(), nullptr);
            e.setProperty (kStateRackCcDevice, m.device.load(), nullptr);
            e.setProperty (kStateRackCcParam, (juce::int64) m.paramId.load(), nullptr);
            e.setProperty (kStateRackCcMin, (double) m.minValue.load(), nullptr);
            e.setProperty (kStateRackCcMax, (double) m.maxValue.load(), nullptr);
            cc.addChild (e, -1, nullptr);
        }
        if (cc.getNumChildren() > 0)
            tree.addChild (cc, -1, nullptr);
    }
   #endif

    juce::MemoryOutputStream out (dest, false);
    tree.writeToStream (out);

    logEvent ("state_saved instrument=\"" + current_.id + "\"");
}

void KromosynthAudioProcessor::setStateInformation (const void* data, int size)
{
    if (data == nullptr || size <= 0) return;

    const auto tree = juce::ValueTree::readFromData (data, (size_t) size);

    // Not ours, or corrupt. Silently ignoring is right -- a host handing us
    // another plugin's block is a host bug, not a reason to lose the session.
    if (! tree.isValid() || ! tree.hasType (kStateTag))
    {
        logEvent ("state_ignored reason=unrecognised size=" + juce::String (size));
        return;
    }

    const auto id = tree.getProperty (kStateInstrument).toString();

    {
        const juce::ScopedLock sl (pendingLock_);
        pendingInstrumentId_ = id;

        // Absent in a session saved before the macro pool existed, which is
        // fine: the instrument then loads with every knob at its default.
        pendingMacroInstrumentId_.clear();
        pendingMacroValues_.clear();

        if (const auto macros = tree.getChildWithName (kStateMacros); macros.isValid())
        {
            pendingMacroInstrumentId_ = macros.getProperty (kStateInstrument).toString();

            for (const auto& m : macros)
                pendingMacroValues_.emplace_back (m.getProperty (kStateMacroLabel).toString(),
                                                  (float) (double) m.getProperty (kStateMacroValue));
        }
       #if KROMOSYNTH_HAS_WCLAP
        pendingWclapState_.reset();
        if (const auto* mb = tree.getProperty (kStateWclap).getBinaryData())
            pendingWclapState_ = *mb;
        pendingWclapRackState_.reset();
        if (const auto* mb = tree.getProperty (kStateWclapRack).getBinaryData())
            pendingWclapRackState_ = *mb;
       #endif
    }

   #if KROMOSYNTH_HAS_WCLAP
    // Rack device CC mappings: plain data (device index + param id + range), so they apply
    // immediately, rack loaded or not — the audio thread only ever reads them under an active rack.
    for (int s = 0; s < kMaxRackCcMappings; ++s)
    {
        auto& m = rackCc_[(size_t) s];
        m.mapped.store (false);
        m.armed.store (false);
        m.ccNumber.store (-1);
        m.channel.store (-1);
    }
    rackCcLearnSlot_.store (-1);
    if (const auto cc = tree.getChildWithName (kStateWclapRackCc); cc.isValid())
        for (const auto& e : cc)
        {
            const int ccNum = (int) e.getProperty (kStateRackCcNumber);
            const int ch = (int) e.getProperty (kStateRackCcChannel);
            const int dev = (int) e.getProperty (kStateRackCcDevice);
            if (ccNum < 0 || dev < 0) continue;
            int slot = -1;
            for (int s = 0; s < kMaxRackCcMappings; ++s)
                if (! rackCc_[(size_t) s].mapped.load()) { slot = s; break; }
            if (slot < 0) break;
            auto& m = rackCc_[(size_t) slot];
            m.ccNumber.store (ccNum);
            m.channel.store (ch);
            m.device.store (dev);
            m.paramId.store ((juce::uint32) (juce::int64) e.getProperty (kStateRackCcParam));
            m.minValue.store ((float) (double) e.getProperty (kStateRackCcMin));
            m.maxValue.store ((float) (double) e.getProperty (kStateRackCcMax));
            m.mapped.store (true);
        }
   #endif

    // The CC mapping table. Absent in a session saved before mappings existed,
    // which means no mappings; present, it replaces whatever is here. Applied
    // synchronously because the table is slot-keyed and needs no engine.
    for (int t = 0; t < kNumCcTargets; ++t)
        clearCcMapping (t);

    if (const auto cc = tree.getChildWithName (kStateCcMappings); cc.isValid())
        for (const auto& e : cc)
        {
            const int t = (int) e.getProperty (kStateCcTarget);
            if (t < 0 || t >= kNumCcTargets) continue;

            // The source string says which kind of mapping it is: "osc:..."
            // restores as an OSC-address mapping, anything else as a CC.
            const auto source = e.getProperty (kStateCcSource).toString();
            if (source.startsWith ("osc:"))
                setOscMapping (t,
                               source.fromFirstOccurrenceOf ("osc:", false, false),
                               (float) (double) e.getProperty (kStateCcRangeMin),
                               (float) (double) e.getProperty (kStateCcRangeMax),
                               (bool) e.getProperty (kStateCcInvert),
                               (float) (double) e.getProperty (kStateCcSmoothing));
            else
                setCcMapping (t,
                              (int) e.getProperty (kStateCcNumber),
                              (int) e.getProperty (kStateCcChannel),
                              (float) (double) e.getProperty (kStateCcRangeMin),
                              (float) (double) e.getProperty (kStateCcRangeMax),
                              (bool) e.getProperty (kStateCcInvert),
                              (float) (double) e.getProperty (kStateCcSmoothing));
        }

    // The OSC port (synthis-cda.2). Absent in a session saved before the
    // receiver existed, which means the default. Reconnects when the receiver
    // exists (Standalone); otherwise just stores the value.
    if (tree.hasProperty (kStateOscPort))
        setOscPort ((int) tree.getProperty (kStateOscPort));

    logEvent ("state_restored instrument=\"" + id + "\" version="
              + tree.getProperty (kStateVersion).toString());

    if (id.isEmpty()) return;

    // A host may call this before OR after prepareToPlay. If the engines are
    // already up, load now -- but on the message thread, because loadInstrument
    // suspends processing and calls updateHostDisplay, and setStateInformation
    // carries no thread guarantee.
    bool ready = false;
   #if KROMOSYNTH_HAS_WCLAP
    // The WCLAP engine is created on demand by loadInstrument, so "ready" only needs a rate.
    ready = ready || wclapRate_ > 0.0;
   #endif
   #if KROMOSYNTH_HAS_FAUST
    ready = ready || faust_ != nullptr;
   #endif
   #if KROMOSYNTH_HAS_SAMPLER
    ready = ready || engine_ != nullptr;
   #endif

    if (! ready) return;   // prepareToPlay will pick it up

    juce::MessageManager::callAsync ([weak = std::weak_ptr<int> (lifetime_), this]
    {
        if (weak.expired()) return;   // the plugin went away before we ran
        loadPendingInstrument();
    });
}

void KromosynthAudioProcessor::loadPendingInstrument()
{
    juce::String id;
    {
        const juce::ScopedLock sl (pendingLock_);
        id = pendingInstrumentId_;
        pendingInstrumentId_.clear();
    }

    if (id.isEmpty()) return;

    const auto outcome = loadInstrument (id);

    // A saved instrument can be gone -- deleted, or the project opened on
    // another machine. Logged rather than silently dropped, because "my
    // instrument did not come back" needs an answer.
    if (! outcome.ok)
        logEvent ("state_load_failed instrument=\"" + id + "\" detail=\"" + outcome.detail + "\"");
}

bool KromosynthAudioProcessor::removeInstrument (const juce::String& id)
{
    JUCE_ASSERT_MESSAGE_THREAD

    // Stop it BEFORE the files move. The engine holds the module bytes in
    // memory, so a removed instrument would keep playing perfectly well and the
    // user would have deleted something that is still making sound -- and the
    // next reload would then fail on a file that is no longer there.
    if (current_.ok && current_.id == id)
    {
        suspendProcessing (true);

       #if KROMOSYNTH_HAS_FAUST
        if (faust_ != nullptr) faust_->panic();
        faustWasm_ = juce::File{};
        faustJson_ = juce::File{};
        faustDeclared_ = InstrumentLibrary::Metadata{};
        faustSpectrogram_.clear();
       #endif

       #if KROMOSYNTH_HAS_WCLAP
        if (wclap_ != nullptr) wclap_->unload();
        if (wclapRack_ != nullptr) wclapRack_->unload();
       #endif

        active_ = Active::none;
        current_ = LoadOutcome{};
        clearMacros();

        suspendProcessing (false);
        refreshLatency();
        updateHostDisplay();
    }

    const bool ok = library_.remove (id);

    logEvent ("instrument_removed id=" + id + " ok=" + juce::String (ok ? 1 : 0)
              + " (moved to Trash)");

    return ok;
}

void KromosynthAudioProcessor::panic()
{
    JUCE_ASSERT_MESSAGE_THREAD

    suspendProcessing (true);

   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr) faust_->panic();
   #endif

    // A key still held on the standalone on-screen keyboard must not stay
    // stuck when panic is pressed. Channel 0 releases every channel; the next
    // block's processNextMidiBuffer injects the note-offs. Inside the suspend
    // window, so the audio thread is not inside processNextMidiBuffer now.
    keyboardState.allNotesOff (0);

    suspendProcessing (false);
    logEvent ("panic");
}

void KromosynthAudioProcessor::triggerTestNote (int midiNote, float velocity, int durationMs)
{
    JUCE_ASSERT_MESSAGE_THREAD

    midiNote   = juce::jlimit (0, 127, midiNote);
    velocity   = juce::jlimit (0.0f, 1.0f, velocity);
    durationMs = juce::jlimit (10, 10000, durationMs);

    // Queued for the next block. The note-off follows on a delay through the
    // message thread rather than being queued now with an offset: a MidiBuffer
    // event offset has to fall inside the block it is drained into, and a test
    // note that never releases is a stuck note -- the exact failure panic()
    // exists to clean up after.
    {
        const juce::ScopedLock sl (testNoteLock_);
        pendingTestNotes_.addEvent (juce::MidiMessage::noteOn (1, midiNote, velocity), 0);
    }

    juce::Timer::callAfterDelay (durationMs,
                                 [this, weak = std::weak_ptr<int> (lifetime_), midiNote]
    {
        if (weak.expired()) return;

        const juce::ScopedLock sl (testNoteLock_);
        pendingTestNotes_.addEvent (juce::MidiMessage::noteOff (1, midiNote), 0);
    });

    logEvent ("test_note note=" + juce::String (midiNote)
              + " vel=" + juce::String (velocity, 2)
              + " ms=" + juce::String (durationMs)
              + " active=" + juce::String (active_ == Active::none ? "none"
                                           : (active_ == Active::sampler ? "sampler"
                                              : (active_ == Active::wclap ? "wclap" : "faust")))
              + " blocks_so_far=" + juce::String (blocksSeen()));
}

void KromosynthAudioProcessor::timerCallback()
{
    // FIRST, and deliberately ABOVE the MIDI gate below.
    //
    // The transient this was built to catch is the first block after the
    // suspend barrier lifts on a load, and no MIDI moved to produce it -- so a
    // drain placed after that early return would never fire for the one case it
    // exists for. It writes nothing when there is nothing new, so calling it
    // unconditionally does not reintroduce the idle chatter the gate prevents.
    drainOverBudgetBlocks();

    const auto events = midiEvents_.load (std::memory_order_relaxed);

    // Nothing new since the last line. An idle plugin must not fill the log,
    // because the log is the only diagnostic surface on a phone.
    if (events == midiLoggedAt_)
        return;

    midiLoggedAt_ = events;

    logEvent ("midi_in events=" + juce::String (events)
              + " on=" + juce::String (midiNoteOns_.load (std::memory_order_relaxed))
              + " off=" + juce::String (midiNoteOffs_.load (std::memory_order_relaxed))
              // Non-zero here means note-on and its note-off arrived in ONE
              // block: a zero-length note, silent whatever the engine does.
              + " zero_length=" + juce::String (midiZeroLength_.load (std::memory_order_relaxed))
              + " last_note=" + juce::String (midiLastNote_.load (std::memory_order_relaxed))
              // Offset of that note within its block. A value far from 0 with a
              // 64-frame block would mean the messages are being placed wrong
              // rather than delivered late.
              + " last_offset=" + juce::String (midiLastOffset_.load (std::memory_order_relaxed))
              + " max_per_block=" + juce::String (midiMaxPerBlock_.load (std::memory_order_relaxed))
              + " blocks=" + juce::String (blocksSeen())
              // The pair that makes silence readable. render_peak=0 with
              // render_blocks large is an instrument that rendered NOTHING
              // audible; render_blocks=0 is a host that never asked us to
              // render. Without both, those are the same silence -- exactly the
              // distinction sampler_render_stats was given for the sampler and
              // the Faust path never had. Logged here rather than on teardown
              // because it fires when MIDI moves, which is when the question
              // "I played and heard nothing" actually gets asked.
              + faustRenderStatsForLog()
              // The deadline reading, alongside the MIDI that provoked it. load
              // is a fraction of the block period: 0.08 is eight per cent of
              // the time available, 1.0 is all of it. over= counts blocks that
              // consumed the whole budget, and is only meaningful against
              // blocks= above.
              + " load_max=" + juce::String (blockLoadMax_.load (std::memory_order_relaxed), 3)
              + " over=" + juce::String (blocksOverBudget_.load (std::memory_order_relaxed))
              // ACTUAL frames, not getBlockSize(). Same defect as engineState
              // had: the host's declared maximum is not the deadline the load
              // fraction was computed against. frames= is printed alongside so
              // a host that varies its block size is visible rather than
              // averaged into one misleading number.
              + " frames=" + juce::String (lastBlockFrames_.load (std::memory_order_relaxed))
              + " budget_ms=" + juce::String (
                    (getSampleRate() > 0.0 && lastBlockFrames_.load (std::memory_order_relaxed) > 0)
                        ? 1000.0 * lastBlockFrames_.load (std::memory_order_relaxed) / getSampleRate()
                        : 0.0, 2)
              // THE CAP QUESTION, on one line. cap= is what the plugin decided
              // the polyphony should be; load_by_voices= is what each voice
              // count actually cost. The bar in C29 is applied by reading the
              // entry at cap= and checking its block count is at least 200.
              //
              // Here rather than in a new event, because this line already
              // fires exactly when MIDI moves -- which is when voices are
              // sounding and the table has anything to say.
              + faustVoiceCapForLog()
              + loadByVoicesForLog());
}

void KromosynthAudioProcessor::recordBlockLoad (int frames, std::int64_t ticks) noexcept
{
    const auto rate = getSampleRate();

    // Before prepareToPlay there is no deadline to be a fraction of. Silently
    // skipping is right: a made-up denominator would produce a plausible number.
    if (frames <= 0 || rate <= 0.0 || ticks < 0)
        return;

    const double elapsed = (double) ticks
                         / (double) juce::Time::getHighResolutionTicksPerSecond();
    const double budget  = (double) frames / rate;
    const auto   load    = (float) (elapsed / budget);

    // Published so the editor can report the deadline this load was measured
    // against, rather than getBlockSize()'s declared maximum. See the member.
    lastBlockFrames_.store (frames, std::memory_order_relaxed);

    // Single writer, so load-then-store rather than a compare-exchange loop.
    // blockLoadRecent_ has a second writer -- engineState() clears it on read --
    // and the race there can only lose one sample of a meter that refreshes
    // twice a second. Worth stating rather than pretending it is airtight.
    if (load > blockLoadRecent_.load (std::memory_order_relaxed))
        blockLoadRecent_.store (load, std::memory_order_relaxed);

    if (load > blockLoadMax_.load (std::memory_order_relaxed))
        blockLoadMax_.store (load, std::memory_order_relaxed);

    // ── load at THIS voice count ────────────────────────────────────
    //
    // The voice count is now read on EVERY block, not only on overruns, and
    // that is a new cost on the ordinary path -- so it is stated rather than
    // buried. A bounded loop over at most 32 non-atomic idle flags, about 190
    // times a second at AUM's 5.33 ms delivery. No allocation, no lock, no
    // syscall, and this thread is the only writer of those flags outside the
    // suspend window.
    //
    // Worth paying because the alternative is inferring the per-voice slope
    // from one undifferentiated maximum, which is exactly the inference C27 was
    // written to stop.
    int voices = -1;
   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr) voices = faust_->activeVoices();
   #endif

    const auto sinceLoad = blocksSinceLoad_.fetch_add (1, std::memory_order_relaxed);

    if (voices >= 0 && sinceLoad >= kLoadTableWarmupBlocks)
    {
        const auto v = (size_t) juce::jlimit (0, kMaxTrackedVoices, voices);

        // The distribution. C30: a maximum alone measures the scheduling tail,
        // so the shape is what the cap has to be judged from.
        const auto bucket = (size_t) juce::jlimit (0, kLoadBuckets - 1,
                                                   (int) (load * 10.0f));
        loadHistogram_[v][bucket].fetch_add (1, std::memory_order_relaxed);

        if (load > loadByVoices_[v].load (std::memory_order_relaxed))
            loadByVoices_[v].store (load, std::memory_order_relaxed);
    }

    // >= 1.0 is the deadline consumed entirely. Whether the host actually
    // glitched depends on its own buffering, so this counts OUR overruns and
    // does not claim a dropout was heard.
    if (load < 1.0f)
        return;

    blocksOverBudget_.fetch_add (1, std::memory_order_relaxed);

    // ── the circumstances, because the count alone answers nothing ──────────
    //
    // See kOverBudgetCaptures. claimed is incremented whether or not a slot is
    // free, so a window with 200 overruns and 8 kept says 200 rather than
    // looking like 8.
    const auto slot = overBudgetClaimed_.fetch_add (1, std::memory_order_relaxed);

    if (slot >= (std::uint32_t) kOverBudgetCaptures)
        return;

    auto& rec = overBudgetBlocks_[slot];
    rec.ticks     = juce::Time::getHighResolutionTicks();
    rec.load      = load;
    rec.elapsedMs = (float) (elapsed * 1000.0);
    rec.budgetMs  = (float) (budget * 1000.0);
    rec.frames    = frames;

    // Already incremented for THIS block at the top of processBlock, so this is
    // one-based and includes the block being recorded. block=3 is the third
    // block the host ever asked for, which is the reading that says "cold".
    rec.blockIndex = blocksSeen_.load (std::memory_order_relaxed);

    // THE discriminating field, and now read ONCE per block above rather than
    // again here. 142% with nothing sounding is a transient by construction --
    // there was no synthesis to be slow. 142% with three voices is the genome,
    // and that is a different decision.
    //
    // Sampled at the END of the block, because this runs from the RAII guard's
    // destructor after the engine has returned. A voice that released partway
    // through is therefore attributed to the lower count, which overstates
    // per-voice cost -- the safe direction to be wrong in when the question is
    // whether a cap is too generous.
    rec.voices = juce::jmax (0, voices);

    // LAST, and the only ordered write in the function. Everything above is a
    // plain store into a slot no other thread reads until this publishes it.
    overBudgetPublished_.fetch_add (1, std::memory_order_release);
}

void KromosynthAudioProcessor::drainOverBudgetBlocks()
{
    JUCE_ASSERT_MESSAGE_THREAD

    // acquire, pairing with the release in recordBlockLoad: every slot below
    // this count is fully written and visible here.
    const auto published = overBudgetPublished_.load (std::memory_order_acquire);

    if (published == overBudgetDrained_)
        return;

    const auto claimed    = overBudgetClaimed_.load (std::memory_order_relaxed);
    const auto nowTicks   = juce::Time::getHighResolutionTicks();
    const auto perSecond  = (double) juce::Time::getHighResolutionTicksPerSecond();

    for (auto i = overBudgetDrained_; i < published; ++i)
    {
        const auto& rec = overBudgetBlocks_[i];

        // WALL CLOCK, reconstructed rather than taken now. The audio thread can
        // read a monotonic tick count and cannot format a date, and this line is
        // written up to 500 ms after the block it describes -- so a drain-time
        // timestamp would place a load transient half a second away from the
        // instrument_load line it belongs to, and break the one correlation
        // this whole mechanism exists to make.
        const auto ageMs = 1000.0 * (double) (nowTicks - rec.ticks) / perSecond;
        const auto at    = juce::Time::getCurrentTime()
                         - juce::RelativeTime::milliseconds ((juce::int64) ageMs);

        // elapsed_ms as well as load, because 142% of 42.67 ms is a 60 ms block
        // and no reader should have to do that multiplication to see it.
        logEvent ("block_over_budget n=" + juce::String (i + 1)
                  + "/" + juce::String (kOverBudgetCaptures)
                  + " at=" + at.toISO8601 (true)
                  + " age_ms=" + juce::String (ageMs, 1)
                  + " load=" + juce::String (rec.load, 3)
                  + " elapsed_ms=" + juce::String (rec.elapsedMs, 2)
                  + " budget_ms=" + juce::String (rec.budgetMs, 2)
                  + " frames=" + juce::String (rec.frames)
                  + " block=" + juce::String (rec.blockIndex)
                  + " voices=" + juce::String (rec.voices)
                  + " over_since_load=" + juce::String (claimed));
    }

    overBudgetDrained_ = published;
}

void KromosynthAudioProcessor::rearmLoadMeasurement()
{
    JUCE_ASSERT_MESSAGE_THREAD

    // BEFORE resetting, so an overrun captured under the previous instrument is
    // logged rather than discarded by the load that replaced it. Same thread as
    // the timer's own drain, so the two cannot interleave.
    drainOverBudgetBlocks();

    // Writing counters the audio thread also writes is safe ONLY because the
    // caller holds the suspend window: processBlock cannot be in flight, and no
    // later block can enter until the barrier lifts. The CriticalSection both
    // sides take supplies the happens-before edge, so relaxed is enough here.
    overBudgetClaimed_.store (0, std::memory_order_relaxed);
    overBudgetPublished_.store (0, std::memory_order_relaxed);
    overBudgetDrained_ = 0;

    // The table too, and the warmup counter with it. A table carried across a
    // load would average this genome's cost with the last one's and there would
    // be nothing in the reading to reveal it.
    for (int v = 0; v <= kMaxTrackedVoices; ++v)
    {
        loadByVoices_[(size_t) v].store (0.0f, std::memory_order_relaxed);

        for (int b = 0; b < kLoadBuckets; ++b)
            loadHistogram_[(size_t) v][(size_t) b].store (0, std::memory_order_relaxed);
    }

    blocksSinceLoad_.store (0, std::memory_order_relaxed);
}

juce::String KromosynthAudioProcessor::faustVoiceCapForLog() const
{
   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr && faust_->isLoaded())
        return " cap=" + juce::String (faustVoices_);
   #endif
    return {};
}

juce::String KromosynthAudioProcessor::loadByVoicesForLog() const
{
    juce::String out;

    for (int v = 0; v <= kMaxTrackedVoices; ++v)
    {
        std::uint32_t counts[kLoadBuckets];
        std::uint32_t n = 0;

        for (int b = 0; b < kLoadBuckets; ++b)
        {
            counts[b] = loadHistogram_[(size_t) v][(size_t) b].load (std::memory_order_relaxed);
            n += counts[b];
        }

        // Never seen, so omitted. 33 rows of zeroes would bury the three that
        // carry the answer.
        if (n == 0)
            continue;

        // Bucket 10 is [1.0, 1.1), so 10 and above IS over budget. Derived
        // from the same histogram rather than counted separately -- two
        // counters for one quantity is two things that can disagree, which is
        // how C26's ladder went unnoticed in three places at once.
        std::uint32_t over = 0;
        for (int b = 10; b < kLoadBuckets; ++b) over += counts[b];

        // Reported as the bucket's LOWER EDGE, so p50=0.6 means the median
        // block fell in [0.6, 0.7). Coarse and stated, rather than a
        // false-precision interpolation across a bucket nothing was measured
        // inside.
        //
        // CEIL, AND AT LEAST 1. Written first as (uint32)(q * n), which is 0
        // whenever q * n < 1 -- and `seen >= 0` is true at the first bucket, so
        // a single block at 0.8 reported p50=0.0. Wrong precisely when the
        // sample is thin, which is the case the bar most needs to distrust.
        // Caught by replicating this lambda outside the plugin and testing it
        // against hand-worked cases, not by reading it.
        const auto quantile = [&counts, n] (double q)
        {
            const auto target = juce::jmax ((std::uint32_t) 1,
                                            (std::uint32_t) std::ceil (q * (double) n));
            std::uint32_t seen = 0;

            for (int b = 0; b < kLoadBuckets; ++b)
            {
                seen += counts[b];
                if (seen >= target) return b;
            }

            return kLoadBuckets - 1;
        };

        out << (out.isEmpty() ? " load_dist=" : " ")
            << juce::String (v) << ":n=" << juce::String ((int) n)
            << ",p50=" << juce::String (quantile (0.50) / 10.0, 1)
            << ",p99=" << juce::String (quantile (0.99) / 10.0, 1)
            << ",max=" << juce::String (loadByVoices_[(size_t) v].load (
                                            std::memory_order_relaxed), 3)
            << ",over=" << juce::String ((int) over);
    }

    return out;
}

juce::String KromosynthAudioProcessor::faustRenderStatsForLog() const
{
   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr && faust_->isLoaded())
        return " render_peak=" + juce::String (faust_->peakSinceReset(), 6)
             + " render_blocks=" + juce::String (faust_->blocksRendered());
   #endif
    return {};
}

KromosynthAudioProcessor::LoadOutcome
KromosynthAudioProcessor::loadInstrument (const juce::String& id)
{
    JUCE_ASSERT_MESSAGE_THREAD

    // Whichever engine ends up active on any of the return paths below, the host hears its latency.
    struct RefreshLatencyOnExit
    {
        KromosynthAudioProcessor& p;
        ~RefreshLatencyOnExit() { p.refreshLatency(); }
    } refreshLatencyOnExit { *this };

    LoadOutcome outcome;
    outcome.id = id;

    // The folder decides which engine plays it -- an instrument.sfz is a
    // rendered sample set, an instrument.wasm plus its .json is a live Faust
    // program. The shell calls one function either way and does not have to
    // know, because the artefact already does.
    const auto resolved = library_.resolve (id);

    if (resolved.kind == InstrumentLibrary::Kind::none)
    {
        // resolve rejects ids containing separators or ".." as well as ones
        // that simply are not there, and deliberately does not distinguish:
        // telling a caller which of the two happened is a directory oracle.
        outcome.detail = "no such instrument in the local library";
       #if ! KROMOSYNTH_HAS_WCLAP
        // A rack folder resolves as "none" in a build without the WCLAP host, which reads as a
        // missing instrument. Say what is actually wrong: the entry is there, this build cannot play it.
        if (! id.containsAnyOf ("/\\") && ! id.contains ("..")
            && InstrumentLibrary::root().getChildFile (id).getChildFile ("rack.json").existsAsFile())
            outcome.detail = "This is a rack, and this build of Synth.is cannot play racks. Update to the latest version.";
       #endif
        logEvent ("instrument_load_rejected id=" + id);
        return outcome;
    }

   #if KROMOSYNTH_HAS_WCLAP
    if (resolved.kind == InstrumentLibrary::Kind::wclapRack)
    {
        if (wclapRate_ <= 0.0)
        {
            outcome.detail = "plugin not activated by the host yet";
            logEvent ("instrument_load_deferred id=" + id);
            return outcome;
        }

        suspendProcessing (true);

        if (wclapRack_ == nullptr)
            wclapRack_ = std::make_unique<WclapRack>();

        const auto dataDir = InstrumentLibrary::containerRoot().getChildFile ("wclap-rack-data")
                                                               .getChildFile (id);
        const auto r = wclapRack_->load (resolved.primary, dataDir, wclapRate_, wclapBlock_);

        if (r.ok)
        {
            active_ = Active::wclapRack;
            clearMacros();

            juce::MemoryBlock saved;
            {
                const juce::ScopedLock sl (pendingLock_);
                saved = pendingWclapRackState_;
                pendingWclapRackState_.reset();
            }
            if (saved.getSize() > 0 && ! wclapRack_->loadState (saved.getData(), saved.getSize()))
                logEvent ("wclap_rack_state_load_failed id=" + id);
        }
        else if (active_ == Active::wclapRack)
            active_ = Active::none;

        suspendProcessing (false);

        outcome.ok = r.ok;
        outcome.detail = r.detail;
        outcome.tailSeconds = 2.0;
        logEvent ("instrument_load id=" + id + " kind=wclap-rack ok=" + juce::String (r.ok ? 1 : 0)
                  + " devices=" + juce::String (r.numDevices) + " ms=" + juce::String (r.loadMs, 1));
        if (r.ok)
            current_ = outcome;
        return outcome;
    }

    if (resolved.kind == InstrumentLibrary::Kind::wclap)
    {
        if (wclapRate_ <= 0.0)
        {
            outcome.detail = "plugin not activated by the host yet";
            logEvent ("instrument_load_deferred id=" + id);
            return outcome;
        }

        suspendProcessing (true);

        if (wclap_ == nullptr)
            wclap_ = std::make_unique<WclapEngine>();

        // Whatever was sounding goes with the previous engine's voices; the guest is created fresh.
       #if KROMOSYNTH_HAS_FAUST
        if (faust_ != nullptr) faust_->panic();
       #endif

        const auto dataDir = InstrumentLibrary::containerRoot().getChildFile ("wclap-data")
                                                               .getChildFile (id);
        const auto r = wclap_->load (resolved.primary, dataDir, wclapRate_, wclapBlock_);

        if (r.ok)
        {
            active_ = Active::wclap;

            // A hosted guest has its own parameters; the genome sliders the pool
            // was bound to belong to the engine that has just gone quiet.
            clearMacros();

            juce::MemoryBlock saved;
            {
                const juce::ScopedLock sl (pendingLock_);
                saved = pendingWclapState_;
                pendingWclapState_.reset();
            }

            if (saved.getSize() > 0 && ! wclap_->loadState (saved.getData(), saved.getSize()))
                logEvent ("wclap_state_load_failed id=" + id + " bytes=" + juce::String ((juce::int64) saved.getSize()));
        }
        else if (active_ == Active::wclap)
            active_ = Active::none;

        suspendProcessing (false);

        outcome.ok = r.ok;
        outcome.detail = r.detail;
        outcome.tailSeconds = 2.0;   // a guest's tail is its own; a fixed allowance until it can say

        logEvent ("instrument_load id=" + id + " kind=wclap ok=" + juce::String (r.ok ? 1 : 0)
                  + " plugin=\"" + r.pluginName + "\" ms=" + juce::String (r.loadMs, 1)
                  + (r.ok ? juce::String() : " detail=\"" + r.detail + "\""));

        if (r.ok)
            current_ = outcome;

        updateHostDisplay();
        return outcome;
    }

    // Any other engine is about to take over: let go of the guest (its Wasm memory is large).
    if (wclap_ != nullptr && wclap_->isLoaded())
    {
        suspendProcessing (true);
        wclap_->unload();
        if (active_ == Active::wclap || active_ == Active::wclapRack) active_ = Active::none;
        suspendProcessing (false);
    }
   #endif

   #if KROMOSYNTH_HAS_FAUST
    if (resolved.kind == InstrumentLibrary::Kind::faust)
    {
        if (faust_ == nullptr)
        {
            outcome.detail = "plugin not activated by the host yet";
            logEvent ("instrument_load_deferred id=" + id);
            return outcome;
        }

        // A second load while the first is still measuring would call
        // faust_->load() underneath a background render -- new module bytes
        // swapped in while the old ones are being rendered through. The shell
        // disables the list during a load, so this is the backstop for anything
        // that reaches the processor another way.
        if (measuring_.load (std::memory_order_relaxed))
        {
            outcome.detail = "still measuring the previous instrument";
            logEvent ("instrument_load_busy id=" + id);
            return outcome;
        }

        suspendProcessing (true);

        // The capture window is PER INSTRUMENT, which is what removes the
        // arithmetic from the correlation: an over-budget line below this load's
        // instrument_load line is about this instrument by construction, and
        // over_since_load counts only its overruns. Inside the barrier because
        // it writes counters the audio thread also writes.
        rearmLoadMeasurement();

        // Whatever was sounding must stop before the module bytes go away.
        // Without this, loading a second instrument to escape a stuck drone
        // would be the natural thing to try and would not work.
        faust_->panic();

        faustWasm_ = resolved.primary;
        faustJson_ = resolved.metadata;

        // What the artefact declares about itself. Read here rather than in
        // applyFaustTrim, which also runs on a sample-rate change and must not
        // touch the disk on that path.
        faustDeclared_ = InstrumentLibrary::readSidecar (resolved.primary.getParentDirectory());

        // ONE voice to start. Measuring needs an instance, and the polyphony
        // that measurement implies is not known until it has run.
        const auto r = faust_->load (faustWasm_, faustJson_, faustRate_,
                                     faustBlock_, 1);

        if (r.ok)
        {
            active_ = Active::faust;

            // Before the measurement, which does not depend on it: the pool
            // only needs the slider list, and that exists as soon as the JSON
            // has been read. Inside the same suspend window, so the audio
            // thread never sees a half-bound pool.
            bindMacros (id);
        }
        else
        {
            clearMacros();
        }

        // INSIDE the suspend window. applyFaustTrim renders through
        // FaustEngine::process, which is the same call the audio thread makes,
        // on the same voices and the same shared mix buffer. Measuring after
        // releasing the barrier raced the audio thread and produced a raw peak
        // of 23182060 -- an audible bang, and a -159 dB trim that silenced
        // every instrument loaded afterwards.
        //
        // THE RENDER NOW HAPPENS ON A BACKGROUND THREAD, and the barrier is
        // what makes that safe rather than reckless: processing is suspended,
        // so the audio thread is not in process() and cannot enter it. The
        // background thread therefore has the engine to itself, exactly as the
        // message thread did. What changes is only WHICH thread waits: the
        // message thread returns immediately and the UI stays alive, instead of
        // freezing for the one to three seconds a 105-second measurement takes.
        //
        // suspendProcessing(false) moves with the measurement. Resuming here
        // would open the barrier while the render was still running, which is
        // precisely the race the comment above describes.
        // Read ONCE. This hashes instrument.wasm, and calling it in the
        // condition and again for the value would do that twice.
        auto cached = r.ok ? cachedMeasurement() : std::nullopt;

        if (r.ok && ! runtimeMeasurementNeeded())
        {
            applyFaustTrim();
            suspendProcessing (false);
        }
        else if (r.ok && cached.has_value())
        {
            // MEASURED BEFORE, on this runtime, at this rate, from these exact
            // module bytes. Nothing the measurement depends on has changed, so
            // re-deriving it would spend seconds reproducing numbers already on
            // disk -- which is what switching back and forth between two
            // instruments used to do every time.
            applyFaustMeasurement (*cached, 0.0);
            suspendProcessing (false);

            logEvent ("faust_measure_cached id=" + id
                      + " peak=" + juce::String (cached->peak, 6)
                      + " rtf=" + juce::String (cached->rtf, 1)
                      + " voices=" + juce::String (faustVoices_));
        }
        else if (r.ok)
        {
            faust_->setOutputGain (1.0f);
            measuring_.store (true, std::memory_order_relaxed);

            const auto startedAt = juce::Time::getMillisecondCounterHiRes();

            measurePool_.addJob ([this, id, startedAt,
                                  weak = std::weak_ptr<int> (lifetime_)]
            {
                // The pool is joined before faust_ is destroyed -- see where it
                // is declared -- so the engine is alive for the render itself.
                // The weak_ptr guards the hop back, which goes through the
                // message queue and can outlive the processor.
                auto measured = faust_->measure();
                const auto ms = juce::Time::getMillisecondCounterHiRes() - startedAt;

                juce::MessageManager::callAsync (
                    [this, weak, id, measured = std::move (measured), ms]
                {
                    if (weak.expired()) return;

                    applyFaustMeasurement (measured, ms);
                    suspendProcessing (false);
                    measuring_.store (false, std::memory_order_relaxed);

                    // Written AFTER applying, so a cache is only ever left
                    // behind by a measurement that was actually used.
                    writeCachedMeasurement (measured);

                    LoadOutcome done;
                    done.id = id;
                    done.ok = true;
                    {
                        const juce::ScopedLock sl (outcomeLock_);
                        lastOutcome_ = done;
                    }
                    current_ = done;

                    logEvent ("instrument_measured id=" + id
                              + " ms=" + juce::String (ms, 1));
                    updateHostDisplay();
                });
            });
        }

        if (! r.ok)
            suspendProcessing (false);

        outcome.ok = r.ok;
        outcome.detail = r.detail;

        logEvent ("instrument_load id=" + id + " kind=faust"
                  + " ok=" + juce::String (r.ok ? 1 : 0)
                  + " dsp=\"" + r.dspName + "\""
                  // faustVoices_, not r.voices. The load deliberately
                  // instantiates ONE voice so the genome can be measured, and
                  // applyFaustTrim resizes to the measured cap afterwards.
                  // Reporting r.voices printed "voices=1" in the same
                  // millisecond as faust_measure printing "voices=32", which
                  // leaves a reader of the log unable to tell which is true.
                  + " voices=" + juce::String (faustVoices_)
                  + " gate=" + juce::String (r.hasGate ? 1 : 0)
                  + (r.detail.isEmpty() ? juce::String()
                                        : " detail=\"" + r.detail + "\""));

        if (r.ok)
            current_ = outcome;

        updateHostDisplay();
        return outcome;
    }
   #else
    if (resolved.kind == InstrumentLibrary::Kind::faust)
    {
        // No Faust engine in this build, and the sampler must NOT be handed a
        // .wasm. Falling through did exactly that: sfizz parsed
        // instrument.wasm as SFZ and reported "loadSfzFile returned false;
        // parse errors go to stderr" for an artefact that was never an SFZ.
        // The error named the wrong subsystem and pointed a reader at the wrong
        // file -- which is how the first instrument acquired on iOS looked like
        // a corrupt sample set rather than an unsupported engine.
        //
        // iOS is the configuration that arrives here. wasmtime cannot ship on
        // it -- its C API offers only Cranelift and Winch and both are JIT --
        // so KROMOSYNTH_BUILD_FAUST stays off until FaustEngine.cpp has a wasm3
        // backend. See the platform block in the top-level CMakeLists.
        outcome.detail = "this is a live Faust instrument, and this build has no "
                         "Faust engine";

        logEvent ("instrument_load_unsupported id=" + id + " kind=faust"
                  + " -- built without KROMOSYNTH_BUILD_FAUST, nothing was loaded");

        return outcome;
    }
   #endif

    const auto file = resolved.primary;

    if (engine_ == nullptr)
    {
        // prepareToPlay has not run, so there is nothing to load into and no
        // sample rate to load at. Recording the request would mean a pending
        // state the rest of this file does not have; the shell can retry once
        // the host activates the plugin.
        outcome.detail = "plugin not activated by the host yet";
        logEvent ("instrument_load_deferred id=" + id);
        return outcome;
    }

    // Same barrier as prepareToPlay, for the same reason: loadSfzFile is OFF
    // (sfizz.hpp:118-120) and must not run while a render is in flight. That
    // the caller here is JavaScript on the message thread rather than the host
    // changes nothing about sfizz's requirement.
    suspendProcessing (true);

    // Here as well as on the Faust path, so that over_since_load means what it
    // says whichever engine loaded last. The voice-cap question is Faust's
    // alone, but a sampler load that left the window open would make the next
    // Faust reading span two instruments while still being labelled per-load --
    // a field that lies is worse than one that is missing.
    rearmLoadMeasurement();

    const auto result = engine_->load (file);

    // A sample set has no sliders. Whatever the previous Faust genome bound
    // would otherwise keep its names and hand the host knobs that do nothing.
    if (result.ok)
        clearMacros();

    suspendProcessing (false);

    outcome.ok = result.ok;
    outcome.numRegions = result.numRegions;
    outcome.tailSeconds = result.tailSeconds;
    outcome.detail = result.detail;

    logEvent ("instrument_load id=" + id
              + " ok=" + juce::String (result.ok ? 1 : 0)
              + " regions=" + juce::String (result.numRegions)
              + " ms=" + juce::String (result.loadMs, 1)
              + " tail_s=" + juce::String (result.tailSeconds, 3)
              + (result.detail.isEmpty() ? juce::String()
                                         : " detail=\"" + result.detail + "\""));

    if (result.ok)
    {
        current_ = outcome;
        active_ = Active::sampler;
    }

    // The host's reported latency and tail are now stale. Tail in particular:
    // a host that cached 8.3 s from the previous instrument will truncate or
    // over-render this one.
    updateHostDisplay();

    return outcome;
}

void KromosynthAudioProcessor::refreshLatency()
{
    // Only a wclap-rack has latency to report today: its active devices' summed clap.latency
    // (WclapRack::reportedLatency). Every other engine is zero-latency. setLatencySamples notifies
    // the host only when the value changes.
    int latency = 0;
   #if KROMOSYNTH_HAS_WCLAP
    if (active_ == Active::wclapRack && wclapRack_ != nullptr && wclapRack_->isLoaded())
        latency = (int) wclapRack_->reportedLatency();
   #endif
    if (latency != getLatencySamples())
    {
        setLatencySamples (latency);
        logEvent ("latency_reported samples=" + juce::String (latency));
    }
}

void KromosynthAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    logEvent ("prepareToPlay sampleRate=" + juce::String (sampleRate)
              + " blockSize=" + juce::String (samplesPerBlock));

    // Any diagnostic note still queued belongs to the previous configuration.
    // Dropped rather than carried across: a note-on whose note-off was queued
    // before a rate change would be delivered without its release.
    {
        const juce::ScopedLock sl (testNoteLock_);
        pendingTestNotes_.clear();
    }

    // The CC-mapping scratch buffer (synthis-cda.1) is filled on the audio
    // thread when a mapped CC is consumed, so its storage is reserved here,
    // off the audio thread. ensureSize takes BYTES, not events: each event
    // costs its data plus a 6-byte header, so this reserves 16 bytes per
    // sample position of the host block — any channel-voice event (3 data
    // bytes) with room for several events sharing a position. A block denser
    // than that can still allocate; nothing on the audio thread depends on
    // the reservation, it only keeps the common case allocation-free.
    ccFilteredMidi_.ensureSize ((size_t) samplesPerBlock * 16 + 64);

   #if KROMOSYNTH_HAS_SAMPLER
    // ── The OFF-thread barrier ───────────────────────────────────────────
    //
    // loadSfzFile, setSampleRate and setSamplesPerBlock are all documented OFF
    // (sfizz.hpp:118-120, :278-280, :293-295): they must not run while another
    // thread is inside an RT function. JUCE's contract says prepareToPlay is
    // not concurrent with processBlock, but a contract is not a barrier and
    // hosts do change sample rate mid-session.
    //
    // suspendProcessing IS the barrier, read out of JUCE 9.0.1 rather than
    // assumed:
    //
    //   • Both wrappers hold AudioProcessor::getCallbackLock() across the
    //     WHOLE processBlock call and test isSuspended() INSIDE that lock
    //     (juce_audio_plugin_client_AU_1.mm:2189-2203,
    //      juce_audio_plugin_client_VST3.cpp:3714-3735).
    //   • suspendProcessing takes the same lock
    //     (juce_AudioProcessor.cpp:583-587).
    //
    // So it cannot return while a block is in flight, and no later block can
    // enter our code until we clear the flag. It also supplies the
    // happens-before edge for engine_ itself.
    //
    // One AU path calls prepareToPlay while ALREADY holding that lock
    // (AU_1.mm:804-809, the offline-render property setter). juce::CriticalSection
    // is a recursive pthread mutex (juce_SharedCode_posix.h:42), so this
    // re-acquires rather than deadlocking — and on that path the audio thread
    // is already excluded by the same lock, so it does not need to be a
    // barrier.
    //
    // HELD AS A SOURCE READING, not a measurement, and scoped to these two
    // wrappers at this JUCE pin.

    suspendProcessing (true);

    if (engine_ == nullptr)
        engine_ = std::make_unique<SamplerEngine>();

    engine_->prepare (sampleRate, samplesPerBlock);

    // Load once. A later prepareToPlay at a different rate re-prepares only:
    // Synth::setSampleRate (Synth.cpp:1073) retunes voices and resources in
    // place and needs no reload.
    if (! engine_->isLoaded())
    {
        const auto file = sfzFile();
        const auto result = engine_->load (file);

        logEvent ("sampler_load ok=" + juce::String (result.ok ? 1 : 0)
                  + " regions=" + juce::String (result.numRegions)
                  + " voices=" + juce::String (result.numVoices)
                  // The mapped range, because an instrument that plays nothing
                  // from a hardware keyboard and everything from an on-screen
                  // one is usually being played outside it.
                  + " keys=" + juce::String (engine_->mappedKeyRange().getStart())
                  + "-" + juce::String (engine_->mappedKeyRange().getEnd())
                  + " ms=" + juce::String (result.loadMs, 1)
                  + " tail_s=" + juce::String (result.tailSeconds, 3)
                  + " tail_ms=" + juce::String (result.tailMs, 1)
                  + (result.detail.isEmpty() ? juce::String()
                                             : " detail=\"" + result.detail + "\"")
                  + " path=" + file.getFullPathName());

        // Without this the compiled-in default SFZ loads and then plays
        // nothing, because processBlock routes on active_ rather than on
        // whichever engine happens to be non-null.
        if (result.ok)
            active_ = Active::sampler;

        // §G4: five voices per note on an XY instrument, at every position,
        // because sfizz does not cull voices whose amplitude modulation has
        // driven them to zero. At sfizz's default 64 (Config.h:37) that is
        // about twelve simultaneous notes. Logged rather than remembered, and
        // deliberately NOT changed with setNumVoices — voice stealing is
        // audible and that decision should follow a measurement.
    }

    suspendProcessing (false);
   #endif

   #if KROMOSYNTH_HAS_FAUST
    suspendProcessing (true);

    if (faust_ == nullptr)
        faust_ = std::make_unique<FaustEngine>();

    // Recorded here rather than inside reloadFaustIfNeeded, which returns
    // early when no instrument is set. loadInstrument needs a rate and a block
    // size to load AT, and the only place they arrive is here.
    faustRate_ = sampleRate;
    faustBlock_ = samplesPerBlock;

    reloadFaustIfNeeded (sampleRate, samplesPerBlock);

    suspendProcessing (false);
   #endif

   #if KROMOSYNTH_HAS_WCLAP
    suspendProcessing (true);
    const bool wclapChanged = ! juce::approximatelyEqual (wclapRate_, sampleRate) || wclapBlock_ < samplesPerBlock;
    wclapRate_ = sampleRate;
    wclapBlock_ = samplesPerBlock;

    // A loaded guest has the old rate and block size baked into its activation: re-activate it, with
    // its own clap.state carried across.
    if (wclapChanged && wclap_ != nullptr && wclap_->isLoaded() && ! wclap_->reactivate (sampleRate, samplesPerBlock))
    {
        logEvent ("wclap_reactivate_failed");
        if (active_ == Active::wclap || active_ == Active::wclapRack) active_ = Active::none;
    }
    // The same for a rack: its devices were activated with the old rate and max block, and a CLAP
    // plugin must never be handed a block longer than that (synthis-uhm.20).
    if (wclapChanged && wclapRack_ != nullptr && wclapRack_->isLoaded() && ! wclapRack_->reactivate (sampleRate, samplesPerBlock))
    {
        logEvent ("wclap_rack_reactivate_failed");
        if (active_ == Active::wclapRack) active_ = Active::none;
    }
    suspendProcessing (false);
    refreshLatency();
   #endif

    // If setStateInformation ran first, this is where the instrument it named
    // actually gets loaded -- the engines only exist now.
    loadPendingInstrument();
}

// ── macro pool ─────────────────────────────────────────────────────────────

KromosynthAudioProcessor::MacroBinding KromosynthAudioProcessor::macroBinding (int slot) const
{
    MacroBinding b;

    if (slot < 0 || slot >= kNumMacros || macros_[(size_t) slot] == nullptr)
        return b;

    const auto& s = macroSlots_[(size_t) slot];
    if (s.byteOffset < 0)
        return b;

    b.label = s.label;
    b.minimum = s.minimum;
    b.maximum = s.maximum;
    b.init = s.init;
    b.value = s.minimum + macros_[(size_t) slot]->get() * (s.maximum - s.minimum);
    return b;
}

// ── MIDI CC mapping (synthis-cda.1) ─────────────────────────────────────────
//
// Targets 0..15 are the macro slots BY SLOT, then attack/decay/sustain/release/
// output. Each block, a mapped CC's 7-bit value is converted to 0..1, ranged
// and inverted, one-pole smoothed at block rate, and written to the target
// parameter with setValueNotifyingHost so the engine hears it (processBlock
// reads every one of these parameters per block) and the host sees it. A
// mapped CC is removed from the buffer the engines receive; unmapped CCs are
// left alone (the Faust engine already reacts to CC64, the sampler's SFZ
// declares its own CC modulations).

juce::String KromosynthAudioProcessor::ccTargetName (int target)
{
    if (target < 0 || target >= kNumCcTargets) return {};
    if (target < kNumMacros) return "macro" + juce::String (target + 1);
    switch (target - kNumMacros)
    {
        case 0:  return "attack";
        case 1:  return "decay";
        case 2:  return "sustain";
        case 3:  return "release";
        default: return "output";
    }
}

int KromosynthAudioProcessor::ccTargetFromName (const juce::String& name)
{
    const auto n = name.trim().toLowerCase();
    if (n == "attack")  return kNumMacros;
    if (n == "decay")   return kNumMacros + 1;
    if (n == "sustain") return kNumMacros + 2;
    if (n == "release") return kNumMacros + 3;
    if (n == "output")  return kNumMacros + 4;
    const int slot = n.getIntValue();
    if (slot >= 1 && slot <= kNumMacros) return slot - 1;
    return -1;
}

juce::AudioParameterFloat* KromosynthAudioProcessor::ccTargetParam (int target) const noexcept
{
    if (target < 0 || target >= kNumCcTargets) return nullptr;
    if (target < kNumMacros) return macros_[(size_t) target];
    switch (target - kNumMacros)
    {
        case 0:  return attackS_;
        case 1:  return decayS_;
        case 2:  return sustain_;
        case 3:  return releaseS_;
        default: return outputLevelDb_;
    }
}

float KromosynthAudioProcessor::ccTargetValue (int target) const
{
    // Normalised 0..1 read. get() is the RAW value (seconds/dB for the ADSR
    // and output targets), and getValue() is private on AudioParameterFloat,
    // so normalise through the public convertTo0to1 of RangedAudioParameter —
    // the same mapping the host's getValue() applies.
    if (auto* p = ccTargetParam (target)) return p->convertTo0to1 (p->get());
    return 0.0f;
}

KromosynthAudioProcessor::ControlInfo KromosynthAudioProcessor::controlInfo (int target) const
{
    ControlInfo c;
    auto* p = ccTargetParam (target);
    if (p == nullptr) return c;

    if (target < kNumMacros)
    {
        const auto b = macroBinding (target);
        c.bound = b.label.isNotEmpty();
        c.label = c.bound ? b.label : "Macro " + juce::String (target + 1);
        c.raw = b.value;
        c.rawMin = b.minimum;
        c.rawMax = b.maximum;
        return c;
    }

    const auto name = ccTargetName (target);
    c.bound = true;
    c.label = name.substring (0, 1).toUpperCase() + name.substring (1);
    c.unit = name == "output" ? "dB" : (name == "sustain" ? "" : "s");
    c.raw = p->get();
    c.rawMin = p->getNormalisableRange().start;
    c.rawMax = p->getNormalisableRange().end;
    return c;
}

void KromosynthAudioProcessor::setControlValue (int target, float normalised)
{
    if (auto* p = ccTargetParam (target))
        p->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, normalised));
}

void KromosynthAudioProcessor::setCcLearnTarget (int target) noexcept
{
    ccLearnTarget_.store (target >= 0 && target < kNumCcTargets ? target : -1,
                          std::memory_order_release);
}

void KromosynthAudioProcessor::seedCcFilterState (int target)
{
    if (auto* p = ccTargetParam (target))
    {
        // The filter state is in the target's normalised 0..1, so seed it
        // with convertTo0to1(get()), not the raw get() (release's 1.5 s
        // default would otherwise seed the 0..1 filter with 1.5).
        const float v = p->convertTo0to1 (p->get());
        ccLastRaw_[(size_t) target].store (v, std::memory_order_relaxed);
        ccSmoothed_[(size_t) target].store (v, std::memory_order_relaxed);
        ccApplied_[(size_t) target].store (v, std::memory_order_relaxed);
    }
}

void KromosynthAudioProcessor::setCcMapping (int target, int ccNumber, int channel,
                                             float rangeMin, float rangeMax, bool invert, float smoothing)
{
    if (target < 0 || target >= kNumCcTargets) return;

    auto& m = ccMappings_[(size_t) target];
    m.ccNumber.store (ccNumber, std::memory_order_relaxed);
    m.channel.store (channel, std::memory_order_relaxed);
    m.rangeMin.store (juce::jlimit (0.0f, 1.0f, rangeMin), std::memory_order_relaxed);
    m.rangeMax.store (juce::jlimit (0.0f, 1.0f, rangeMax), std::memory_order_relaxed);
    m.invert.store (invert, std::memory_order_relaxed);
    m.smoothing.store (juce::jlimit (0.0f, 1.0f, smoothing), std::memory_order_relaxed);
    m.oscAddress.clear();   // a CC mapping carries no OSC address
    m.sourceKind.store (ccNumber >= 0 ? 1 : 0, std::memory_order_relaxed);
    m.mapped.store (ccNumber >= 0, std::memory_order_release);

    seedCcFilterState (target);
}

void KromosynthAudioProcessor::setOscMapping (int target, const juce::String& address,
                                              float rangeMin, float rangeMax, bool invert, float smoothing)
{
    // Message thread. The same table as a CC mapping, with sourceKind 2 and
    // the address in place of cc/channel. The audio thread never reads the
    // address: OSC matching happens in the OSC callback, on this thread.
    if (target < 0 || target >= kNumCcTargets) return;

    auto& m = ccMappings_[(size_t) target];
    m.ccNumber.store (-1, std::memory_order_relaxed);
    m.channel.store (-1, std::memory_order_relaxed);
    m.rangeMin.store (juce::jlimit (0.0f, 1.0f, rangeMin), std::memory_order_relaxed);
    m.rangeMax.store (juce::jlimit (0.0f, 1.0f, rangeMax), std::memory_order_relaxed);
    m.invert.store (invert, std::memory_order_relaxed);
    m.smoothing.store (juce::jlimit (0.0f, 1.0f, smoothing), std::memory_order_relaxed);
    m.oscAddress = address;
    m.sourceKind.store (2, std::memory_order_relaxed);
    m.mapped.store (true, std::memory_order_release);

    seedCcFilterState (target);
}

void KromosynthAudioProcessor::clearCcMapping (int target)
{
    setCcMapping (target, -1, -1, 0.0f, 1.0f, false, 0.0f);
}

KromosynthAudioProcessor::CcMappingInfo KromosynthAudioProcessor::ccMapping (int target) const
{
    CcMappingInfo info;
    if (target < 0 || target >= kNumCcTargets) return info;

    const auto& m = ccMappings_[(size_t) target];
    info.mapped    = m.mapped.load (std::memory_order_acquire);
    info.ccNumber  = m.ccNumber.load (std::memory_order_relaxed);
    info.channel   = m.channel.load (std::memory_order_relaxed);
    info.rangeMin  = m.rangeMin.load (std::memory_order_relaxed);
    info.rangeMax  = m.rangeMax.load (std::memory_order_relaxed);
    info.invert    = m.invert.load (std::memory_order_relaxed);
    info.smoothing = m.smoothing.load (std::memory_order_relaxed);

    if (info.mapped && m.sourceKind.load (std::memory_order_relaxed) == 1)
        info.source = "cc:" + juce::String (info.ccNumber) + ":" + juce::String (info.channel);
    else if (info.mapped && m.sourceKind.load (std::memory_order_relaxed) == 2)
        info.source = "osc:" + m.oscAddress;

    return info;
}

std::vector<KromosynthAudioProcessor::CcMonitorEntry> KromosynthAudioProcessor::ccMonitor() const
{
    std::vector<CcMonitorEntry> out;
    const auto n = ccMonitorCount_.load (std::memory_order_acquire);
    const auto count = (int) juce::jmin<std::uint64_t> (n, (std::uint64_t) kCcMonitorSize);
    out.reserve ((size_t) count);

    for (int i = 0; i < count; ++i)
    {
        const auto& s = ccMonitor_[(size_t) ((n - 1 - (std::uint64_t) i) % kCcMonitorSize)];
        CcMonitorEntry e;
        e.time = s.time;
        e.number = s.number;
        e.value = s.value;
        e.source = s.kind == 0
            ? "cc:" + juce::String (s.number) + ":" + juce::String (s.channel)
            : "note:" + juce::String (s.number) + ":" + juce::String (s.channel);
        out.push_back (std::move (e));
    }

    // OSC messages (synthis-cda.2) ride the same monitor: address, first
    // argument, time. Merged by arrival time when any are present; with none,
    // the MIDI-only order is exactly what it was before.
    const auto oscN = oscMonitorCount_.load (std::memory_order_acquire);
    if (oscN > 0)
    {
        const auto count = (int) juce::jmin<std::uint64_t> (oscN, (std::uint64_t) kOscMonitorSize);
        for (int i = 0; i < count; ++i)
        {
            const auto& s = oscMonitor_[(size_t) ((oscN - 1 - (std::uint64_t) i) % kOscMonitorSize)];
            CcMonitorEntry e;
            e.time = s.time;
            e.source = "osc:" + juce::String (s.address);
            e.arg = s.arg;
            e.hasFloat = s.hasArg;
            out.push_back (std::move (e));
        }
        std::sort (out.begin(), out.end(),
                   [] (const CcMonitorEntry& a, const CcMonitorEntry& b) { return a.time > b.time; });
        if (out.size() > (size_t) kCcMonitorSize)
            out.resize ((size_t) kCcMonitorSize);
    }
    return out;
}

float KromosynthAudioProcessor::ccMappedValue01 (int target, float x01) const noexcept
{
    const auto& m = ccMappings_[(size_t) target];
    const float x = juce::jlimit (0.0f, 1.0f, x01);

    float lo = m.rangeMin.load (std::memory_order_relaxed);
    float hi = m.rangeMax.load (std::memory_order_relaxed);
    if (hi < lo) std::swap (lo, hi);

    float y = lo + x * (hi - lo);
    if (m.invert.load (std::memory_order_relaxed))
        y = 1.0f - y;

    return juce::jlimit (0.0f, 1.0f, y);
}

float KromosynthAudioProcessor::ccMappedValue (int target, int sevenBitValue) const noexcept
{
    return ccMappedValue01 (target, (float) sevenBitValue / 127.0f);
}

void KromosynthAudioProcessor::recordCcMonitor (const juce::MidiMessage& m) noexcept
{
    // Audio thread, one fixed-size slot per message: no allocation, no lock.
    int kind = -1;
    if (m.isController())      kind = 0;
    else if (m.isNoteOn())      kind = 1;
    else if (m.isNoteOff())     kind = 2;
    if (kind < 0) return;

    auto& s = ccMonitor_[(size_t) (ccMonitorCount_.load (std::memory_order_relaxed) % kCcMonitorSize)];
    s.time    = juce::Time::getMillisecondCounter();
    s.kind    = kind;
    s.number  = m.isController() ? m.getControllerNumber() : m.getNoteNumber();
    s.channel = m.getChannel();
    s.value   = m.isController() ? m.getControllerValue() : (int) m.getVelocity();

    // Published AFTER the slot is filled, so a reader that acquires the count
    // sees the whole entry.
    ccMonitorCount_.fetch_add (1, std::memory_order_release);
}

void KromosynthAudioProcessor::handleCcMessages (juce::MidiBuffer& midiMessages) noexcept
{
    // Audio thread. Runs only when a mapping exists or learn is armed, so a
    // plugin with no mappings takes exactly the path it took before this
    // existed — scripts/processor-diff.sh checks that bit-for-bit.
    bool anyMapped = false;
    for (int t = 0; t < kNumCcTargets; ++t)
        if (ccMappings_[(size_t) t].mapped.load (std::memory_order_relaxed)) { anyMapped = true; break; }

    int learn = ccLearnTarget_.load (std::memory_order_acquire);
    if (! (anyMapped || learn >= 0) || midiMessages.isEmpty())
        return;

    ccFilteredMidi_.clear();
    bool consumedAny = false;

    for (const auto meta : midiMessages)
    {
        const auto m = meta.getMessage();
        bool keep = true;

        if (m.isController())
        {
            const int num = m.getControllerNumber();
            const int ch  = m.getChannel();
            const int val = m.getControllerValue();

            if (learn >= 0)
            {
                // The NEXT CC (any channel) is assigned to the learn target and
                // learn clears. compare_exchange so a learn armed by the message
                // thread between the load above and here is not clobbered.
                auto& lm = ccMappings_[(size_t) learn];
                lm.ccNumber.store (num, std::memory_order_relaxed);
                lm.channel.store (ch, std::memory_order_relaxed);
                lm.rangeMin.store (0.0f, std::memory_order_relaxed);
                lm.rangeMax.store (1.0f, std::memory_order_relaxed);
                lm.invert.store (false, std::memory_order_relaxed);
                lm.smoothing.store (0.0f, std::memory_order_relaxed);
                lm.sourceKind.store (1, std::memory_order_relaxed);
                lm.mapped.store (true, std::memory_order_release);

                // Seed the filter from the parameter's current value, then move
                // only the raw target: applyCcMappings() in this same block then
                // sees the new value as a CHANGE and writes the parameter, even
                // when the CC maps to 0 and the knob's default is not 0.
                if (auto* p = ccTargetParam (learn))
                {
                    // Normalised 0..1, like seedCcFilterState: the filter
                    // state is in the target's 0..1, not its raw units.
                    const float v = p->convertTo0to1 (p->get());
                    ccSmoothed_[(size_t) learn].store (v, std::memory_order_relaxed);
                    ccApplied_[(size_t) learn].store (v, std::memory_order_relaxed);
                }
                ccLastRaw_[(size_t) learn].store (ccMappedValue (learn, val),
                                                  std::memory_order_relaxed);

                int expected = learn;
                ccLearnTarget_.compare_exchange_strong (expected, -1,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire);
                learn = ccLearnTarget_.load (std::memory_order_acquire);
                keep = false;
                consumedAny = true;
            }
            else
            {
                for (int t = 0; t < kNumCcTargets; ++t)
                {
                    const auto& mp = ccMappings_[(size_t) t];
                    if (! mp.mapped.load (std::memory_order_relaxed)) continue;
                    if (mp.sourceKind.load (std::memory_order_relaxed) != 1) continue;
                    if (mp.ccNumber.load (std::memory_order_relaxed) != num) continue;
                    if (mp.channel.load (std::memory_order_relaxed) != ch) continue;

                    // No break: every target mapped to this CC gets the value,
                    // and the message is consumed once.
                    ccLastRaw_[(size_t) t].store (ccMappedValue (t, val), std::memory_order_relaxed);
                    keep = false;
                    consumedAny = true;
                }
            }
        }

        if (keep)
            ccFilteredMidi_.addEvent (m, meta.samplePosition);
    }

    // A mapped CC must not ALSO reach the engine, so the consumed ones are
    // filtered out of the buffer the engines see.
    if (consumedAny)
        midiMessages.swapWith (ccFilteredMidi_);
}

#if KROMOSYNTH_HAS_WCLAP
std::vector<KromosynthAudioProcessor::RackCcInfo> KromosynthAudioProcessor::rackCcMappings() const
{
    // Message thread. Names resolve through the loaded rack when there is one, so the shell can
    // show "WetChorus · feedback" rather than "device 1 · param 7".
    std::vector<RackCcInfo> out;
    auto* rack = wclapRack();
    for (int s = 0; s < kMaxRackCcMappings; ++s)
    {
        const auto& m = rackCc_[(size_t) s];
        const bool mapped = m.mapped.load();
        const bool armed = m.armed.load();
        if (! mapped && ! armed) continue;
        RackCcInfo info;
        info.mapped = mapped;
        info.slot = s;
        info.ccNumber = m.ccNumber.load();
        info.channel = m.channel.load();
        info.device = m.device.load();
        info.paramId = m.paramId.load();
        info.minValue = m.minValue.load();
        info.maxValue = m.maxValue.load();
        if (rack != nullptr && info.device >= 0)
        {
            info.deviceName = rack->deviceName (info.device);
            const int n = rack->numParams (info.device);
            for (int i = 0; i < n; ++i)
            {
                WclapRack::ParamInfo pi;
                if (rack->paramInfo (info.device, i, pi) && pi.id == info.paramId)
                {
                    info.paramName = pi.name;
                    break;
                }
            }
        }
        out.push_back (std::move (info));
    }
    return out;
}

bool KromosynthAudioProcessor::rackLearnCc (int device, juce::uint32 paramId)
{
    // Message thread. The param's range is captured HERE so the audio thread, which only reads
    // atomics, never has to ask the guest while a block is rendering.
    auto* rack = wclapRack();
    if (rack == nullptr) return false;

    WclapRack::ParamInfo pi;
    bool found = false;
    const int n = rack->numParams (device);
    for (int i = 0; i < n; ++i)
        if (rack->paramInfo (device, i, pi) && pi.id == paramId) { found = true; break; }
    if (! found) return false;

    // Reuse the slot that already maps this (device, param) — re-learning rebinds the same knob —
    // else the first free slot.
    int slot = -1;
    for (int s = 0; s < kMaxRackCcMappings; ++s)
    {
        const auto& m = rackCc_[(size_t) s];
        if (m.mapped.load() && m.device.load() == device && m.paramId.load() == paramId) { slot = s; break; }
    }
    if (slot < 0)
        for (int s = 0; s < kMaxRackCcMappings; ++s)
            if (! rackCc_[(size_t) s].mapped.load() && ! rackCc_[(size_t) s].armed.load()) { slot = s; break; }
    if (slot < 0) return false;

    auto& m = rackCc_[(size_t) slot];
    m.device.store (device, std::memory_order_relaxed);
    m.paramId.store (paramId, std::memory_order_relaxed);
    m.minValue.store ((float) pi.minValue, std::memory_order_relaxed);
    m.maxValue.store ((float) pi.maxValue, std::memory_order_relaxed);
    m.ccNumber.store (-1, std::memory_order_relaxed);
    m.channel.store (-1, std::memory_order_relaxed);
    m.armed.store (true, std::memory_order_release);
    rackCcLearnSlot_.store (slot, std::memory_order_release);
    return true;
}

bool KromosynthAudioProcessor::rackClearCc (int ccNumber, int channel)
{
    // Message thread.
    bool cleared = false;
    for (int s = 0; s < kMaxRackCcMappings; ++s)
    {
        auto& m = rackCc_[(size_t) s];
        if (! m.mapped.load()) continue;
        if (m.ccNumber.load() != ccNumber || m.channel.load() != channel) continue;
        m.mapped.store (false, std::memory_order_release);
        m.ccNumber.store (-1, std::memory_order_relaxed);
        m.channel.store (-1, std::memory_order_relaxed);
        cleared = true;
    }
    return cleared;
}

void KromosynthAudioProcessor::rackSetParam (int device, juce::uint32 paramId, double value)
{
    // Message thread.
    if (auto* rack = wclapRack())
        rack->queueParam (device, paramId, value);
}

void KromosynthAudioProcessor::rackSetDeviceBypassed (int device, bool bypassed)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (auto* rack = wclapRack())
    {
        rack->setDeviceBypassed (device, bypassed);
        refreshLatency();
    }
}

void KromosynthAudioProcessor::applyRackCcMappings (juce::MidiBuffer& midiMessages) noexcept
{
    // Audio thread. Same discipline as handleCcMessages: early-out when nothing is mapped and no
    // learn is armed; mapped CCs are consumed so they do not ALSO reach the rack's source device
    // as raw MIDI. The value is denormalised with the range captured at bind time.
    if (active_ != Active::wclapRack || wclapRack_ == nullptr || midiMessages.isEmpty())
        return;

    bool anyMapped = false;
    for (int s = 0; s < kMaxRackCcMappings; ++s)
        if (rackCc_[(size_t) s].mapped.load (std::memory_order_relaxed)) { anyMapped = true; break; }

    const int learn = rackCcLearnSlot_.load (std::memory_order_acquire);
    if (! (anyMapped || learn >= 0))
        return;

    ccFilteredMidi_.clear();
    bool consumedAny = false;

    for (const auto meta : midiMessages)
    {
        const auto m = meta.getMessage();
        bool keep = true;

        if (m.isController())
        {
            const int num = m.getControllerNumber();
            const int ch  = m.getChannel();
            const int val = m.getControllerValue();

            if (learn >= 0 && learn < kMaxRackCcMappings)
            {
                auto& slot = rackCc_[(size_t) learn];
                slot.ccNumber.store (num, std::memory_order_relaxed);
                slot.channel.store (ch, std::memory_order_relaxed);
                slot.armed.store (false, std::memory_order_relaxed);
                slot.mapped.store (true, std::memory_order_release);

                int expected = learn;
                rackCcLearnSlot_.compare_exchange_strong (expected, -1,
                                                           std::memory_order_acq_rel,
                                                           std::memory_order_acquire);
                keep = false;
                consumedAny = true;
            }
            else
            {
                for (int s = 0; s < kMaxRackCcMappings; ++s)
                {
                    const auto& mp = rackCc_[(size_t) s];
                    if (! mp.mapped.load (std::memory_order_relaxed)) continue;
                    if (mp.ccNumber.load (std::memory_order_relaxed) != num) continue;
                    if (mp.channel.load (std::memory_order_relaxed) != ch) continue;

                    const float lo = mp.minValue.load (std::memory_order_relaxed);
                    const float hi = mp.maxValue.load (std::memory_order_relaxed);
                    const float v01 = juce::jlimit (0.0f, 1.0f, val / 127.0f);
                    // queueParam try-locks the rack; behind a load/unload the value is moot.
                    wclapRack_->queueParam (mp.device.load (std::memory_order_relaxed),
                                            mp.paramId.load (std::memory_order_relaxed),
                                            (double) (lo + v01 * (hi - lo)));
                    keep = false;
                    consumedAny = true;
                }
            }
        }

        if (keep)
            ccFilteredMidi_.addEvent (m, meta.samplePosition);
    }

    if (consumedAny)
        midiMessages.swapWith (ccFilteredMidi_);
}
#endif // KROMOSYNTH_HAS_WCLAP

void KromosynthAudioProcessor::applyCcMappings() noexcept
{
    // Audio thread, once per block: the one-pole runs at BLOCK rate toward the
    // last mapped value, and the parameter is written only when the filtered
    // value actually moved, so an idle mapping costs 21 atomic loads and no
    // host notifications.
    for (int t = 0; t < kNumCcTargets; ++t)
    {
        const auto& m = ccMappings_[(size_t) t];
        if (! m.mapped.load (std::memory_order_relaxed)) continue;

        const float s   = m.smoothing.load (std::memory_order_relaxed);
        const float raw = ccLastRaw_[(size_t) t].load (std::memory_order_relaxed);
        float y = ccSmoothed_[(size_t) t].load (std::memory_order_relaxed);
        y = y * s + raw * (1.0f - s);
        ccSmoothed_[(size_t) t].store (y, std::memory_order_relaxed);

        if (y != ccApplied_[(size_t) t].load (std::memory_order_relaxed))
        {
            ccApplied_[(size_t) t].store (y, std::memory_order_relaxed);
            // y is already the target's NORMALISED 0..1: setValueNotifyingHost
            // takes a 0..1 value (its setValue denormalises), so passing
            // convertTo0to1(y) here would write y as the RAW value and a
            // mapped CC could only ever drive the bottom 0..1 of attack,
            // decay, release or output.
            if (auto* p = ccTargetParam (t))
                p->setValueNotifyingHost (y);
        }
    }

    // OSC values for targets with NO mapping (synthis-cda.2): straight, no
    // range/invert and no smoothing. The message thread sets a pending bit
    // AFTER storing the raw value, so the acquire on the exchange below sees
    // both; one exchange per block when idle.
    const std::uint32_t pending = oscPending_.exchange (0, std::memory_order_acquire);
    for (int t = 0; t < kNumCcTargets; ++t)
    {
        if ((pending & (1u << t)) == 0) continue;

        const float raw = ccLastRaw_[(size_t) t].load (std::memory_order_relaxed);
        if (raw != ccApplied_[(size_t) t].load (std::memory_order_relaxed))
        {
            ccApplied_[(size_t) t].store (raw, std::memory_order_relaxed);
            if (auto* p = ccTargetParam (t))
                p->setValueNotifyingHost (raw);
        }
    }
}

// ── OSC receiver (synthis-cda.2) ────────────────────────────────────────────
//
// The receiver exists only in the Standalone wrapper (created in the
// constructor under `wrapperType == wrapperType_Standalone`). Its callbacks
// run on the MESSAGE thread; nothing here takes a lock the audio thread could
// wait on. Values are handed over through ccLastRaw_ / oscPending_ and the
// block-rate smoothing in applyCcMappings applies them.

bool KromosynthAudioProcessor::setOscPort (int port)
{
    // Message thread. The port is stored even when there is no receiver (not
    // Standalone), so a session saved in the app restores into the app.
    port = juce::jlimit (1, 65535, port);
    oscPort_.store (port, std::memory_order_release);

    if (oscReceiver_ == nullptr)
    {
        // Not Standalone: no receiver, nothing to bind, nothing to report.
        oscListening_.store (false, std::memory_order_release);
        oscError_.clear();
        return false;
    }

    oscReceiver_->disconnect();
    oscError_.clear();

    if (oscReceiver_->connect (port))
    {
        oscListening_.store (true, std::memory_order_release);
        logEvent ("osc_listening port=" + juce::String (port));
        return true;
    }

    // A bind failure (the port is in use) is REPORTED, not swallowed: it
    // lands in oscState().error for the shell's native function and in the log.
    oscListening_.store (false, std::memory_order_release);
    oscError_ = "could not bind UDP port " + juce::String (port) + " (already in use?)";
    logEvent ("osc_bind_failed port=" + juce::String (port) + " error=\"" + oscError_ + "\"");
    return false;
}

KromosynthAudioProcessor::OscState KromosynthAudioProcessor::oscState() const
{
    OscState s;
    s.receiverExists = oscReceiver_ != nullptr;
    s.listening = oscListening_.load (std::memory_order_acquire);
    s.port = oscPort_.load (std::memory_order_acquire);
    s.error = oscError_;
    return s;
}

juce::StringArray KromosynthAudioProcessor::localIpAddresses()
{
    juce::StringArray out;
    for (const auto& a : juce::IPAddress::getAllAddresses())
        out.add (a.toString());
    return out;
}

int KromosynthAudioProcessor::oscFixedTarget (const juce::String& address) const
{
    // /synthis/slot/<n>, n = 1..16 — by slot, so a genome that renames its
    // sliders keeps working.
    static const juce::String kSlotPrefix ("/synthis/slot/");
    if (address.startsWith (kSlotPrefix))
    {
        const auto rest = address.substring (kSlotPrefix.length());
        const int n = rest.getIntValue();
        if (rest == juce::String (n) && n >= 1 && n <= kNumMacros)
            return n - 1;
        return -1;
    }

    if (address == "/synthis/attack")  return kNumMacros;
    if (address == "/synthis/decay")   return kNumMacros + 1;
    if (address == "/synthis/sustain") return kNumMacros + 2;
    if (address == "/synthis/release") return kNumMacros + 3;
    if (address == "/synthis/output")  return kNumMacros + 4;

    // /synthis/<slider name>, as the genome declares it, case-sensitive.
    static const juce::String kPrefix ("/synthis/");
    if (address.startsWith (kPrefix))
    {
        const auto name = address.substring (kPrefix.length());
        if (name.isNotEmpty() && ! name.containsChar ('/'))
            for (int i = 0; i < kNumMacros; ++i)
                if (macroSlots_[(size_t) i].label == name)
                    return i;
    }

    return -1;
}

void KromosynthAudioProcessor::applyOscValue (int target, float x01) noexcept
{
    // Message thread. The value goes through the SAME range/invert path as a
    // mapped CC when the target has a mapping, else straight; either way it
    // lands in ccLastRaw_ and applyCcMappings() on the audio thread does the
    // block-rate smoothing and the parameter write.
    if (target < 0 || target >= kNumCcTargets) return;

    const auto& m = ccMappings_[(size_t) target];
    const bool mapped = m.mapped.load (std::memory_order_relaxed);
    const float v = mapped ? ccMappedValue01 (target, x01)
                           : juce::jlimit (0.0f, 1.0f, x01);
    ccLastRaw_[(size_t) target].store (v, std::memory_order_relaxed);

    // A mapped target is already visited by applyCcMappings every block; an
    // unmapped one needs the pending bit so the audio thread picks the value
    // up. The release on the fetch_or orders the raw store above before the
    // bit; the audio thread's acquire exchange reads them back in order.
    if (! mapped)
        oscPending_.fetch_or (1u << target, std::memory_order_release);
}

void KromosynthAudioProcessor::recordOscMonitor (const juce::String& address, float arg,
                                                 bool hasArg) noexcept
{
    // Message thread (the OSC callback), so a fixed-size slot: no allocation,
    // no lock. Merged into ccMonitor()'s view at read time.
    const auto idx = oscMonitorCount_.load (std::memory_order_relaxed) % kOscMonitorSize;
    auto& s = oscMonitor_[(size_t) idx];
    s.time = juce::Time::getMillisecondCounter();
    s.arg = arg;
    s.hasArg = hasArg;
    const auto n = juce::jmin ((size_t) sizeof (s.address) - 1, (size_t) address.length());
    std::memcpy (s.address, address.toRawUTF8(), n);
    s.address[n] = '\0';

    // Published AFTER the slot is filled, so a reader that acquires the count
    // sees the whole entry.
    oscMonitorCount_.fetch_add (1, std::memory_order_release);
}

void KromosynthAudioProcessor::oscMessageReceived (const juce::OSCMessage& message)
{
    // MESSAGE thread (OSCReceiver::MessageLoopCallback). Nothing here may
    // touch anything the audio thread locks: values go through the ccLastRaw_
    // / oscPending_ atomics and applyCcMappings() applies them at block rate.
    const auto address = message.getAddressPattern().toString();

    // First argument: a float 0..1 (an int is accepted too), clamped. With
    // several arguments the first is used.
    float x = 0.0f;
    bool hasArg = false;
    if (message.size() > 0)
    {
        const auto& a = message[0];
        if (a.isFloat32())    { x = a.getFloat32();    hasArg = true; }
        else if (a.isInt32()) { x = (float) a.getInt32(); hasArg = true; }
    }

    // Every incoming OSC message feeds the input monitor: address, first
    // argument, time.
    recordOscMonitor (address, x, hasArg);

    if (! hasArg)
        return;

    x = juce::jlimit (0.0f, 1.0f, x);

    // LEARN, shared with the MIDI task: the FIRST message that arrives while
    // a learn target is armed is assigned to that target as an OSC-address
    // mapping in the same table, then learn clears.
    const int learn = ccLearnTarget_.load (std::memory_order_acquire);
    if (learn >= 0)
    {
        setOscMapping (learn, address, 0.0f, 1.0f, false, 0.0f);

        // Seed the filter from the parameter's current value, then move only
        // the raw target -- exactly the CC learn path, so applyCcMappings()
        // in the next block sees the new value as a CHANGE and writes it.
        if (auto* p = ccTargetParam (learn))
        {
            const float v = p->convertTo0to1 (p->get());
            ccSmoothed_[(size_t) learn].store (v, std::memory_order_relaxed);
            ccApplied_[(size_t) learn].store (v, std::memory_order_relaxed);
        }
        ccLastRaw_[(size_t) learn].store (ccMappedValue01 (learn, x),
                                          std::memory_order_relaxed);

        int expected = learn;
        ccLearnTarget_.compare_exchange_strong (expected, -1,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire);
        return;
    }

    // Fixed addresses first (they work without any learning), then any
    // learned OSC-address mapping.
    int target = oscFixedTarget (address);
    if (target < 0)
    {
        for (int t = 0; t < kNumCcTargets; ++t)
        {
            const auto& m = ccMappings_[(size_t) t];
            if (m.mapped.load (std::memory_order_relaxed)
                && m.sourceKind.load (std::memory_order_relaxed) == 2
                && m.oscAddress == address)
            {
                target = t;
                break;
            }
        }
    }

    if (target < 0)
        return;

    applyOscValue (target, x);
}

void KromosynthAudioProcessor::clearMacros()
{
    // The caller holds the suspend window, so the audio thread is not reading
    // the slots.
    bool changed = macroInstrumentId_.isNotEmpty();

    for (int i = 0; i < kNumMacros; ++i)
    {
        auto& s = macroSlots_[(size_t) i];
        changed = changed || s.byteOffset >= 0;
        s = MacroSlot{};

        if (auto* macro = static_cast<MacroParameter*> (macros_[(size_t) i]))
        {
            const bool wasBound = macro->isBound();
            macro->unbind();

            // Only when there is something to undo. setValueNotifyingHost
            // always tells the host, and sixteen "changes" to 0 on every
            // sampler load is automation noise a recording host may keep.
            if (wasBound || ! juce::exactlyEqual (macro->get(), 0.0f))
                macro->setValueNotifyingHost (0.0f);
        }
    }

    macroInstrumentId_.clear();

    if (changed)
    {
        updateHostDisplay (ChangeDetails().withParameterInfoChanged (true));
        refreshMacroDisplayLater();
    }
}

void KromosynthAudioProcessor::refreshMacroDisplayLater()
{
    // Three, spread out, because nothing says when a given host starts
    // listening: the first lands after a restore-at-creation has finished, the
    // later ones cover a slower host. Each rebuilds the parameter tree, which a
    // host already tolerates on every instrument load.
    //
    // WHAT A REBUILD MAY DO TO THE KNOBS. The first phone test showed every
    // bound macro at its slider's MINIMUM in AUM after this ran, where the
    // genome's own default was expected. The log does not say who zeroed them;
    // one candidate is a host that re-applies the values it cached from the
    // unbound tree onto each rebuilt one. So each pulse remembers where the
    // knobs are, rebuilds, and 250 ms later puts back any that moved. It is a
    // no-op on a host that does nothing, and the log says whether it fired.
    for (const int delayMs : { 600, 2500, 6000 })
        juce::Timer::callAfterDelay (delayMs, [weak = std::weak_ptr<int> (lifetime_), this, delayMs]
        {
            if (weak.expired()) return;   // the plugin went away first

            std::array<float, kNumMacros> before {};
            for (int i = 0; i < kNumMacros; ++i)
                before[(size_t) i] = macros_[(size_t) i] != nullptr ? macros_[(size_t) i]->get() : 0.0f;

            logMacroValues ("refresh_before_" + juce::String (delayMs));
            updateHostDisplay (ChangeDetails().withParameterInfoChanged (true));
            logEvent ("macros_refresh after_ms=" + juce::String (delayMs));

            juce::Timer::callAfterDelay (250, [weak, this, before, delayMs]
            {
                if (weak.expired()) return;

                int reasserted = 0;
                for (int i = 0; i < kNumMacros; ++i)
                {
                    auto* macro = macros_[(size_t) i];
                    if (macro == nullptr || macroSlots_[(size_t) i].byteOffset < 0) continue;

                    if (! juce::exactlyEqual (macro->get(), before[(size_t) i]))
                    {
                        macro->setValueNotifyingHost (before[(size_t) i]);
                        ++reasserted;
                    }
                }

                logMacroValues ("refresh_after_" + juce::String (delayMs));
                if (reasserted > 0)
                    logEvent ("macros_reasserted n=" + juce::String (reasserted)
                              + " -- the host changed knob values after a parameter-tree rebuild");
            });
        });
}

void KromosynthAudioProcessor::logMacroValues (const juce::String& why)
{
    juce::StringArray parts;

    for (int i = 0; i < kNumMacros; ++i)
    {
        const auto b = macroBinding (i);
        if (b.label.isEmpty()) continue;

        parts.add (b.label + "=" + juce::String (b.value, 4)
                   + "/" + juce::String (macros_[(size_t) i]->get(), 3));
    }

    logEvent ("macro_values why=" + why + " " + parts.joinIntoString (","));
}

#if KROMOSYNTH_HAS_FAUST

void KromosynthAudioProcessor::bindMacros (const juce::String& instrumentId)
{
    // The caller holds the suspend window and faust_ has just loaded.
    //
    // WHICH SLIDERS: every one the genome publishes except freq, gain and gate,
    // which the plugin already drives from MIDI. That is the web preview's own
    // rule (FaustInstrumentPanel's VOICE_PARAMS), so a slider seen there is a
    // macro here, in the same order -- the order the genome's ui tree declares.
    std::vector<std::pair<juce::String, float>> restored;
    {
        const juce::ScopedLock sl (pendingLock_);
        if (pendingMacroInstrumentId_ == instrumentId)
            restored = std::move (pendingMacroValues_);

        pendingMacroInstrumentId_.clear();
        pendingMacroValues_.clear();
    }

    int slot = 0, overflow = 0, restoredCount = 0, restoredAtMinimum = 0;
    juce::StringArray names;
    std::array<float, kNumMacros> wanted {};

    for (const auto& p : faust_->parameters())
    {
        if (p.label == "freq" || p.label == "gain" || p.label == "gate")
            continue;

        // A slider with no range has nothing to move, and dividing by it below
        // would be a NaN default that every host then displays.
        if (! (p.maximum > p.minimum))
            continue;

        if (slot >= kNumMacros)
        {
            ++overflow;
            continue;
        }

        auto& s = macroSlots_[(size_t) slot];
        s.label = p.label;
        s.byteOffset = p.byteOffset;
        s.minimum = p.minimum;
        s.maximum = p.maximum;
        s.init = p.init;
        s.initNormalised = juce::jlimit (0.0f, 1.0f, (p.init - p.minimum) / (p.maximum - p.minimum));
        s.offInit = false;

        float normalised = s.initNormalised;

        for (const auto& [label, value] : restored)
            if (label == p.label)
            {
                normalised = juce::jlimit (0.0f, 1.0f, (value - p.minimum) / (p.maximum - p.minimum));
                ++restoredCount;
                if (juce::exactlyEqual (normalised, 0.0f)) ++restoredAtMinimum;
                break;
            }

        wanted[(size_t) slot] = normalised;

        static_cast<MacroParameter*> (macros_[(size_t) slot])
            ->bind (p.label, p.minimum, p.maximum, s.initNormalised);

        names.add (p.label);
        ++slot;
    }

    // EVERY RESTORED KNOB AT ITS MINIMUM IS NOT A SETTING, IT IS A SYMPTOM.
    // The first phone test left AUM showing every bound macro at its slider's
    // minimum, and a session saved from there would bring all of them back
    // as "where the user left them": an instrument that comes up with its
    // level, feedback and cutoff all at the floor. Nobody sets six or more
    // sliders to their minimums on purpose, so a restore like that is
    // discarded and the genome's own defaults are used. Needs three or more,
    // so a one-slider genome the user really did set to its minimum keeps it.
    const bool staleRestore = restoredCount >= 3 && restoredAtMinimum == restoredCount;

    for (int i = 0; i < slot; ++i)
    {
        const float target = staleRestore ? macroSlots_[(size_t) i].initNormalised
                                          : wanted[(size_t) i];
        auto* macro = macros_[(size_t) i];

        if (! juce::exactlyEqual (macro->get(), target))
            macro->setValueNotifyingHost (target);
    }

    for (int i = slot; i < kNumMacros; ++i)
    {
        macroSlots_[(size_t) i] = MacroSlot{};

        if (auto* macro = static_cast<MacroParameter*> (macros_[(size_t) i]))
        {
            macro->unbind();

            if (! juce::exactlyEqual (macro->get(), 0.0f))
                macro->setValueNotifyingHost (0.0f);
        }
    }

    macroInstrumentId_ = instrumentId;

    // One notification for the whole pool. Hosts re-read names, ranges and
    // defaults on this; without it they keep showing the previous genome's.
    updateHostDisplay (ChangeDetails().withParameterInfoChanged (true));
    refreshMacroDisplayLater();
    logMacroValues ("bound");

    logEvent ("macros_bound id=" + instrumentId + " n=" + juce::String (slot)
              + " names=\"" + names.joinIntoString (",") + "\""
              + " restored=" + juce::String (staleRestore ? 0 : restoredCount)
              + (staleRestore ? juce::String (" discarded_restore=all_" + juce::String (restoredCount)
                                              + "_at_minimum") : juce::String())
              + (overflow > 0 ? " overflow=" + juce::String (overflow)
                                    + " (sliders beyond the pool of "
                                    + juce::String (kNumMacros) + " are not exposed)"
                              : juce::String()));
}

void KromosynthAudioProcessor::applyMacros() noexcept
{
    // Audio thread, inside processBlock and therefore inside the barrier that
    // bindMacros / clearMacros run behind.
    //
    // A knob AT ITS DEFAULT IS NOT WRITTEN. init() restores every slider to its
    // declared init (139 of 139, measured 2026-09-05) whenever a voice idles or
    // is stopped, so an untouched knob is already where it should be, and the
    // write -- one wasm call per voice -- is the cost this avoids on sixteen
    // knobs at up to 32 voices. It also means a user who never touches the pool
    // gets output bit-identical to before the pool existed, which
    // scripts/processor-diff.sh can and does check.
    //
    // A knob that has MOVED is written every block, not on change, for the same
    // init() reason: a write-on-change design loses the value at the next voice
    // recycle. The one write on the way BACK to the default is what `offInit`
    // is for -- without it a knob returned to its default would leave the
    // engine at the last moved value.
    if (faust_ == nullptr || ! faust_->isLoaded())
        return;

    for (int i = 0; i < kNumMacros; ++i)
    {
        auto& s = macroSlots_[(size_t) i];
        auto* macro = macros_[(size_t) i];

        if (s.byteOffset < 0 || macro == nullptr)
            continue;

        const float norm = macro->get();

        // EXACT equality, and meant: the parameter is continuous and was set to
        // this very float, so a knob at its default compares equal. A near miss
        // is a moved knob and is written.
        if (juce::exactlyEqual (norm, s.initNormalised))
        {
            if (s.offInit)
            {
                faust_->writeParameter (s.byteOffset, s.init);
                s.offInit = false;
            }
            continue;
        }

        faust_->writeParameter (s.byteOffset, s.minimum + norm * (s.maximum - s.minimum));
        s.offInit = true;
    }
}

#else

void KromosynthAudioProcessor::bindMacros (const juce::String&) {}
void KromosynthAudioProcessor::applyMacros() noexcept {}

#endif

// Outside the Faust guard, matching where the members it reads are now
// declared. It was stranded inside it, so a sampler-only build declared the
// accessor in the header and then left it undefined at LINK time -- the one
// error remaining after the header moves, and the only one of the set that a
// compile could not have caught.
KromosynthAudioProcessor::LoadOutcome KromosynthAudioProcessor::lastLoadOutcome() const
{
    const juce::ScopedLock sl (outcomeLock_);
    return lastOutcome_;
}

#if KROMOSYNTH_HAS_FAUST

void KromosynthAudioProcessor::reloadFaustIfNeeded (double sampleRate, int samplesPerBlock)
{
    // The caller holds the suspend window.
    if (faust_ == nullptr || faustWasm_ == juce::File{})
        return;

    // Unlike sfizz there is nothing to retune. init() writes the sample rate
    // into the DSP struct and the block size fixes the wasm memory layout, so
    // a change in either means loading again from the module bytes. A LARGER
    // block is the case that would corrupt rather than merely detune: the
    // output buffer inside the module is sized for what was asked at load.
    if (faust_->isLoaded()
        && juce::approximatelyEqual (faustRate_, sampleRate)
        && faustBlock_ >= samplesPerBlock)
        return;

    const auto result = faust_->load (faustWasm_, faustJson_, sampleRate,
                                      samplesPerBlock, 1);

    logEvent ("faust_load ok=" + juce::String (result.ok ? 1 : 0)
              + " dsp=\"" + result.dspName + "\""
              + " struct=" + juce::String (result.structBytes)
              + " outputs=" + juce::String (result.outputs)
              + " voices=" + juce::String (result.voices)
              + " rate=" + juce::String (sampleRate)
              + " block=" + juce::String (samplesPerBlock)
              + " gate=" + juce::String (result.hasGate ? 1 : 0)
              + " freq=" + juce::String (result.hasFreq ? 1 : 0)
              + " gain=" + juce::String (result.hasGain ? 1 : 0)
              + (result.detail.isEmpty() ? juce::String()
                                         : " detail=\"" + result.detail + "\""));

    if (! result.ok)
    {
        active_ = Active::none;
        return;
    }

    applyFaustTrim();
}

bool KromosynthAudioProcessor::runtimeMeasurementNeeded() const
{
    // ONE definition, because the load path and applyFaustTrim have to agree.
    // If they disagreed, a load could skip the measurement while the apply step
    // expected one, or start a background render whose result is then thrown
    // away in favour of the artefact's numbers.
    //
    // ALSO requires a sweep table. Without one the artefact cannot level the
    // keyboard, and taking its rtf while re-measuring for the table would be
    // two sources of truth for one load. Nothing emits a table yet, so this
    // returns true today -- which is the safe direction.
    return ! (faustDeclared_.hasMeasured
              && faustDeclared_.rtfPlatform.isNotEmpty()
              && faustDeclared_.rtfPlatform == FaustEngine::runtimeId()
              && ! faustDeclared_.pitchPeaks.empty());
}

juce::File KromosynthAudioProcessor::cacheFileForCurrentFaust() const
{
    if (faustWasm_ == juce::File{}) return {};
    return faustWasm_.getParentDirectory().getChildFile ("measured.local.json");
}

namespace
{
/** 64-bit FNV-1a over a file's bytes.

    NOT cryptographic, and does not need to be: the only question it answers is
    whether these are the same module bytes that were measured. juce::MD5 and
    juce::SHA256 both live in juce_cryptography, and linking a whole module to
    notice a replaced 28 KB file would be a poor trade.

    Paired with the file SIZE, which is checked separately, so a collision would
    have to be same-length as well.
*/
juce::String hashFile (const juce::File& file)
{
    juce::MemoryBlock block;

    if (! file.loadFileAsData (block))
        return {};

    std::uint64_t h = 1469598103934665603ull;
    const auto* bytes = static_cast<const std::uint8_t*> (block.getData());

    for (size_t i = 0; i < block.getSize(); ++i)
    {
        h ^= bytes[i];
        h *= 1099511628211ull;
    }

    return juce::String::toHexString ((juce::int64) h);
}
} // namespace

std::optional<FaustEngine::Measured> KromosynthAudioProcessor::cachedMeasurement() const
{
    const auto file = cacheFileForCurrentFaust();

    if (file == juce::File{} || ! file.existsAsFile())
        return std::nullopt;

    auto parsed = juce::JSON::parse (file.loadFileAsString());
    auto* o = parsed.getDynamicObject();

    if (o == nullptr) return std::nullopt;

    const auto get = [o] (const char* key) { return o->getProperty (key); };

    // Every condition the measurement depends on. A mismatch means discard,
    // never adapt: there is no way to correct a peak measured at another rate
    // or under another runtime, and using it anyway would mis-level the whole
    // keyboard without saying so.
    if ((int) get ("schema") != 1) return std::nullopt;
    if (get ("runtime").toString() != FaustEngine::runtimeId()) return std::nullopt;

    // runtimeId() names the wasm runtime LIBRARY, not this plugin's embedding of
    // it, so a build that changed the host bindings or the measurement loop
    // would otherwise read another build's rtf. Bump KROMOSYNTH_MEASURE_EPOCH
    // (CMake cache variable) when either changes.
    if ((int) get ("epoch") != KROMOSYNTH_MEASURE_EPOCH)
    {
        const_cast<KromosynthAudioProcessor*> (this)->logEvent (
            "faust_measure_cache_miss epoch=" + juce::String ((int) get ("epoch"))
            + " build_epoch=" + juce::String (KROMOSYNTH_MEASURE_EPOCH)
            + " -- another build's measurement, re-measuring");
        return std::nullopt;
    }
    if ((double) get ("sampleRate") != faustRate_) return std::nullopt;
    if ((juce::int64) get ("wasmBytes") != faustWasm_.getSize()) return std::nullopt;

    if (get ("wasmHash").toString() != hashFile (faustWasm_))
        return std::nullopt;

    FaustEngine::Measured m;
    m.peak    = (float) (double) get ("peak");
    m.rtf     = (double) get ("rtf");

    // DERIVED, not read back. The stored "capAt4x" below is deliberately
    // ignored: the cache validates runtime, sample rate and module bytes, so a
    // change to the CAP FORMULA passes every one of those checks and the cache
    // would keep serving caps computed by an older build. That is exactly what
    // happened on 2026-09-09 -- the ladder-to-arithmetic change was live in the
    // binary and had no visible effect on any already-measured instrument.
    //
    // rtf is the measurement and is worth trusting from disk. The cap is this
    // build's conclusion from it, and a conclusion must not outlive the code
    // that drew it.
    m.capAt4x = FaustEngine::capForRtf (m.rtf);
    m.peakC3  = (float) (double) get ("peakC3");
    m.peakA4  = (float) (double) get ("peakA4");
    m.peakA5  = (float) (double) get ("peakA5");

    // WHOLE OR NOTHING for the table. A short one would shift every pitch above
    // the gap, which is the same positional trap the descriptor vector has.
    if (auto* arr = get ("pitchPeaks").getArray())
    {
        if (arr->size() != FaustEngine::kSweepCount) return std::nullopt;

        m.pitchPeaks.reserve ((size_t) arr->size());
        for (const auto& v : *arr) m.pitchPeaks.push_back ((float) (double) v);
    }
    else
    {
        return std::nullopt;
    }

    // The spectrogram is optional: it is a picture, and a missing one costs
    // nothing but a blank panel.
    juce::MemoryOutputStream spectro;
    if (juce::Base64::convertFromBase64 (spectro, get ("spectrogram").toString()))
    {
        const auto* bytes = static_cast<const std::uint8_t*> (spectro.getData());
        m.spectrogram.assign (bytes, bytes + spectro.getDataSize());
    }

    return m;
}

void KromosynthAudioProcessor::writeCachedMeasurement (const FaustEngine::Measured& m) const
{
    const auto file = cacheFileForCurrentFaust();
    if (file == juce::File{}) return;

    auto* o = new juce::DynamicObject();
    o->setProperty ("schema", 1);
    o->setProperty ("runtime", FaustEngine::runtimeId());
    o->setProperty ("epoch", KROMOSYNTH_MEASURE_EPOCH);
    o->setProperty ("sampleRate", faustRate_);
    o->setProperty ("wasmBytes", faustWasm_.getSize());
    o->setProperty ("wasmHash", hashFile (faustWasm_));

    o->setProperty ("peak", m.peak);
    o->setProperty ("rtf", m.rtf);

    // Written for human readability only -- the read path above derives it from
    // rtf and ignores this. Kept rather than dropped so a dumped cache file
    // still says what the build that wrote it concluded.
    o->setProperty ("capAt4x", m.capAt4x);
    o->setProperty ("peakC3", m.peakC3);
    o->setProperty ("peakA4", m.peakA4);
    o->setProperty ("peakA5", m.peakA5);

    juce::Array<juce::var> table;
    for (const auto v : m.pitchPeaks) table.add (v);
    o->setProperty ("pitchPeaks", table);

    if (! m.spectrogram.empty())
        o->setProperty ("spectrogram",
                        juce::Base64::toBase64 (m.spectrogram.data(), m.spectrogram.size()));

    file.replaceWithText (juce::JSON::toString (juce::var (o)));
}

void KromosynthAudioProcessor::applyFaustTrim()
{
    // The caller holds the suspend window.
    if (faust_ == nullptr || ! faust_->isLoaded()) return;

    // ── Can the declared numbers be used instead of measuring? ─────────────
    //
    // ARTEFACT_CONTRACT §3.2 says the plugin should trust the declared trim and
    // re-measure only rtf. That is not implementable as written, and the reason
    // is in FaustEngine::measure: "RTF comes free: it is the wall clock of the
    // render the peak needed." The two numbers are one piece of work. Skipping
    // the peak render to keep the rtf render is not a thing that exists.
    //
    // So the choice is whole or nothing:
    //
    //   runtime matches  -> take trim, cap and rtf from the artefact, render
    //                       nothing. The saving is the entire measurement.
    //
    //   runtime differs  -> measure. The rtf is needed, the peak arrives with
    //                       it, and a peak measured HERE at the host's rate and
    //                       block is strictly better than one measured on a
    //                       server at 48k/512 -- the two differed by 0.66 dB on
    //                       the same module. Preferring the stored value in
    //                       this branch would mean discarding a fresher, more
    //                       accurate number for a staler one.
    //
    // Today rtfPlatform is 'v8-faustwasm' and this is wasmtime, so the second
    // branch is the live one and the declared trim is used as a CROSS-CHECK
    // instead. That is not a consolation prize: it compares a number produced
    // by render-socket against one produced here, after the artefact has been
    // through a socket, a zip, an install and a different wasm runtime. A
    // divergence means something in that chain changed the DSP.
    // ALSO requires a sweep table. Without one the artefact cannot level the
    // keyboard, and taking its rtf while re-measuring for the table would be
    // two sources of truth for one load. Nothing emits a table yet, so this
    // branch does not fire today -- which is the safe direction.
    const bool runtimeMatches = ! runtimeMeasurementNeeded();

    if (runtimeMatches)
    {
        // Same staging as the measured branch below, from the artefact's own
        // numbers: the reference pitch sets the level, the other two set the
        // per-note correction.
        const float ref = faustDeclared_.peakA4 > 0.0f ? faustDeclared_.peakA4
                                                       : faustDeclared_.peak;
        const float trim = ref > 1.0e-6f
            ? juce::jlimit (0.001f, 100.0f, juce::jmin (1.0f, kFaustCeiling / ref))
            : 1.0f;

        faust_->setPitchCompensation (faustDeclared_.pitchPeaks, ref);
        faust_->setOutputCeiling (true);
        faust_->setOutputGain (trim);
        faustTrim_ = trim;
        faustRawPeak_ = faustDeclared_.peak;
        faustVoices_ = juce::jlimit (1, 32, faustDeclared_.capAt4x);
        faust_->setVoiceCount (faustVoices_);
        faustRtf_ = faustDeclared_.rtf;

        // No render happened, so there is nothing to draw. Cleared rather than
        // left stale: showing the PREVIOUS instrument's spectrogram behind this
        // one would be worse than showing none.
        faustSpectrogram_.clear();

        logEvent ("faust_declared rtf=" + juce::String (faustDeclared_.rtf, 1)
                  + " voices=" + juce::String (faustVoices_)
                  + " raw_peak=" + juce::String (faustDeclared_.peak, 6)
                  + " trim=" + juce::String (trim, 4)
                  + " trim_db=" + juce::String (faustDeclared_.trimDb, 1)
                  + " platform=\"" + faustDeclared_.rtfPlatform + "\""
                  + " -- measurement skipped, artefact measured on this runtime");
        return;
    }

    faust_->setOutputGain (1.0f);

    // The cache serves this path too -- it is the one prepareToPlay takes on a
    // sample-rate change, and a rate change is exactly when the old numbers
    // become invalid. cachedMeasurement checks the rate, so a genuine change
    // misses and re-measures while a reopen at the same rate hits.
    if (auto cached = cachedMeasurement())
    {
        logEvent ("faust_measure_cached peak=" + juce::String (cached->peak, 6)
                  + " rtf=" + juce::String (cached->rtf, 1)
                  + " -- sync path");

        applyFaustMeasurement (*cached, 0.0);
        return;
    }

    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    const auto measured = faust_->measure();
    const auto ms = juce::Time::getMillisecondCounterHiRes() - t0;

    applyFaustMeasurement (measured, ms);
    writeCachedMeasurement (measured);
}

void KromosynthAudioProcessor::applyFaustMeasurement (const FaustEngine::Measured& measured,
                                                      double ms)
{
    // Split out of applyFaustTrim so the RENDER can happen on a background
    // thread while this half stays on the message thread. Everything here
    // touches engine settings and editor-visible state; nothing here renders.
    if (faust_ == nullptr) return;

    const float peak = measured.peak;

    // ── level, matched to the preview ───────────────────────────────────────
    //
    // The REFERENCE PITCH sets the level, and the other two pitches only set
    // the per-note correction. a4 is the reference because a preview renders at
    // the sound's stored noteDelta, which is 0 for the sounds checked, and 0 is
    // a4 by the same convention freqForNoteDelta uses on the render server.
    //
    // Attenuate-only, exactly as renderFaustGenome does: a genome quieter than
    // full scale is left alone, so a quiet elite is quiet here too. Boosting it
    // to a target is what made the plugin disagree with the audition.
    const float reference = measured.peakA4 > 0.0f ? measured.peakA4 : peak;

    // A genome that measured silent gets no trim rather than an infinite one.
    float trim = reference > 1.0e-6f ? juce::jmin (1.0f, kFaustCeiling / reference) : 1.0f;

    // Worst case the sweep actually saw, after correction. Reported rather than
    // corrected for: it is the honest answer to "can this instrument clip", and
    // the ceiling in the engine is what stops it doing so audibly.
    float worstCorrected = 0.0f;
    for (size_t i = 0; i < measured.pitchPeaks.size(); ++i)
    {
        const float p = measured.pitchPeaks[i];
        if (p <= 1.0e-6f) continue;
        const float comp = juce::jmin (1.0f, reference / p);
        worstCorrected = juce::jmax (worstCorrected, p * comp);
    }

    // ONLY a broken measurement, not merely a loud one.
    //
    // This tested `peak > 8.0` and replaced the trim with a fixed 0.03125,
    // written when ARTEFACT_NUMBERS had measured nothing in the archive above
    // 2.4. The TIMBRE-seeded runs peak at 56, 706 and 1990 legitimately, so the
    // guard fired on CORRECT measurements and discarded the computed trim --
    // 0.03125 against a correct 0.00142 is 26.9 dB too loud, which is an
    // instrument delivering 22.0 into a ceiling built for 1.0. It also made
    // three instruments with references of 706, 8.1 and 0.54 all log the same
    // trim, which is what gave it away.
    //
    // The real failure it was written for is a peak of 23182060, seen once when
    // the measurement raced the audio thread. That is not a loud genome, it is
    // a broken number, and the threshold now says so. Nothing else needs a
    // special case: trim = min(1, 1/reference) is bounded and correct for every
    // finite peak.
    const bool implausible = ! std::isfinite (peak) || peak > 1.0e4f;
    if (implausible)
        trim = 1.0e-4f;

    trim = juce::jlimit (1.0e-6f, 1.0f, trim);

    // Every note levelled to the reference pitch, so the whole keyboard plays
    // at the level the audition established rather than only one key of it.
    faust_->setPitchCompensation (measured.pitchPeaks, reference);

    // Enabled only now, and only for playback. measure() has just finished, and
    // running it with the ceiling on would have reported a peak the ceiling
    // invented rather than the genome's.
    faust_->setOutputCeiling (true);

    // The genome's sliders are bound to the macro pool at LOAD (bindMacros),
    // not here: this runs again on a sample-rate change, and a user's knob
    // positions must survive that. Nothing in the pool is written during a
    // measurement either way -- measure() takes the genome's own init values,
    // which is also what a knob at its default delivers.

    faust_->setOutputGain (trim);
    faustTrim_ = trim;
    faustRawPeak_ = peak;
    faustSpectrogram_ = measured.spectrogram;

    // Polyphony sized to THIS genome rather than to a constant. The archive
    // spans 36x to 2231x single-voice RTF, so a fixed 8 either wastes an
    // instrument that could carry 32 voices or overcommits one that cannot.
    // §2.7's per-genome cap, computed here because the artefact carries nothing
    // yet; when it does, the stored value is preferred and this is skipped.
    faustVoices_ = juce::jlimit (1, 32, measured.capAt4x);
   #if KROMOSYNTH_PROCESSOR_PROBE
    // tools/processor-probe only. capAt4x comes from a timed render, so it moves
    // with machine load and two renders of one build would differ for reasons
    // that are not the code. Not compiled into the shipped targets.
    if (const auto pinned = juce::SystemStats::getEnvironmentVariable ("KROMOSYNTH_PROBE_VOICES", {});
        pinned.isNotEmpty())
        faustVoices_ = juce::jlimit (1, 32, pinned.getIntValue());
   #endif
    faust_->setVoiceCount (faustVoices_);
    faustRtf_ = measured.rtf;

    if (implausible)
        logEvent ("faust_trim_implausible raw_peak=" + juce::String (peak, 3)
                  + " clamped=" + juce::String (trim, 6)
                  + " -- nothing in the archive exceeds 2.4; suspect the measurement");

    logEvent ("faust_measure rtf=" + juce::String (measured.rtf, 1)
              + " voices=" + juce::String (faustVoices_)
              + " raw_peak=" + juce::String (peak, 6)
              + " c3=" + juce::String (measured.peakC3, 4)
              + " a4=" + juce::String (measured.peakA4, 4)
              + " a5=" + juce::String (measured.peakA5, 4)
              + " spread_db=" + juce::String (20.0f * std::log10 (
                    juce::jmax (1.0e-9f, peak)
                    / juce::jmax (1.0e-9f, juce::jmin (measured.peakC3,
                                  juce::jmin (measured.peakA4, measured.peakA5)))), 1)
              + " reference=" + juce::String (reference, 6)
              + " sweep_worst=" + juce::String (worstCorrected, 4)
              + " trim=" + juce::String (trim, 4)
              + " trim_db=" + juce::String (20.0f * std::log10 (juce::jmax (1.0e-9f, trim)), 1)
              + " measure_ms=" + juce::String (ms, 1));

    // ── the cross-check ─────────────────────────────────────────────────
    //
    // The peak the server declared against the peak measured here, on the same
    // module after a socket, a zip and an install. Two independent
    // implementations over two wasm runtimes, so agreement is evidence the
    // whole chain preserved the DSP -- and this is the only place that
    // comparison happens on a user's machine rather than in a test.
    //
    // A 2 dB band, not equality. The rate and block differ from the server's
    // 48k/512 and that alone moved a peak by 0.66 dB, so a tight bound would
    // report the difference between two correct measurements. 2 dB is wide
    // enough to ignore that and narrow enough that a wrong module, a truncated
    // download or a compile divergence does not hide in it.
    if (faustDeclared_.hasMeasured && faustDeclared_.peak > 1.0e-6f && peak > 1.0e-6f)
    {
        const float deltaDb = 20.0f * std::log10 (peak / faustDeclared_.peak);

        if (std::abs (deltaDb) > 2.0f)
            logEvent ("faust_peak_divergence declared="
                      + juce::String (faustDeclared_.peak, 6)
                      + " measured=" + juce::String (peak, 6)
                      + " delta_db=" + juce::String (deltaDb, 2)
                      + " declared_at=" + juce::String (faustDeclared_.rtfPlatform)
                      + " -- the artefact and this engine disagree about the same module");
    }
}

#endif

void KromosynthAudioProcessor::releaseResources()
{
    logEvent ("audio_callback blocks=" + juce::String (blocksSeen())
              + " reason=releaseResources");

   #if KROMOSYNTH_HAS_SAMPLER
    logRenderStats ("releaseResources");
   #endif
}

void KromosynthAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer,
                                             juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;

    // Counted BEFORE any routing, and deliberately not inside an engine.
    //
    // sampler_render_stats reports engine_->stats(), whose counters only move
    // inside engine_->process() -- which this function skips whenever
    // active_ == Active::none. So "blocks=0" from that line means EITHER the
    // host never pulled audio OR nothing was loaded, and those are the two
    // possibilities anyone debugging silence needs to tell apart. On the first
    // iOS run it read blocks=0 and could not answer whether the phone was
    // rendering at all.
    //
    // Relaxed, and on the audio thread on purpose: one increment per block on a
    // counter nobody reads in the same breath is free, and a fetch_add on an
    // uncontended atomic is not a syscall.
    blocksSeen_.fetch_add (1, std::memory_order_relaxed);

    // RAII, because processBlock has THREE exits: the sampler path returns, the
    // Faust path returns, and the no-engine path falls through to
    // buffer.clear(). Timing at any one of them would silently omit the others,
    // and the omitted case would be indistinguishable from a block that cost
    // nothing.
    //
    // A local class inside a member function has the enclosing function's access
    // rights, so this can call the private recorder without widening it.
    struct BlockLoadTimer
    {
        KromosynthAudioProcessor& proc;
        int frames;
        std::int64_t startedAt = juce::Time::getHighResolutionTicks();

        ~BlockLoadTimer()
        {
            proc.recordBlockLoad (frames, juce::Time::getHighResolutionTicks() - startedAt);
        }
    } blockLoadTimer { *this, buffer.getNumSamples() };

    // Diagnostic notes merged into the HOST's buffer, before any routing, so
    // they reach whichever engine is active by the same path a real note takes.
    //
    // TRY lock: the audio thread must never wait on the message thread, and a
    // diagnostic note arriving one block later is not a defect worth a priority
    // inversion. Empty on every block in normal use.
    {
        const juce::ScopedTryLock sl (testNoteLock_);

        if (sl.isLocked() && ! pendingTestNotes_.isEmpty())
        {
            midiMessages.addEvents (pendingTestNotes_, 0, buffer.getNumSamples(), 0);
            pendingTestNotes_.clear();
        }
    }

    // ── MIDI arrival, counted before any engine sees it ─────────────────────
    //
    // Skipped entirely on the empty buffer, which is every block when nobody is
    // playing, so the scan costs nothing in the normal case.
    if (! midiMessages.isEmpty())
    {
        int inThisBlock = 0;
        bool onSeen[128] = {};

        for (const auto meta : midiMessages)
        {
            const auto m = meta.getMessage();
            ++inThisBlock;

            // Input-monitor ring (synthis-cda.1): fixed-size slot, no
            // allocation, no lock.
            recordCcMonitor (m);

            if (m.isNoteOn())
            {
                midiNoteOns_.fetch_add (1, std::memory_order_relaxed);
                midiLastNote_.store (m.getNoteNumber(), std::memory_order_relaxed);
                midiLastOffset_.store (meta.samplePosition, std::memory_order_relaxed);
                onSeen[m.getNoteNumber() & 127] = true;
            }
            else if (m.isNoteOff())
            {
                midiNoteOffs_.fetch_add (1, std::memory_order_relaxed);

                // Its own note-on was in this same block, so the note has zero
                // length and cannot sound. THE signature to look for: it would
                // explain silence on notes that were definitely pressed.
                if (onSeen[m.getNoteNumber() & 127])
                    midiZeroLength_.fetch_add (1, std::memory_order_relaxed);
            }
        }

        midiEvents_.fetch_add ((std::uint64_t) inThisBlock, std::memory_order_relaxed);

        if (inThisBlock > midiMaxPerBlock_.load (std::memory_order_relaxed))
            midiMaxPerBlock_.store (inThisBlock, std::memory_order_relaxed);
    }

    // ── MIDI CC mapping: learn, apply, consume (synthis-cda.1) ────────────
    //
    // handleCcMessages runs only when a mapping exists or learn is armed, so a
    // plugin with no mappings takes exactly the path it took before this
    // existed — scripts/processor-diff.sh checks that bit-for-bit. The
    // smoothing pass is 21 atomic loads when nothing is mapped.
    handleCcMessages (midiMessages);
    applyCcMappings();

   #if KROMOSYNTH_HAS_WCLAP
    // Rack device CC mappings ride the same discipline: a no-mapping rack takes the early-out inside.
    applyRackCcMappings (midiMessages);
   #endif

    // The STANDALONE on-screen keyboard's own notes, merged into the host
    // buffer (synthis-o2a.1). Placed AFTER the test-note drain above, so a test
    // note is tracked by the keyboard state like any other, and AFTER the
    // diagnostics block, so those counters see exactly what they saw before.
    // Standalone only: in AU/VST3/AUv3 no component ever presses a key on
    // keyboardState, and skipping the call keeps those paths untouched.
    if (wrapperType == wrapperType_Standalone)
        keyboardState.processNextMidiBuffer (midiMessages, 0, buffer.getNumSamples(), true);

    // Read once per block. Faust takes it as an engine setting so that it lands
    // BEFORE the limiter -- turning the level down has to move the signal out
    // of limiting, not just make the limited result quieter. The sampler has no
    // such stage, so it is applied to the buffer afterwards.
    const float levelDb = outputLevelDb_ != nullptr ? outputLevelDb_->get() : 0.0f;
    const float level = juce::Decibels::decibelsToGain (levelDb, -36.0f);

    // Pushed per block rather than per note, so a moving automation lane is
    // heard on notes already sounding rather than only on the next one.
    //
    // BOTH engines, by different routes: Faust applies its own envelope per
    // voice, the sampler shapes sfizz's through the CC modulation the SFZ
    // already declares. Same controls, same reading -- 0 leaves the artefact
    // as generated -- but not the same mechanism, so neither is pretended to
    // be the other.
   #if KROMOSYNTH_HAS_FAUST
    if (faust_ != nullptr && attackS_ != nullptr)
        faust_->setEnvelope (attackS_->get(), decayS_->get(),
                             sustain_->get(), releaseS_->get());
   #endif

   #if KROMOSYNTH_HAS_SAMPLER
    if (engine_ != nullptr && attackS_ != nullptr)
        engine_->setEnvelope (attackS_->get(), decayS_->get(),
                              sustain_->get(), releaseS_->get());
   #endif

    // Routed on active_ rather than on "whichever engine exists", because both
    // engines can be built and both can be constructed while only one holds an
    // instrument. Falling through to the sampler because it happens to be
    // non-null would play silence over a loaded Faust instrument, and silence
    // is the failure mode this codebase keeps having to prove it does not have.
   #if KROMOSYNTH_HAS_SAMPLER
    if (active_ == Active::sampler && engine_ != nullptr)
    {
        engine_->process (buffer, midiMessages);
        buffer.applyGain (level);
        return;
    }
   #endif

   #if KROMOSYNTH_HAS_WCLAP
    if (active_ == Active::wclap && wclap_ != nullptr)
    {
        // The Output default (-9 dB) is headroom for genome instruments, whose peaks are measured and
        // trimmed to a ceiling. A hosted guest already plays at its own designed level, so Output is
        // applied RELATIVE to its default: untouched = unity, and the control still moves it.
        wclap_->process (buffer, midiMessages);
        buffer.applyGain (juce::Decibels::decibelsToGain (levelDb - kOutputDefaultDb, -36.0f));
        return;
    }
    if (active_ == Active::wclapRack && wclapRack_ != nullptr)
    {
        // a whole rack bundle: source instrument (if any) + serial effect chain, as one preset
        wclapRack_->process (buffer, midiMessages);
        buffer.applyGain (juce::Decibels::decibelsToGain (levelDb - kOutputDefaultDb, -36.0f));
        return;
    }
   #endif

   #if KROMOSYNTH_HAS_FAUST
    if (active_ == Active::faust && faust_ != nullptr)
    {
        faust_->setOutputLevel (level);
        applyMacros();
        faust_->process (buffer, midiMessages);
        return;
    }
   #endif

   #if ! (KROMOSYNTH_HAS_SAMPLER || KROMOSYNTH_HAS_FAUST)
    juce::ignoreUnused (midiMessages);
   #endif

    // No engine yet, or built without the sampler. Silence.
    //
    // Worth restating, because it did not stop being true when the sampler
    // arrived: the web app in the webview plays audio through the page's own
    // Web Audio context (@elemaudio/web-renderer, virtual-audio-graph), which
    // goes to the SYSTEM default output — not through this buffer. Audition
    // and playback are two different audio paths at two possibly different
    // sample rates, and §C decided that stays true: audition lives in the
    // webview, the plugin plays instruments. A user who auditions and then
    // loads will be comparing them.
    buffer.clear();
}

bool KromosynthAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    // An instrument: no input bus, one output bus, mono or stereo.
    //
    // Declared rather than left to JUCE's permissive default, which advertised
    // 4, 5, 6, 7 and 8 channel outputs the engine cannot fill. See the header
    // for the auval warning that surfaced it. Mono is kept because
    // SamplerEngine::process genuinely implements it (the scratch downmix),
    // not because a host might ask.
    if (layouts.getMainInputChannels() != 0)
        return false;

    const auto out = layouts.getMainOutputChannelSet();

    return out == juce::AudioChannelSet::mono()
        || out == juce::AudioChannelSet::stereo();
}

juce::AudioProcessorEditor* KromosynthAudioProcessor::createEditor()
{
    return new KromosynthAudioProcessorEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new KromosynthAudioProcessor();
}
