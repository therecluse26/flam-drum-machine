// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// Headless FlamAudioProcessor render tests: where processBlock meets the engine and the mixer.
// Host blocks larger than the prepared size, zero-length blocks, blocks before prepareToPlay and
// unexpected channel layouts; an offline bounce at a new host rate; the render mode the engine
// is given; and heap calls on the audio thread. Blocks are rendered the way JUCE's plugin
// wrappers render them, under the callback lock.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>

#include "Plugin/PluginProcessor.h"
#include "Core/VoiceManager.h"
#include "Core/SampleStreamingManager.h"
#include "AudioThreadAllocations.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <utility>
#include <vector>

using namespace flam;

namespace {

constexpr int kKick = 36;
constexpr int kSnare = 38;
constexpr double kHostRate = 48000.0;
constexpr int kPrepared = 256;
constexpr int kOversized = 4 * kPrepared + 100;  // four prepared-size sub-blocks and a short one
constexpr int kLoadTimeoutMs = 20000;
constexpr float kGarbage = 1000.0f;              // what a host's buffer holds before the block

struct ScratchDir
{
    juce::File root = juce::File::getSpecialLocation(juce::File::tempDirectory)
                          .getChildFile("flam-render-tests-" + juce::Uuid().toString());

    ScratchDir() { root.createDirectory(); }
    ~ScratchDir() { root.deleteRecursively(); }
};

KitLocations noLocations()
{
    return { [] { return juce::File(); }, [] { return juce::Array<juce::File>(); } };
}

// Writes <parent>/<dirName>/flamkit.yaml: two mics ("Close", "Room") and two pieces, kick (36)
// and snare (38), each with `layers` velocity layers that do not overlap (so no round-robin
// choice is ever random). Every layer is its own file of decaying noise at `kitRate`, `seconds`
// long and different on each mic, piece and layer, so audio landing on the wrong frame, channel
// or layer changes the output. Frame 0 is 0.5 on both mics: a hit is audible from its first frame.
juce::File writeRenderKit(const juce::File& parent, const juce::String& dirName, double kitRate,
                          double seconds, int layers = 1)
{
    const auto dir = parent.getChildFile(dirName);
    REQUIRE(dir.getChildFile("samples").createDirectory());

    const int frames = static_cast<int>(kitRate * seconds);
    juce::Random random(1234);
    juce::WavAudioFormat wav;

    juce::String yaml;
    yaml << "name: \"" << dirName << "\"\n"
         << "author: \"FLAM Tests\"\n"
         << "version: \"1.0.0\"\n\n"
         << "channels:\n"
         << "  - name: \"Close\"\n"
         << "  - name: \"Room\"\n\n"
         << "settings:\n"
         << "  masterGain: 1.0\n"
         << "  maxPolyphony: 16\n"
         << "  useRoundRobin: false\n"
         << "  defaultHumanization: 0.0\n\n"
         << "pieces:\n";

    for (const auto& [name, note] : { std::pair<juce::String, int>{ "kick", kKick },
                                      std::pair<juce::String, int>{ "snare", kSnare } })
    {
        yaml << "  - name: \"" << name << "\"\n"
             << "    midiNote: " << note << "\n"
             << "    articulations:\n"
             << "      - name: \"Hit\"\n"
             << "        chokeGroup: -1\n"
             << "        attackTime: 0.0\n"
             << "        holdTime: 0.0\n"
             << "        decayTime: 0.0\n"
             << "        sustainLevel: 1.0\n"
             << "        releaseTime: 0.005\n"
             << "        layers:\n";

        for (int layer = 0; layer < layers; ++layer)
        {
            juce::AudioBuffer<float> hit(2, frames);
            for (int ch = 0; ch < 2; ++ch)
            {
                auto* samples = hit.getWritePointer(ch);
                for (int i = 0; i < frames; ++i)
                    samples[i] = (random.nextFloat() * 2.0f - 1.0f) * 0.4f
                               * std::exp(-static_cast<float>(i) / static_cast<float>(kitRate * 0.15));
                samples[0] = 0.5f;
            }

            const auto fileName = "samples/" + name + "_" + juce::String(layer + 1) + ".wav";
            {
                std::unique_ptr<juce::FileOutputStream> stream(dir.getChildFile(fileName).createOutputStream());
                REQUIRE(stream != nullptr);
                std::unique_ptr<juce::AudioFormatWriter> writer(
                    wav.createWriterFor(stream.get(), kitRate, 2, 24, {}, 0));
                REQUIRE(writer != nullptr);
                stream.release();  // the writer owns it now
                REQUIRE(writer->writeFromAudioSampleBuffer(hit, 0, frames));
            }

            const double low = static_cast<double>(layer) / layers;
            const double high = static_cast<double>(layer + 1) / layers - 1.0e-4;
            yaml << "          - sampleFile: \"" << fileName << "\"\n"
                 << "            velocityMin: " << juce::String(layer == 0 ? 0.0 : low, 6) << "\n"
                 << "            velocityMax: " << juce::String(layer == layers - 1 ? 1.0 : high, 6) << "\n"
                 << "            gain: 1.0\n"
                 << "            roundRobinGroup: 0\n";
        }
    }

    const auto kitFile = dir.getChildFile("flamkit.yaml");
    REQUIRE(kitFile.replaceWithText(yaml));
    return kitFile;
}

void prepare(FlamAudioProcessor& p, double rate = kHostRate, int blockSize = kPrepared)
{
    p.setRateAndBufferSizeDetails(rate, blockSize);
    p.prepareToPlay(rate, blockSize);
}

void loadAndWait(FlamAudioProcessor& p, const juce::File& kitFile)
{
    p.loadKit(kitFile);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    REQUIRE(p.getKitSnapshot().status == KitStatus::Loaded);
    p.getEngine()->waitForKitLoaded();
}

struct Hit
{
    int frame;
    int note;
    int velocity;
};

struct Render
{
    juce::AudioBuffer<float> audio;
    long long heapCalls = 0;
};

// Plays `total` frames through processBlock in host blocks of `blockSizes` (repeated; a 0 is a
// zero-length block, which takes the hits due at its position). Each block's buffer starts out
// full of garbage. Returns every output channel, and the heap calls made inside processBlock.
Render play(FlamAudioProcessor& p, const std::vector<int>& blockSizes, int total,
            const std::vector<Hit>& hits, int numChannels = -1,
            std::chrono::duration<double, std::milli> pace = {})
{
    if (numChannels < 0)
        numChannels = p.getTotalNumOutputChannels();

    const int largest = *std::max_element(blockSizes.begin(), blockSizes.end());
    juce::AudioBuffer<float> io(numChannels, juce::jmax(1, largest));
    juce::MidiBuffer midi;
    midi.ensureSize(4096);

    Render result;
    result.audio.setSize(numChannels, total);
    result.audio.clear();

    const auto before = flamtest::audioThreadHeapCalls();
    auto next = std::chrono::steady_clock::now();
    size_t nextHit = 0;
    size_t nextSize = 0;

    for (int pos = 0; pos < total;)
    {
        const int n = juce::jmin(blockSizes[nextSize++ % blockSizes.size()], total - pos);

        midi.clear();
        while (nextHit < hits.size()
               && (hits[nextHit].frame < pos + n || (n == 0 && hits[nextHit].frame == pos)))
        {
            const auto& hit = hits[nextHit++];
            midi.addEvent(juce::MidiMessage::noteOn(1, hit.note, static_cast<juce::uint8>(hit.velocity)),
                          hit.frame - pos);
        }

        juce::AudioBuffer<float> block(io.getArrayOfWritePointers(), numChannels, n);
        for (int ch = 0; ch < numChannels; ++ch)
            juce::FloatVectorOperations::fill(block.getWritePointer(ch), kGarbage, n);

        if (pace.count() > 0.0)
        {
            std::this_thread::sleep_until(next);
            next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(pace);
        }

        {
            const juce::ScopedLock lock(p.getCallbackLock());
            const flamtest::AudioThreadScope audioThread;
            if (!p.isSuspended())
                p.processBlock(block, midi);
        }

        for (int ch = 0; ch < numChannels; ++ch)
            result.audio.copyFrom(ch, pos, block, ch, 0, n);
        pos += n;
    }

    result.heapCalls = flamtest::audioThreadHeapCalls() - before;
    return result;
}

float maxDifference(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b, int channels = -1)
{
    REQUIRE(a.getNumSamples() == b.getNumSamples());
    if (channels < 0)
    {
        REQUIRE(a.getNumChannels() == b.getNumChannels());
        channels = a.getNumChannels();
    }

    float worst = 0.0f;
    for (int ch = 0; ch < channels; ++ch)
        for (int i = 0; i < a.getNumSamples(); ++i)
            worst = std::max(worst, std::abs(a.getSample(ch, i) - b.getSample(ch, i)));
    return worst;
}

// Output channel of a bus in the default layout: 0-1 Main Mix, 1 + N = Bus N.
int busChannel(int bus) { return 1 + bus; }

const std::vector<Hit>& timelineHits()
{
    // Hits on the first and last frame of sub-blocks, inside them, and on host-block edges.
    static const std::vector<Hit> hits {
        { 0, kKick, 100 },    { 37, kSnare, 90 },   { 300, kKick, 60 },   { 511, kSnare, 120 },
        { 512, kKick, 30 },   { 1023, kSnare, 70 }, { 1123, kKick, 110 }, { 1124, kSnare, 50 },
        { 1500, kKick, 80 },  { 2250, kSnare, 127 }, { 3000, kKick, 15 }, { 3371, kSnare, 100 },
    };
    return hits;
}

constexpr int kTimelineFrames = 3 * kOversized;

void requireNoGarbage(const juce::AudioBuffer<float>& audio)
{
    for (int ch = 0; ch < audio.getNumChannels(); ++ch)
    {
        INFO("output channel " << ch);
        REQUIRE(audio.getMagnitude(ch, 0, audio.getNumSamples()) < 10.0f);
    }
}

void requireNoAudioThreadHeapCalls(const Render& r)
{
    // glibc interposing, or the sanitizer allocator's hooks: available in every Linux build,
    // Debug, Release and sanitizers alike.
    REQUIRE(flamtest::allocationCountingAvailable() == flamtest::allocationCountingExpected);
    if (!flamtest::allocationCountingAvailable())
        SKIP("heap-call counting is unavailable on this platform");

    INFO("heap calls inside processBlock: " << r.heapCalls);
    REQUIRE(r.heapCalls == 0);
}

} // namespace

