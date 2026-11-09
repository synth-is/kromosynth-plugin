// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
#include "InstrumentLibrary.h"
#include "SubstrateRouting.h"

namespace
{

/** Resolves the CONTAINER and the REASON for it together.

    One function rather than two, because root() and rootOrigin() must never
    describe different things. A log line naming a path the scan is not using
    would be worse than no log line at all -- the same failure as a probe
    reporting "identical" for code that ran.

    THE CONTAINER, not the instrument root, since 2026-09-15. Instruments are no
    longer the only thing that lives here: a single render delivered through the
    `synthis://render` sentinel lands in a sibling `Renders/` outbox
    (RenderOutbox.h). Both directories must resolve through the same branch --
    an appex writing a render into its private Documents while reading
    instruments from the App Group would be two halves of the plugin
    disagreeing about which sandbox they are in, and the symptom would be a
    render that never reaches the container app.
*/
struct ResolvedRoot
{
    juce::File container;   ///< Instruments/ and Renders/ are children of this
    InstrumentLibrary::RootOrigin origin;
};

ResolvedRoot resolveRoot()
{
   #if JUCE_IOS
    // NOT userMusicDirectory, and this is the trap that produced a wrong answer
    // silently once already: ~/Music does not exist on iOS and the app
    // container's root is not writable, so the macOS path failed at
    // createDirectory and surfaced as "Could not create the instrument library
    // directory" -- ArtifactAcquisition.cpp:566. JUCE maps userMusicDirectory to
    // "~/Music" on BOTH platforms (juce_Files_mac.mm:207), which is why it came
    // back as a runtime failure rather than a compile error.
    //
    // THE APP GROUP CONTAINER, shared by the standalone app and the AUv3.
    //
    // An app extension gets its own container and cannot read the container
    // app's Documents. Measured, not assumed: the AUv3 reported 0 instruments
    // against the app's 4, and the shell displayed
    // .../Containers/Data/PluginKitPlugin/<uuid>/Documents/Instruments --
    // PluginKitPlugin, not Application. See docs/AUV3_IOS_FINDINGS.md C1 and C13.
    //
    // No .mm translation unit needed: juce_core already wraps
    // containerURLForSecurityApplicationGroupIdentifier. An earlier plan assumed
    // this file would have to become Objective-C++ for this.
    //
    // KROMOSYNTH_APP_GROUP_ID comes from src/CMakeLists.txt, which is also what
    // feeds APP_GROUP_IDS into the signed entitlement. ONE string with two
    // consumers, so the entitlement and the lookup cannot drift apart. A
    // mismatch would produce no error anywhere -- just an empty library.
    const auto group = juce::File::getContainerForSecurityApplicationGroupIdentifier (
                           KROMOSYNTH_APP_GROUP_ID);

    // isDirectory(), not exists() and not a test for an empty path. JUCE returns
    // a NON-EXISTENT File on failure rather than throwing, and iOS creates this
    // container at INSTALL time whenever the entitlement resolves at all -- so
    // "is it a directory" is exactly the question, and a false answer means the
    // entitlement did not take.
    if (group.isDirectory())
        return { group, InstrumentLibrary::RootOrigin::appGroup };

    // FALLBACK, and deliberately a working one rather than the broken group
    // path. Documents is where the library lived before the App Group:
    // writable, and with FILE_SHARING_ENABLED reachable over Finder and the
    // Files app.
    //
    // Returning the invalid group path instead would degrade to
    // working-but-EMPTY, which reads to a user as "you have downloaded
    // nothing". This degrades to working-but-PRIVATE, and the difference is
    // visible two ways: rootOriginName() in the log, and the path the shell
    // already displays through the getLibraryRoot native function.
    //
    // What the move to the group container COSTS is Finder and Files.app
    // visibility -- FILE_SHARING_ENABLED exposes only this app's own Documents.
    //
    // AND THERE IS CURRENTLY NO KNOWN SUBSTITUTE. An earlier version of this
    // comment claimed the container could be read from a Mac with
    //   xcrun devicectl device info files --domain-type appGroupDataContainer
    // That was wrong in the worst way: the command SUCCEEDS and returns a view
    // frozen at install time, so it reports a stale directory listing with no
    // indication that it is stale. It was believed over the running system for
    // most of a session. See AUV3_IOS_FINDINGS.md C16, which retracts C8.
    //
    // The only trustworthy view of the shared library is the plugin's own: the
    // count and path the shell shows through the getLibraryRoot native
    // function, and library= in the log.
    //
    // No "Synth.is" segment on either iOS branch, unlike macOS. There the
    // directory sits in a shared ~/Music alongside other vendors' folders and
    // needs a name to own; here the container is already private to this app or
    // this app group, and the extra level would only deepen every path.
    return { juce::File::getSpecialLocation (juce::File::userDocumentsDirectory),
             InstrumentLibrary::RootOrigin::privateContainer };
   #else
   #if KROMOSYNTH_PROCESSOR_PROBE
    // tools/processor-probe only: render from a fixture library instead of the
    // user's ~/Music. A compile definition of that one target, so the shipped
    // plugin has no environment variable that can redirect its library.
    if (const auto fixture = juce::SystemStats::getEnvironmentVariable ("KROMOSYNTH_PROBE_LIBRARY", {});
        fixture.isNotEmpty())
        return { juce::File (fixture), InstrumentLibrary::RootOrigin::userMusic };
   #endif
    return { juce::File::getSpecialLocation (juce::File::userMusicDirectory)
                 .getChildFile ("Synth.is"),
             InstrumentLibrary::RootOrigin::userMusic };
   #endif
}

} // namespace

