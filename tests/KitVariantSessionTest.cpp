// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// Headless tests for sample-rate variants in a session: the processor plays the installed
// variant of a kit that matches the host rate, keeps the session's kit identity (kit id +
// depth) across machines with different variants installed, and switches variants on a rate
// change without touching the mixer. Kits are generated per test as repository installs
// (<kits>/<id>@<rate>-<depth>/<folder>/flamkit.yaml + flamkit-install.json), and KitLocations
// is injected so the user's FLAM settings file is never read or written.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>

#include "Plugin/PluginProcessor.h"
#include "Repository/KitIndex.h"
#include "MixerTestValues.h"

#include <atomic>
#include <thread>

using namespace flam;
using namespace mixer_test;

namespace {

constexpr int kBlockSize = 256;
constexpr int kLoadTimeoutMs = 20000;
constexpr int kKickNote = 36;
constexpr int kProbeSample = 200;  // inside the sustained hit at either rate
constexpr int kChannels = 4;

const juce::String kKitId = "testkit";
const juce::String kKitName = "Variant Kit";
const juce::String kFolder = "VariantKit";  // archive folder inside each install

// Per-variant sample level, so a render shows which variant is playing.
constexpr float kLevel44 = 0.10f;
constexpr float kLevel48 = 0.05f;
constexpr float kLevelLite = 0.02f;

// ---------------------------------------------------------------------------
// Fixtures

struct ScratchDir
{
    juce::File root = juce::File::getSpecialLocation(juce::File::tempDirectory)
                          .getChildFile("flam-variant-tests-" + juce::Uuid().toString());

    ScratchDir() { root.createDirectory(); }
    ~ScratchDir() { root.deleteRecursively(); }

    juce::File kits() const { return root.getChildFile("kits"); }
};

// A 4-mic kit in `dir`: flamkit.yaml plus one hit on note 36, recorded at `rate`. Channel c
// holds the constant level * (c + 1). Shorter than the 100 ms preload, so fully in memory
// once the kit reports loaded.
juce::File writeKitFiles(const juce::File& dir, int rate, float level)
{
    REQUIRE(dir.getChildFile("samples").createDirectory());

    juce::AudioBuffer<float> hit(kChannels, 4000);
    for (int ch = 0; ch < kChannels; ++ch)
        juce::FloatVectorOperations::fill(hit.getWritePointer(ch), level * static_cast<float>(ch + 1),
                                          hit.getNumSamples());
    {
        std::unique_ptr<juce::FileOutputStream> stream(dir.getChildFile("samples/hit.wav").createOutputStream());
        REQUIRE(stream != nullptr);
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> writer(
            wav.createWriterFor(stream.get(), rate, static_cast<unsigned>(kChannels), 24, {}, 0));
        REQUIRE(writer != nullptr);
        stream.release();  // the writer owns it now
        REQUIRE(writer->writeFromAudioSampleBuffer(hit, 0, hit.getNumSamples()));
    }

    juce::String yaml;
    yaml << "name: \"" << kKitName << "\"\n"
         << "author: \"FLAM Tests\"\n"
         << "version: \"1.0.0\"\n\n"
         << "channels:\n";
    for (int ch = 0; ch < kChannels; ++ch)
        yaml << "  - name: \"Mic " << (ch + 1) << "\"\n";
    yaml << "\nsettings:\n"
         << "  masterGain: 1.0\n"
         << "  maxPolyphony: 8\n"
         << "  useRoundRobin: false\n"
         << "  defaultHumanization: 0.0\n\n"
         << "pieces:\n"
         << "  - name: \"Kick\"\n"
         << "    midiNote: " << kKickNote << "\n"
         << "    articulations:\n"
         << "      - name: \"Hit\"\n"
         << "        chokeGroup: -1\n"
         << "        attackTime: 0.0005\n"
         << "        holdTime: 0.0\n"
         << "        decayTime: 0.001\n"
         << "        sustainLevel: 1.0\n"
         << "        releaseTime: 0.005\n"
         << "        layers:\n"
         << "          - sampleFile: \"samples/hit.wav\"\n"
         << "            velocityMin: 0.0\n"
         << "            velocityMax: 1.0\n"
         << "            gain: 1.0\n"
         << "            roundRobinGroup: 0\n";

    const auto kitFile = dir.getChildFile("flamkit.yaml");
    REQUIRE(kitFile.replaceWithText(yaml));
    return kitFile;
}

juce::File installDir(const juce::File& kitsRoot, int rate, const juce::String& depth)
{
    return kitsRoot.getChildFile(kKitId + "@" + juce::String(rate) + "-" + depth);
}

// One installed variant, laid out exactly as RepositoryManager::installVariant() leaves it.
juce::File writeVariant(const juce::File& kitsRoot, int rate, const juce::String& depth, float level)
{
    kitindex::InstalledVariant iv;
    iv.dir = installDir(kitsRoot, rate, depth);
    iv.kitYaml = writeKitFiles(iv.dir.getChildFile(kFolder), rate, level);
    iv.kitId = kKitId;
    iv.kitName = kKitName;
    iv.version = "1.0";
    iv.depth = depth;
    iv.sampleRate = rate;
    iv.nativeSampleRate = 44100;
    iv.isNative = rate == 44100;
    iv.repoName = "tests";
    REQUIRE(iv.dir.getChildFile(kitindex::kInstallManifestName)
                .replaceWithText(juce::JSON::toString(kitindex::toVar(iv))));
    return iv.kitYaml;
}

KitLocations locations(juce::Array<juce::File> roots = {})
{
    return { [] { return juce::File(); }, [roots] { return roots; } };
}

// Locations whose search-root lookup (the first thing a restore or variant switch does on the
// worker) can be held, to put host calls at a chosen point of a request.
struct HeldLocations
{
    std::atomic<bool> hold { false };
    juce::WaitableEvent entered, release;
    juce::Array<juce::File> roots;