// ---------------------------------------------------------------------------
// Block sizes and layouts

TEST_CASE("A host block larger than the prepared size renders like prepared-size blocks", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;

    const double kitRate = GENERATE(48000.0, 44100.0);
    const bool offline = GENERATE(false, true);
    // Real time: hits shorter than their preload, so nothing depends on disk timing. Offline: hits
    // that stream, which the engine waits for.
    const auto kit = writeRenderKit(scratch.root, "kit", kitRate, offline ? 1.0 : 0.05);
    CAPTURE(kitRate, offline);

    auto render = [&](const std::vector<int>& blockSizes) {
        FlamAudioProcessor p;
        p.setKitLocations(noLocations());
        prepare(p);
        loadAndWait(p, kit);
        p.getMixer()->setChannelOutput(1, Mixer::OutputDestination::Bus2);  // Room on its own bus
        p.setNonRealtime(offline);
        return play(p, blockSizes, kTimelineFrames, timelineHits()).audio;
    };

    const auto oversized = render({ kOversized });
    const auto prepared = render({ kPrepared, kPrepared, kPrepared, kPrepared, kOversized - 4 * kPrepared });

    requireNoGarbage(oversized);
    CHECK(maxDifference(oversized, prepared) == 0.0f);

    // Audio past the prepared size is rendered, on the Main Mix and on the bus.
    CHECK(oversized.getMagnitude(0, 600, 400) > 0.01f);
    CHECK(oversized.getMagnitude(busChannel(2), 600, 400) > 0.01f);
    CHECK(oversized.getMagnitude(busChannel(1), 0, kTimelineFrames) == 0.0f);  // Close stays on the mix
}