juce::File InstrumentLibrary::containerRoot()
{
    // NOT CACHED, and deliberately not a function-level static. That would
    // freeze an early failure into every later call, which is how a wrong
    // answer survives the fix for it. This is a container lookup, not a network
    // round trip.
    return resolveRoot().container;
}

juce::File InstrumentLibrary::root()
{
    // The "Instruments" segment lives HERE and not in resolveRoot, so that the
    // three platform branches say only which container, and the two consumers
    // say only which subdirectory. Adding Renders/ the other way round would
    // have meant a fourth and fifth branch saying the same thing twice.
    return containerRoot().getChildFile ("Instruments");
}

InstrumentLibrary::RootOrigin InstrumentLibrary::rootOrigin()
{
    return resolveRoot().origin;
}

const char* InstrumentLibrary::rootOriginName()
{
    switch (rootOrigin())
    {
        case RootOrigin::appGroup:         return "appGroup";
        case RootOrigin::privateContainer: return "privateContainer";
        case RootOrigin::userMusic:        return "userMusic";
    }

    return "unknown";
}

namespace
{

/** The seven dimensions, in DESCRIPTOR_DIMENSIONS index order. */
const char* const kDescriptorNames[] = {
    "brightness", "noisiness", "rolloff", "energy", "percussive", "richness", "width"
};

/** Reads a nested object, or a void var when the key is absent.

    Chaining through these rather than testing at each level, because the whole
    sidecar is optional and so is every block in it: a file with no
    "character" is the normal case for an unadopted candidate, not an error to
    branch on.
*/
juce::var child (const juce::var& v, const char* key)
{
    if (auto* obj = v.getDynamicObject())
        return obj->getProperty (key);

    return {};
}

bool present (const juce::var& v, const char* key)
{
    auto* obj = v.getDynamicObject();
    return obj != nullptr && obj->hasProperty (key);
}

juce::String text (const juce::var& v, const char* key)
{
    return child (v, key).toString().trim();
}

} // namespace

const char* InstrumentLibrary::descriptorName (int index)
{
    return juce::isPositiveAndBelow (index, kNumDescriptors) ? kDescriptorNames[index] : "";
}