    KitLocations get()
    {
        return { [] { return juce::File(); },
                 [this] {
                     if (hold.load())
                     {
                         entered.signal();
                         release.wait(kLoadTimeoutMs);
                     }
                     return roots;
                 } };
    }
};

// ---------------------------------------------------------------------------
// Host emulation

void prepare(FlamAudioProcessor& p, double rate)
{
    p.setRateAndBufferSizeDetails(rate, kBlockSize);
    p.prepareToPlay(rate, kBlockSize);
}

juce::AudioBuffer<float> renderBlock(FlamAudioProcessor& p, bool noteOn)
{
    juce::AudioBuffer<float> buffer(p.getTotalNumOutputChannels(), kBlockSize);
    buffer.clear();

    juce::MidiBuffer midi;
    if (noteOn)
        midi.addEvent(juce::MidiMessage::noteOn(1, kKickNote, static_cast<juce::uint8>(127)), 0);

    const juce::ScopedLock lock(p.getCallbackLock());
    if (!p.isSuspended())
        p.processBlock(buffer, midi);

    return buffer;
}

juce::MemoryBlock save(FlamAudioProcessor& p)
{
    juce::MemoryBlock block;
    p.getStateInformation(block);
    return block;
}

void restore(FlamAudioProcessor& p, const juce::MemoryBlock& block)
{
    p.setStateInformation(block.getData(), static_cast<int>(block.getSize()));
}

juce::ValueTree stateTree(const juce::MemoryBlock& block)
{
    const auto xml = juce::AudioProcessor::getXmlFromBinary(block.getData(), static_cast<int>(block.getSize()));
    REQUIRE(xml != nullptr);
    return juce::ValueTree::fromXml(*xml);
}

juce::MemoryBlock encode(const juce::ValueTree& tree)
{
    juce::MemoryBlock block;
    const auto xml = tree.createXml();
    REQUIRE(xml != nullptr);
    juce::AudioProcessor::copyXmlToBinary(*xml, block);
    return block;
}

juce::ValueTree kitNode(const juce::MemoryBlock& state)
{
    return stateTree(state).getChildWithName("Kit");
}

juce::ValueTree mixerNode(const juce::MemoryBlock& state)
{
    return stateTree(state).getChildWithName("MixerState");
}

void setParam(FlamAudioProcessor& p, const juce::String& id, float value)
{
    auto* param = p.getValueTreeState().getParameter(id);
    REQUIRE(param != nullptr);
    param->setValueNotifyingHost(param->convertTo0to1(value));
}

float getParam(FlamAudioProcessor& p, const juce::String& id)
{
    auto* param = p.getValueTreeState().getParameter(id);
    REQUIRE(param != nullptr);
    return param->convertFrom0to1(param->getValue());
}

const char* const kEqParams[kBands] = { "eq_31hz", "eq_62hz", "eq_125hz", "eq_250hz", "eq_500hz",
                                        "eq_1khz", "eq_2khz", "eq_4khz", "eq_8khz", "eq_16khz" };

// The master parameters the processor mirrors into the mixer (every block and every
// prepareToPlay), set to applyMaster()'s values so the mirror never disagrees.
void setMasterParams(FlamAudioProcessor& p)
{
    setParam(p, "master_volume", kMasterVolume);
    setParam(p, "eq_enabled", 1.0f);
    for (int b = 0; b < kBands; ++b)
        setParam(p, kEqParams[b], masterBand(b));
    setParam(p, "comp_enabled", 1.0f);
    setParam(p, "comp_threshold", kMasterCompThreshold);
    setParam(p, "comp_ratio", kMasterCompRatio);
    setParam(p, "comp_attack", kMasterCompAttack);
    setParam(p, "comp_release", kMasterCompRelease);
    setParam(p, "comp_makeup_gain", kMasterCompMakeup);
}

// Every parameter and mixer setting a session test checks.
void applySession(FlamAudioProcessor& p)
{
    setParam(p, "humanization", 0.37f);
    setParam(p, "polyphony", 12.0f);
    setMasterParams(p);
    auto& mixer = *p.getMixer();
    REQUIRE(mixer.getNumChannels() == kChannels);
    applyMaster(mixer);
    for (int ch = 0; ch < kChannels; ++ch)
        applyChannel(mixer, ch, valuesFor(ch));
}

void checkSession(FlamAudioProcessor& p)
{
    CHECK(getParam(p, "humanization") == near(0.37f));
    CHECK(getParam(p, "polyphony") == near(12.0f));
    CHECK(getParam(p, "master_volume") == near(kMasterVolume));

    const auto& mixer = *p.getMixer();
    REQUIRE(mixer.getNumChannels() == kChannels);
    checkMaster(mixer);
    for (int ch = 0; ch < kChannels; ++ch)
        checkChannel(mixer, ch, valuesFor(ch));
}

KitSnapshot loadAndWait(FlamAudioProcessor& p, const juce::File& kitFile)
{
    p.loadKit(kitFile);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    const auto snapshot = p.getKitSnapshot();
    REQUIRE(snapshot.status == KitStatus::Loaded);
    return snapshot;
}

// A saved session at `rate` that uses `kitFile` (the variant at that rate) with every
// parameter and mixer setting changed.
juce::MemoryBlock makeSession(const juce::File& kitFile, double rate)
{
    FlamAudioProcessor source;
    source.setKitLocations(locations());
    prepare(source, rate);
    REQUIRE(loadAndWait(source, kitFile).file == kitFile);
    applySession(source);
    return save(source);
}

void checkVariant(const KitSnapshot& snapshot, const juce::File& expected, int rate,
                  const juce::String& depth = "full")
{
    CHECK(snapshot.status == KitStatus::Loaded);
    CHECK(snapshot.file == expected);
    CHECK(snapshot.reference.path == expected.getFullPathName());
    CHECK(snapshot.reference.name == kKitName);
    CHECK(snapshot.reference.kitId == kKitId);
    CHECK(snapshot.reference.depth == depth);
    CHECK(snapshot.reference.sampleRate == rate);
}

float probeLeft(FlamAudioProcessor& p)
{
    return renderBlock(p, true).getSample(0, kProbeSample);
}

} // namespace