TEST_CASE("Zero-length blocks render nothing and keep their notes", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto kit = writeRenderKit(scratch.root, "kit", kHostRate, 0.05);

    auto render = [&](const std::vector<int>& blockSizes) {
        FlamAudioProcessor p;
        p.setKitLocations(noLocations());
        prepare(p);
        loadAndWait(p, kit);
        return play(p, blockSizes, 8 * kPrepared,
                    { { 0, kKick, 100 }, { kPrepared, kSnare, 100 }, { 3 * kPrepared, kKick, 50 } }).audio;
    };

    // A zero-length block before every block: the hits on block starts arrive in it instead.
    const auto withEmptyBlocks = render({ 0, kPrepared });
    const auto plain = render({ kPrepared });

    requireNoGarbage(withEmptyBlocks);
    CHECK(maxDifference(withEmptyBlocks, plain) == 0.0f);
    CHECK(plain.getMagnitude(0, kPrepared, kPrepared) > 0.01f);
}

TEST_CASE("Blocks before prepareToPlay render silence", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto kit = writeRenderKit(scratch.root, "kit", kHostRate, 0.05);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());

    // Nothing prepared, no kit.
    auto silent = play(p, { 512 }, 1024, { { 0, kKick, 100 } });
    CHECK(silent.audio.getMagnitude(0, silent.audio.getNumSamples()) == 0.0f);

    // A kit loaded before the host prepared: still silence, and no out-of-bounds access.
    p.loadKit(kit);
    REQUIRE(p.waitForKitLoad(kLoadTimeoutMs));
    p.getEngine()->waitForKitLoaded();
    silent = play(p, { 512, 2048 }, 4096, { { 0, kKick, 100 }, { 1000, kSnare, 100 } });
    CHECK(silent.audio.getMagnitude(0, silent.audio.getNumSamples()) == 0.0f);

    // Once prepared, it plays.
    prepare(p);
    p.getEngine()->waitForKitLoaded();
    const auto played = play(p, { kPrepared }, 1024, { { 0, kKick, 100 } });
    CHECK(played.audio.getMagnitude(0, 0, kPrepared) > 0.01f);
}