InstrumentLibrary::Metadata InstrumentLibrary::readSidecar (const juce::File& folder)
{
    Metadata m;

    const auto sidecar = folder.getChildFile ("synthis.json");

    if (! sidecar.existsAsFile())
        return m;

    // Fails quietly to empty. A malformed sidecar should cost the instrument
    // its nice label, not its place in the list -- the SFZ or the .wasm is the
    // thing that makes it playable, and this file is decoration on top of it.
    const auto root = juce::JSON::parse (sidecar.loadFileAsString());

    if (root.getDynamicObject() == nullptr)
        return m;

    m.name       = text (root, "name");
    m.acquiredAt = text (root, "acquiredAt");

    const auto source = child (root, "source");

    m.substrate      = text (source, "substrate");
    m.evolutionRunId = text (source, "evolutionRunId");
    m.soundClass     = text (source, "class");

    // Only what tells two renditions of one sound apart. sampleRate and
    // pitchSampling are in the artefact too but do not distinguish anything a
    // person is choosing between.
    if (auto* render = child (source, "render").getDynamicObject())
    {
        m.hasRender = true;
        m.renderDuration = (double) render->getProperty ("duration");
        m.velocityLayers = (int) render->getProperty ("velocityLayers");

        if (auto* range = render->getProperty ("pitchRange").getDynamicObject())
        {
            m.pitchLow  = range->getProperty ("low").toString();
            m.pitchHigh = range->getProperty ("high").toString();
        }
    }
    m.creator        = text (source, "creator");
    m.discoveredAt   = text (source, "discoveredAt");
    m.adoptedAt      = text (source, "adoptedAt");
    m.renderedAt     = text (source, "renderedAt");

    // Only when actually present, so "generation 0" and "no generation
    // recorded" stay distinguishable -- generation 0 is a real seed.
    if (present (source, "generation"))
        m.generation = (int) child (source, "generation");

    // A list, because a multi-sound instrument has several. The first is the
    // primary one (RENDERS_SOUND carries is_primary), and that is the one worth
    // showing beside a single-line list entry.
    if (auto* ids = child (source, "soundIds").getArray())
        if (! ids->isEmpty())
            m.soundId = ids->getFirst().toString().trim();

    const auto character = child (root, "character");

    m.soundType              = text (character, "soundType");
    m.labelledAt             = text (character, "labelledAt");
    m.labelsAreCorpusRelative = (bool) child (character, "labelsAreCorpusRelative");

    const auto labels = child (character, "labels");

    for (int i = 0; i < kNumDescriptors; ++i)
        m.labels[i] = text (labels, kDescriptorNames[i]);

    // ALL SEVEN OR NONE. A vector of the wrong length is refused rather than
    // read as far as it goes: the dimensions are positional, so a six-element
    // array would silently shift `width` into `richness` and every ordering
    // built on it would be wrong while looking fine.
    if (auto* raw = child (character, "descriptors").getArray())
    {
        if (raw->size() == kNumDescriptors)
        {
            for (int i = 0; i < kNumDescriptors; ++i)
                m.descriptors[i] = (float) (double) raw->getUnchecked (i);

            m.hasDescriptors = true;
        }
    }

    const auto measured = child (root, "measured");

    // `trim` is the flag rather than the block being non-void, because a block
    // that arrived without it cannot be used for the one thing the plugin would
    // skip work for, and half-trusting it would mean loading an instrument at
    // an unmeasured level.
    if (present (measured, "trim"))
    {
        m.hasMeasured   = true;
        m.trim          = (float) (double) child (measured, "trim");
        m.trimDb        = (float) (double) child (measured, "trimDb");
        m.peak          = (float) (double) child (measured, "peak");
        m.peakC3        = (float) (double) child (measured, "peakC3");
        m.peakA4        = (float) (double) child (measured, "peakA4");
        m.peakA5        = (float) (double) child (measured, "peakA5");

        // Optional and, today, always absent. Read whole or not at all for the
        // same reason the descriptor vector is: the entries are positional, and
        // a short table would shift every pitch above the gap.
        if (auto* sweep = child (measured, "pitchPeaks").getArray())
        {
            if (sweep->size() >= 2)
            {
                m.pitchPeaks.reserve ((size_t) sweep->size());
                for (const auto& v : *sweep)
                    m.pitchPeaks.push_back ((float) (double) v);
            }
        }
        m.rtf           = (double) child (measured, "rtf");
        m.rtfPlatform   = text (measured, "rtfPlatform");
        m.capAt4x       = (int) child (measured, "capAt4x");
        m.articulation  = text (measured, "articulation");
        m.hasGate       = (bool) child (measured, "hasGate");
    }

    return m;
}

juce::String InstrumentLibrary::readSidecarName (const juce::File& folder)
{
    return readSidecar (folder).name;
}

bool InstrumentLibrary::remove (const juce::String& id) const
{
    // resolve() carries the id validation AND answers whether this is really an
    // instrument, so a caller cannot use this to move an arbitrary directory
    // under the library root to the Trash.
    if (resolve (id).kind == Kind::none)
        return false;

    const auto folder = root().getChildFile (id);

    if (! folder.isDirectory())
        return false;

    // moveToTrash rather than deleteRecursively. The instrument cost an
    // extraction from a monthly quota; the Trash is where a reversible deletion
    // belongs, and it is what makes a single click on a small button in a list
    // an acceptable interaction at all.
    return folder.moveToTrash();
}

juce::String InstrumentLibrary::readDisplayName (const juce::File& sfz,
                                                 const juce::String& fallbackId)
{
    // Only the header. Reading the whole file to find a comment would mean
    // opening every SFZ on every scan, and these run to tens of kilobytes.
    juce::FileInputStream stream (sfz);

    if (! stream.openedOk())
        return fallbackId;

    const auto header = stream.readString().substring (0, 2048);

    for (const auto& line : juce::StringArray::fromLines (header))
    {
        const auto trimmed = line.trim();

        if (! trimmed.startsWith ("//"))
            continue;

        const auto body = trimmed.substring (2).trim();

        // Both spellings. kromosynth-vi writes "Sounds:" from the standard VI
        // generator and "Sound:" from the XY morph one -- found by reading two
        // artefacts after the first version, which matched only the plural,
        // silently fell back to the directory name for every XY instrument.
        // Generalising from one example, again.
        if (body.startsWithIgnoreCase ("Sounds:") || body.startsWithIgnoreCase ("Sound:"))
        {
            const auto value = body.fromFirstOccurrenceOf (":", false, false).trim();

            if (value.isNotEmpty())
                return value;
        }
    }

    return fallbackId;
}