// ===========================================================================

TEST_CASE("An installed variant loads its sibling at the host rate, never another depth",
          "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);
    const auto lite44 = writeVariant(scratch.kits(), 44100, "lite", kLevelLite);

    const int host = GENERATE(44100, 48000);
    INFO("host rate " << host);
    const auto expected = host == 48000 ? full48 : full44;

    FlamAudioProcessor p;
    p.setKitLocations(locations());
    prepare(p, host);

    // Whichever rate the user picks, the copy at the host rate plays.
    checkVariant(loadAndWait(p, full44), expected, host);
    checkVariant(loadAndWait(p, full48), expected, host);
    CHECK(p.getKitSnapshot().hostSampleRate == Approx(host));

    // Lite is installed only at 44.1 kHz: that is what plays, even at 48 kHz with full there.
    checkVariant(loadAndWait(p, lite44), lite44, 44100, "lite");
    const auto generation = p.getKitSnapshot().generation;
    prepare(p, host == 48000 ? 44100 : 48000);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), lite44, 44100, "lite");
    CHECK(p.getKitSnapshot().generation == generation);  // nothing to switch to, nothing reloaded

    // The saved reference names the kit and depth.
    const auto kit = kitNode(save(p));
    CHECK(kit.getProperty("kitId").toString() == kKitId);
    CHECK(kit.getProperty("depth").toString() == "lite");
    CHECK(static_cast<int>(kit.getProperty("sampleRate")) == 44100);
}