TEST_CASE("Buffers with fewer or more channels than the layout get the mix safely", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto kit = writeRenderKit(scratch.root, "kit", kHostRate, 0.05);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());
    prepare(p);
    loadAndWait(p, kit);
    p.getMixer()->setChannelOutput(1, Mixer::OutputDestination::Bus2);

    // Each render starts from silence: the hits of the one before have ended.
    const std::vector<Hit> hits { { 0, kKick, 100 }, { 700, kSnare, 100 } };
    const int frames = 4 * kPrepared;
    auto render = [&](int channels) {
        play(p, { kPrepared }, 8192, {});
        return play(p, { kOversized }, frames, hits, channels).audio;
    };

    const int layoutChannels = p.getTotalNumOutputChannels();
    REQUIRE(layoutChannels == 18);

    // The reference: the buffer the layout asks for.
    const auto full = render(layoutChannels);
    REQUIRE(full.getMagnitude(busChannel(2), 0, frames) > 0.01f);

    for (const int channels : { 0, 1, 2, 3, 4, 24 })
    {
        CAPTURE(channels);
        const auto r = render(channels);
        requireNoGarbage(r);
        CHECK(maxDifference(r, full, juce::jmin(channels, layoutChannels)) == 0.0f);
        for (int ch = layoutChannels; ch < channels; ++ch)
            CHECK(r.getMagnitude(ch, 0, frames) == 0.0f);  // channels no bus owns stay silent
    }

    // A layout with Buses 3-16 disabled: Bus 2 is output channel 3, and nothing else is written.
    auto layout = p.getBusesLayout();
    for (int bus = 3; bus <= 16; ++bus)
        layout.getChannelSet(false, bus) = juce::AudioChannelSet::disabled();
    p.releaseResources();
    REQUIRE(p.setBusesLayout(layout));
    prepare(p);
    REQUIRE(p.getTotalNumOutputChannels() == 4);

    const auto narrow = render(4);
    requireNoGarbage(narrow);
    CHECK(maxDifference(narrow, full, 4) == 0.0f);
}