std::vector<InstrumentLibrary::Entry> InstrumentLibrary::scan() const
{
    std::vector<Entry> entries;

    const auto base = root();

    if (! base.isDirectory())
        return entries;

    for (const auto& dir : juce::RangedDirectoryIterator (base, false, "*",
                                                          juce::File::findDirectories))
    {
        const auto folder = dir.getFile();

        // resolve() rather than a second instrument.sfz test. The listing and
        // the loading MUST agree about what counts as an instrument: when they
        // did not, a Faust folder loaded perfectly and never appeared in the
        // list, so there was no way to ask for it.
        const auto resolved = resolve (folder.getFileName());

        // Silently skipping a directory that resolves to nothing is right --
        // a samples folder or a partial download is not an error -- but note
        // this is the one place the library can be quietly wrong. A download
        // that lands samples and dies before writing the SFZ leaves a
        // directory that simply does not appear. The acquisition path should
        // write the SFZ last for exactly this reason, and a Faust artefact
        // should write instrument.json last for the same one.
        if (resolved.kind == Kind::none)
            continue;

        Entry entry;
        entry.id = folder.getFileName();
        entry.primary = resolved.primary;
        entry.kind = resolved.kind;
        // The sidecar wins when present. It holds the label the site showed on
        // the card the user clicked, which is the only name they have ever seen
        // for this instrument. The SFZ header's "Sounds:" ULID is a fallback for
        // instruments that predate acquisition or were placed here by hand.
        //
        // Read whole rather than name-only: the shell sorts and filters on the
        // rest of it (ARTEFACT_CONTRACT §4), and one read per instrument per
        // scan is the same cost the name alone used to be.
        entry.meta = readSidecar (folder);
        entry.name = entry.meta.name;

        // readDisplayName parses an SFZ header, so it has nothing to say about
        // a Faust module. Falling back to the folder name there rather than
        // handing it a .wasm to misparse.
        if (entry.name.isEmpty())
            entry.name = resolved.kind == Kind::sampler
                       ? readDisplayName (resolved.primary, entry.id)
                       : entry.id;

        entries.push_back (std::move (entry));
    }

    std::sort (entries.begin(), entries.end(),
               [] (const Entry& a, const Entry& b)
               {
                   return a.name.compareIgnoreCase (b.name) < 0;
               });

    return entries;
}

InstrumentLibrary::Resolved InstrumentLibrary::resolve (const juce::String& id) const
{
    // Rejects anything that could escape the library root. `id` arrives from
    // JavaScript, so "../../../etc/passwd" is a string someone can send, and
    // File::getChildFile would resolve it happily.
    //
    // This is the ONLY place that check lives. pathFor delegates here rather
    // than repeating it, because a second copy is a second thing to forget to
    // update.
    if (id.isEmpty() || id.containsChar ('/') || id.containsChar ('\\')
        || id.contains (".."))
        return {};

    const auto folder = root().getChildFile (id);

   #if KROMOSYNTH_HAS_WCLAP
    // A wclap-rack bundle directory (rack.json + MANIFEST.json + bundles/) is its own instrument
    // kind: the whole rack is one preset of the plugin.
    if (folder.getChildFile ("rack.json").existsAsFile() && folder.getChildFile ("MANIFEST.json").existsAsFile())
        return { Kind::wclapRack, folder, {} };

    // The pure routing function decides, from the file list alone, so that this and its test
    // (tools/wclap-probe/routing_test.cpp) cannot disagree about which substrate an entry is.
    // A hosted guest wins over a bare Faust or SFZ file (an sfz preview may ship beside it).
    {
        std::vector<std::string> files;
        for (const auto& name : { "instrument.sfz", "instrument.wasm", "instrument.wclap/module.wasm" })
            if (folder.getChildFile (name).existsAsFile())
                files.push_back (name);

        if (kromosynth::substrateForFiles (files) == kromosynth::Substrate::wclap)
            return { Kind::wclap, folder.getChildFile ("instrument.wclap"), {} };
    }
   #endif

    const auto sfz = folder.getChildFile ("instrument.sfz");
    if (sfz.existsAsFile())
        return { Kind::sampler, sfz, {} };

    const auto wasm = folder.getChildFile ("instrument.wasm");
    const auto json = folder.getChildFile ("instrument.json");

    // BOTH are required. A .wasm without its .json is not a degraded
    // instrument, it is an unplayable one: the struct size and the parameter
    // byte offsets live in the JSON and cannot be recovered from the module.
    if (wasm.existsAsFile() && json.existsAsFile())
        return { Kind::faust, wasm, json };

    return {};
}

juce::File InstrumentLibrary::pathFor (const juce::String& id) const
{
    const auto r = resolve (id);
    return r.kind == Kind::sampler ? r.primary : juce::File{};
}