TEST_CASE("A kit without install metadata loads exactly as asked", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    writeVariant(scratch.kits(), 48000, "full", kLevel48);

    // Looks like an install by its directory name, sits next to the real ones, has no manifest.
    const auto lookalike = writeKitFiles(installDir(scratch.kits(), 44100, "full").getChildFile(kFolder),
                                         44100, kLevel44);
    // A hand-made copy in a library.
    const auto library = writeKitFiles(scratch.root.getChildFile("library").getChildFile(kFolder),
                                       44100, kLevel44);

    for (const auto& kitFile : { lookalike, library })
    {
        INFO(kitFile.getFullPathName());
        FlamAudioProcessor p;
        p.setKitLocations(locations({ scratch.kits() }));
        prepare(p, 48000);

        const auto snapshot = loadAndWait(p, kitFile);
        CHECK(snapshot.file == kitFile);
        CHECK(snapshot.reference == KitReference::forFile(kitFile, kKitName));
        CHECK_FALSE(snapshot.reference.isVariant());

        // No switch on a rate change either.
        prepare(p, 44100);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        CHECK(p.getKitSnapshot().generation == snapshot.generation);
        CHECK(p.getKitSnapshot().file == kitFile);

        // Saved exactly as before variants existed: path, name, dirName and nothing else.
        const auto saved = save(p);
        const auto kit = kitNode(saved);
        CHECK(kit.getNumProperties() == 3);
        CHECK(kit.getProperty("path").toString() == kitFile.getFullPathName());

        FlamAudioProcessor restored;
        restored.setKitLocations(locations({ scratch.kits() }));
        restore(restored, saved);
        prepare(restored, 48000);
        REQUIRE(restored.waitForKitLoad(kLoadTimeoutMs));
        CHECK(restored.getKitSnapshot().file == kitFile);
    }
}