// ---------------------------------------------------------------------------
// Offline bounce at a new host rate

TEST_CASE("An offline bounce at a new host rate plays its first notes", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    // Many layers, so rebuilding the preloads at the new rate takes a while.
    const auto kit = writeRenderKit(scratch.root, "kit", 48000.0, 0.5, 32);
    const std::vector<Hit> hits { { 0, kKick, 100 }, { 0, kSnare, 64 }, { 900, kKick, 20 } };
    constexpr int frames = 8 * 512;

    // Loaded for a 44.1 kHz session, then bounced at 96 kHz: the host prepares at the new rate
    // and renders straight away, while the engine rebuilds every preload for 96 kHz.
    auto bounce = [&](bool waitForEngine, bool& rebuilding) {
        FlamAudioProcessor p;
        p.setKitLocations(noLocations());
        prepare(p, 44100.0, 512);
        loadAndWait(p, kit);

        p.setNonRealtime(true);
        prepare(p, 96000.0, 512);
        rebuilding = !p.getEngine()->isKitLoaded();
        if (waitForEngine)
            p.getEngine()->waitForKitLoaded();

        auto r = play(p, { 512 }, frames, hits).audio;
        CHECK(p.getKitSnapshot().warning.isEmpty());
        return r;
    };

    bool rebuilding = false, unused = false;
    const auto immediate = bounce(false, rebuilding);
    const auto afterWaiting = bounce(true, unused);

    if (!rebuilding)
        WARN("the engine had finished rebuilding before the first block; the wait was not exercised");

    // The hits sound from sample 0 (a dropped note would leave it exactly 0; the converter's
    // first output frame is quieter than the source's), and the bounce is the one made after
    // waiting, frame for frame.
    requireNoGarbage(immediate);
    CHECK(std::abs(immediate.getSample(0, 0)) > 1.0e-4f);
    CHECK(immediate.getMagnitude(0, 0, 64) > 0.05f);
    CHECK(maxDifference(immediate, afterWaiting) == 0.0f);
}

TEST_CASE("An offline block gives up on a rate rebuild that outlasts the wait, once", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto kit = writeRenderKit(scratch.root, "kit", 48000.0, 0.5, 32);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());
    prepare(p, 44100.0, 512);
    loadAndWait(p, kit);

    // A wait too short for any rebuild.
    p.setOfflineKitWaitTimeout(0);
    p.setNonRealtime(true);
    prepare(p, 96000.0, 512);
    if (p.getEngine()->isKitLoaded())
    {
        WARN("the engine had finished rebuilding before the first block; nothing to give up on");
        return;
    }

    play(p, { 512 }, 512, { { 0, kKick, 100 } });
    CHECK(p.getKitSnapshot().warning.contains("without the kit"));
    CHECK(p.getKitSnapshot().status == KitStatus::Loaded);  // the session kit itself is loaded

    // Past the plugin's deadline the engine does not wait either (the plugin turned its own wait
    // off): the block returned while the engine was still rebuilding, which takes far longer
    // than rendering one block.
    CHECK(p.getEngine()->getNonRealtimeKitWaitMs() == 0);
    CHECK_FALSE(p.getEngine()->isKitLoaded());

    // Later blocks of the same prepareToPlay do not wait again, however long the wait now is:
    // the block returns while the engine is still rebuilding.
    p.setOfflineKitWaitTimeout(kLoadTimeoutMs);
    if (p.getEngine()->isKitLoaded())
        WARN("the engine finished rebuilding before the second block; not checked");
    else
    {
        play(p, { 512 }, 512, {});
        CHECK_FALSE(p.getEngine()->isKitLoaded());
    }

    // The next prepareToPlay is a new rebuild, waited for again (and now in time).
    p.getEngine()->waitForKitLoaded();
    prepare(p, 44100.0, 512);
    const auto r = play(p, { 512 }, 512, { { 0, kKick, 100 } }).audio;
    CHECK(std::abs(r.getSample(0, 0)) > 0.01f);
}

TEST_CASE("An offline render whose streamed samples do not arrive in time carries a warning", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    // Hits longer than their preload, so they stream from disk.
    const auto kit = writeRenderKit(scratch.root, "kit", kHostRate, 1.0);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());
    prepare(p);
    loadAndWait(p, kit);
    auto& streaming = p.getEngine()->getVoiceManager()->getStreamingManager();
    const auto serialBefore = p.getKitWarningSerial();

    // A render that keeps up has no warning.
    p.setNonRealtime(true);
    play(p, { kPrepared }, static_cast<int>(kHostRate * 0.5), { { 0, kKick, 100 } });
    CHECK(p.getKitSnapshot().warning.isEmpty());
    CHECK(p.getKitWarningSerial() == serialBefore);

    // Storage that stalls past the engine's (shortened) wait: the hit's tail plays as silence.
    streaming.setNonRealtimeTimeoutMs(50);
    streaming.setWorkersPaused(true);
    play(p, { kPrepared }, static_cast<int>(kHostRate * 0.5), { { 0, kSnare, 100 } });
    streaming.setWorkersPaused(false);
    streaming.setNonRealtimeTimeoutMs(SampleStreamingManager::NON_REALTIME_TIMEOUT_MS);

    REQUIRE(p.getEngine()->getStreamWaitTimeoutCount() > 0);
    CHECK(p.getKitWarningSerial() != serialBefore);  // what the editor polls
    const auto warning = p.getKitSnapshot().warning;
    CHECK(warning.contains("has gaps"));
    CHECK(warning.contains("did not arrive from disk in time"));
    CHECK(p.getKitSnapshot().status == KitStatus::Loaded);

    // Kept until the next load, which starts without it.
    CHECK(p.getKitSnapshot().warning == warning);
    loadAndWait(p, kit);
    CHECK(p.getKitSnapshot().warning.isEmpty());
}

// ---------------------------------------------------------------------------
// Render mode

TEST_CASE("The engine renders non-realtime only when the block renders offline", "[plugin][render]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;
    const auto kit = writeRenderKit(scratch.root, "kit", kHostRate, 0.05);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());
    prepare(p);
    loadAndWait(p, kit);
    auto* engine = p.getEngine();

    p.setNonRealtime(true);
    play(p, { kPrepared }, kPrepared, {});
    CHECK(engine->isNonRealtime());
    CHECK(engine->getVoiceManager()->isNonRealtime());

    // The host left the flag set after a bounce and plays in real time: once the blocks show
    // real-time pace, the engine no longer waits for disk data either.
    const std::chrono::duration<double, std::milli> blockDuration(1000.0 * kPrepared / kHostRate);
    play(p, { kPrepared }, static_cast<int>(kHostRate * 1.3), {}, -1, blockDuration);
    CHECK_FALSE(engine->isNonRealtime());
    CHECK_FALSE(engine->getVoiceManager()->isNonRealtime());

    // An oversized real-time block keeps that verdict for all of its sub-blocks.
    play(p, { kOversized }, kOversized, { { 0, kKick, 100 } });
    CHECK_FALSE(engine->isNonRealtime());

    // A new bounce is trusted again, from its first block.
    p.setNonRealtime(true);
    play(p, { kOversized }, kOversized, {});
    CHECK(engine->isNonRealtime());

    p.setNonRealtime(false);
    play(p, { kPrepared }, kPrepared, {});
    CHECK_FALSE(engine->isNonRealtime());
}