TEST_CASE("A restore before prepareToPlay loads the session-rate variant once", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);

    const auto saved = makeSession(full48, 48000);
    const auto kit = kitNode(saved);
    CHECK(kit.getProperty("kitId").toString() == kKitId);
    CHECK(kit.getProperty("depth").toString() == "full");
    CHECK(static_cast<int>(kit.getProperty("sampleRate")) == 48000);
    CHECK(static_cast<int>(kit.getProperty("sessionSampleRate")) == 48000);

    SECTION("host order, same rate: one load, no switch")
    {
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, saved);
        const auto generation = p.getKitSnapshot().generation;
        prepare(p, 48000);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full48, 48000);
        CHECK(p.getKitSnapshot().generation == generation);
        checkSession(p);
    }

    SECTION("no prepareToPlay at all: the saved session rate predicts the variant")
    {
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, saved);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full48, 48000);
        checkSession(p);
    }

    SECTION("reopened at another rate, prepared while the restore is queued: picked at load time")
    {
        HeldLocations held;
        held.hold = true;
        FlamAudioProcessor p;
        p.setKitLocations(held.get());
        restore(p, saved);
        REQUIRE(held.entered.wait(kLoadTimeoutMs));
        const auto generation = p.getKitSnapshot().generation;

        prepare(p, 44100);
        held.hold = false;
        held.release.signal();
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));

        checkVariant(p.getKitSnapshot(), full44, 44100);
        CHECK(p.getKitSnapshot().generation == generation);  // the 48 kHz copy was never loaded
        checkSession(p);
    }

    SECTION("reopened at another rate, prepared after the restore finished: switched")
    {
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, saved);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full48, 48000);

        prepare(p, 44100);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full44, 44100);
        checkSession(p);
    }
}

TEST_CASE("A host rate change switches the variant and keeps every mixer setting", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);

    FlamAudioProcessor p;
    p.setKitLocations(locations());
    prepare(p, 48000);
    checkVariant(loadAndWait(p, full48), full48, 48000);
    applySession(p);
    renderBlock(p, true);  // the master mirror has run

    const auto before = p.getMixer()->getState();
    const auto names = Mixer::getChannelNamesFromState(before);
    auto generation = p.getKitSnapshot().generation;

    prepare(p, 44100);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), full44, 44100);
    CHECK(p.getKitSnapshot().generation != generation);
    checkSession(p);
    CHECK(Mixer::getChannelNamesFromState(p.getMixer()->getState()) == names);
    CHECK(p.getMixer()->getState().isEquivalentTo(before));

    // Same rate again, or a rate with no installed copy: nothing happens.
    generation = p.getKitSnapshot().generation;
    prepare(p, 44100);
    prepare(p, 96000);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    CHECK(p.getKitSnapshot().generation == generation);
    CHECK(p.getKitSnapshot().file == full44);

    // And back.
    prepare(p, 48000);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), full48, 48000);
    checkSession(p);
    renderBlock(p, true);
    CHECK(p.getMixer()->getState().isEquivalentTo(before));

    const auto kit = kitNode(save(p));
    CHECK(kit.getProperty("path").toString() == full48.getFullPathName());
    CHECK(static_cast<int>(kit.getProperty("sessionSampleRate")) == 48000);
}

TEST_CASE("A variant installed after the kit loaded is picked up on rescan", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);

    FlamAudioProcessor p;
    p.setKitLocations(locations());
    prepare(p, 48000);
    checkVariant(loadAndWait(p, full44), full44, 44100);
    applySession(p);

    // Nothing new installed: the rescan finds the same copy and keeps it (no reload).
    p.rescanKitVariants();
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), full44, 44100);
    checkSession(p);

    // The session-rate copy finishes downloading.
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);
    p.rescanKitVariants();
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), full48, 48000);
    checkSession(p);

    // At the session rate already: a rescan does not even start.
    const auto generation = p.getKitSnapshot().generation;
    p.rescanKitVariants();
    CHECK(p.getKitSnapshot().generation == generation);
}