// ---------------------------------------------------------------------------
// Heap calls on the audio thread

TEST_CASE("processBlock makes no heap calls in real time", "[plugin][render][alloc]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScratchDir scratch;

    enum class Effects { none, chain, masterEQ };
    const double kitRate = GENERATE(48000.0, 44100.0);
    const int blockSize = GENERATE(kPrepared, kOversized);
    const auto effects = GENERATE(Effects::none, Effects::chain, Effects::masterEQ);
    CAPTURE(kitRate, blockSize, static_cast<int>(effects));

    // Hits longer than their preload, so voices stream (and convert, at 44.1 kHz).
    const auto kit = writeRenderKit(scratch.root, "kit", kitRate, 1.0, 4);

    FlamAudioProcessor p;
    p.setKitLocations(noLocations());
    prepare(p);
    loadAndWait(p, kit);
    p.setNonRealtime(false);

    auto set = [&p](const char* id, float value) {
        auto* param = p.getValueTreeState().getParameter(id);
        REQUIRE(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    };

    if (effects == Effects::masterEQ)
    {
        // The APVTS parameters drive it, through updateEngineParameters() every block: the band
        // changes reach the EQ on the audio thread.
        set("eq_enabled", 1.0f);
        set("eq_1khz", 4.0f);
        set("eq_62hz", -3.0f);

        // The first block after the change computes the coefficients.
        requireNoAudioThreadHeapCalls(play(p, { blockSize }, blockSize, {}));
    }

    if (effects == Effects::chain)
    {
        // Every other processor, with settings that make each one work.
        set("comp_enabled", 1.0f);
        set("comp_threshold", -30.0f);

        auto& mixer = *p.getMixer();
        mixer.setMasterSaturationEnabled(true);
        mixer.setMasterSaturationAmount(0.4f);
        mixer.setMasterLimiterEnabled(true);
        for (int ch = 0; ch < mixer.getNumChannels(); ++ch)
        {
            mixer.setChannelEQEnabled(ch, true);
            mixer.setChannelEQBandGain(ch, 5, 3.0f);
            mixer.setChannelSaturationEnabled(ch, true);
            mixer.setChannelCompressorEnabled(ch, true);
            mixer.setChannelCompressorThreshold(ch, -24.0f);
        }

        // The first block after the channel EQ settings changed (set from this thread, as the
        // editor does) computes their coefficients.
        requireNoAudioThreadHeapCalls(play(p, { blockSize }, blockSize, {}));
    }

    // A hit every ~20 ms, both pieces, every velocity layer: starts, retriggers, streams.
    std::vector<Hit> hits;
    for (int i = 0; i < 70; ++i)
        hits.push_back({ i * 977, i % 2 == 0 ? kKick : kSnare, 10 + (i * 37) % 117 });

    const auto r = play(p, { blockSize }, static_cast<int>(kHostRate * 1.5), hits);
    requireNoGarbage(r.audio);
    CHECK(r.audio.getMagnitude(0, 0, r.audio.getNumSamples()) > 0.01f);
    requireNoAudioThreadHeapCalls(r);

    // Bands changed again mid-render, while voices sound: the master's through its parameters
    // (on the audio thread), a channel's directly.
    if (effects != Effects::none)
    {
        set("eq_1khz", -6.0f);
        set("eq_16khz", 5.0f);
        p.getMixer()->setChannelEQBandGain(0, 2, -4.0f);
        const auto changed = play(p, { blockSize }, 4 * blockSize, { { 0, kKick, 90 }, { blockSize, kSnare, 70 } });
        requireNoGarbage(changed.audio);
        requireNoAudioThreadHeapCalls(changed);
    }
}