TEST_CASE("A session opens with the rate that is installed and keeps its identity",
          "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;

    const int savedRate = GENERATE(48000, 44100);
    const int otherRate = savedRate == 48000 ? 44100 : 48000;
    INFO("saved at " << savedRate << ", only " << otherRate << " installed");

    auto writeAt = [&](int rate) {
        return writeVariant(scratch.kits(), rate, "full", rate == 44100 ? kLevel44 : kLevel48);
    };
    const auto savedKit = writeAt(savedRate);
    const auto otherKit = writeAt(otherRate);
    const auto saved = makeSession(savedKit, savedRate);
    REQUIRE(installDir(scratch.kits(), savedRate, "full").deleteRecursively());

    FlamAudioProcessor p;
    p.setKitLocations(locations());
    restore(p, saved);
    prepare(p, savedRate);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));

    checkVariant(p.getKitSnapshot(), otherKit, otherRate);  // not Missing
    checkSession(p);

    // Re-saving keeps the identity, records where the kit is now, and is stable.
    const auto resaved = save(p);
    const auto kit = kitNode(resaved);
    CHECK(kit.getProperty("kitId").toString() == kKitId);
    CHECK(kit.getProperty("depth").toString() == "full");
    CHECK(kit.getProperty("path").toString() == otherKit.getFullPathName());
    CHECK(static_cast<int>(kit.getProperty("sampleRate")) == otherRate);
    CHECK(static_cast<int>(kit.getProperty("sessionSampleRate")) == savedRate);
    CHECK(kitNode(save(p)).isEquivalentTo(kit));
    CHECK(mixerNode(resaved).isEquivalentTo(mixerNode(save(p))));

    // Back on a machine with the session's rate installed, the re-saved session uses it.
    const auto reinstalled = writeAt(savedRate);
    FlamAudioProcessor back;
    back.setKitLocations(locations());
    restore(back, resaved);
    prepare(back, savedRate);
    REQUIRE(back.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(back.getKitSnapshot(), reinstalled, savedRate);
    checkSession(back);
    CHECK(kitNode(save(back)).getProperty("path").toString() == reinstalled.getFullPathName());
}

TEST_CASE("Another depth of the kit is never substituted", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);
    writeVariant(scratch.kits(), 48000, "lite", kLevelLite);
    writeVariant(scratch.kits(), 44100, "lite", kLevelLite);

    const auto saved = makeSession(full48, 48000);
    REQUIRE(installDir(scratch.kits(), 48000, "full").deleteRecursively());

    // Search roots as the library derives them (an install directory) and the kits root:
    // both lead to a lite copy with the same kit name and folder name.
    FlamAudioProcessor p;
    p.setKitLocations(locations({ installDir(scratch.kits(), 48000, "lite"), scratch.kits() }));
    restore(p, saved);
    prepare(p, 48000);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));

    const auto snapshot = p.getKitSnapshot();
    CHECK(snapshot.status == KitStatus::Missing);
    CHECK(snapshot.file == juce::File());
    CHECK(snapshot.reference.kitId == kKitId);
    CHECK(snapshot.reference.depth == "full");
    CHECK(snapshot.error.contains("lite"));
    checkSession(p);  // the saved layout and settings are kept

    const auto resaved = save(p);
    CHECK(kitNode(resaved).getProperty("path") == kitNode(saved).getProperty("path"));
    CHECK(kitNode(resaved).getProperty("depth").toString() == "full");
    CHECK(mixerNode(resaved).isEquivalentTo(mixerNode(saved)));
}

TEST_CASE("Saving during a variant switch loses neither the kit nor the mixer", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);

    HeldLocations held;
    FlamAudioProcessor p;
    p.setKitLocations(held.get());
    prepare(p, 48000);
    checkVariant(loadAndWait(p, full48), full48, 48000);
    applySession(p);
    renderBlock(p, true);
    const auto mixerBefore = p.getMixer()->getState();

    // Hold the switch inside the worker, then save.
    held.hold = true;
    prepare(p, 44100);
    REQUIRE(held.entered.wait(kLoadTimeoutMs));
    CHECK(p.getKitSnapshot().status == KitStatus::Loading);

    const auto during = save(p);
    CHECK(kitNode(during).getProperty("path").toString() == full48.getFullPathName());  // still there
    CHECK(kitNode(during).getProperty("kitId").toString() == kKitId);
    CHECK(kitNode(during).getProperty("depth").toString() == "full");
    CHECK(mixerNode(during).isEquivalentTo(mixerBefore));

    // Real-time blocks keep playing the old variant meanwhile; they never wait.
    const auto started = juce::Time::getMillisecondCounterHiRes();
    renderBlock(p, true);
    CHECK(juce::Time::getMillisecondCounterHiRes() - started < 1000.0);

    held.hold = false;
    held.release.signal();
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(p.getKitSnapshot(), full44, 44100);
    checkSession(p);
    CHECK(mixerNode(save(p)).isEquivalentTo(mixerBefore));

    // The mid-switch save restores completely, at the rate it was taken at.
    FlamAudioProcessor restored;
    restored.setKitLocations(locations());
    restore(restored, during);
    prepare(restored, 44100);
    REQUIRE(restored.waitForKitLoad(kLoadTimeoutMs));
    checkVariant(restored.getKitSnapshot(), full44, 44100);
    checkSession(restored);
}

TEST_CASE("An offline render waits for a variant switch", "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);

    // What the 44.1 kHz copy renders at 44.1 kHz (neutral mixer).
    float expected = 0.0f;
    {
        FlamAudioProcessor reference;
        reference.setKitLocations(locations());
        prepare(reference, 44100);
        checkVariant(loadAndWait(reference, full44), full44, 44100);
        expected = probeLeft(reference);
    }
    REQUIRE(std::abs(expected) > 0.01f);

    HeldLocations held;
    FlamAudioProcessor offline;
    offline.setKitLocations(held.get());
    prepare(offline, 48000);
    checkVariant(loadAndWait(offline, full48), full48, 48000);
    const float before = probeLeft(offline);
    CHECK(before / expected == Approx(kLevel48 / kLevel44).epsilon(0.02));

    offline.setNonRealtime(true);
    held.hold = true;
    prepare(offline, 44100);
    REQUIRE(held.entered.wait(kLoadTimeoutMs));

    // Release the worker only once the render below is (very likely) already waiting.
    std::thread releaser([&] {
        juce::Thread::sleep(150);
        held.hold = false;
        held.release.signal();
    });
    const float after = probeLeft(offline);
    releaser.join();

    CHECK(offline.getKitSnapshot().status == KitStatus::Loaded);
    CHECK(offline.getKitSnapshot().file == full44);
    CHECK(after == Approx(expected).epsilon(0.01));
}

TEST_CASE("A version-2 state saved before kit identities were stored still restores",
          "[plugin][variants]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto full44 = writeVariant(scratch.kits(), 44100, "full", kLevel44);
    const auto full48 = writeVariant(scratch.kits(), 48000, "full", kLevel48);

    // What the previous build wrote for this kit: <Kit path name dirName/> only.
    auto tree = stateTree(makeSession(full48, 48000));
    auto kit = tree.getChildWithName("Kit");
    for (const auto* name : { "kitId", "depth", "sampleRate", "sessionSampleRate" })
        kit.removeProperty(name, nullptr);
    REQUIRE(kit.getNumProperties() == 3);
    REQUIRE(static_cast<int>(tree.getProperty("version")) == 2);
    const auto legacy = encode(tree);

    SECTION("same rate")
    {
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, legacy);
        prepare(p, 48000);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full48, 48000);
        checkSession(p);

        // The next save adds the identity; the version stays 2.
        const auto upgraded = stateTree(save(p));
        CHECK(static_cast<int>(upgraded.getProperty("version")) == FlamAudioProcessor::stateVersion);
        CHECK(FlamAudioProcessor::stateVersion == 2);
        CHECK(upgraded.getChildWithName("Kit").getProperty("kitId").toString() == kKitId);
    }

    SECTION("other rate")
    {
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, legacy);
        prepare(p, 44100);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full44, 44100);
        checkSession(p);
    }

    SECTION("the saved variant is gone: its identity comes from the saved path")
    {
        REQUIRE(installDir(scratch.kits(), 48000, "full").deleteRecursively());
        FlamAudioProcessor p;
        p.setKitLocations(locations());
        restore(p, legacy);
        prepare(p, 48000);
        REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
        checkVariant(p.getKitSnapshot(), full44, 44100);
        checkSession(p);
    }
}
