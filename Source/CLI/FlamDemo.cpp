// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

/**
 * flam-demo — audition and test a FlamKit drum kit with generated performances.
 *
 *   flam-demo --kit <flamkit.yaml | kit folder>            play the full demo live
 *   flam-demo --kit <kit> --scene grooves,tempo            play selected scenes
 *   flam-demo --kit <kit> -o demo.wav                      render offline to WAV
 *   flam-demo --kit <kit> --check                          lint + per-piece level probe
 *   flam-demo --kit <kit> --list                           show role map and scenes
 *
 * Patterns are written against drum roles and mapped onto whatever the kit provides
 * (see Source/Demo/KitDemo.h), so one command works for any kit.
 *
 * Live playback runs the engine exactly as the plugin does (100 ms preload + disk
 * streaming); offline render and --check load full samples, like flam-render.
 */

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include "Core/FlamEngine.h"
#include "Core/Mixer.h"
#include "Core/VoiceManager.h"
#include "Demo/KitDemo.h"
#include "Formats/FlamKitLoader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <vector>

namespace {

namespace demo = flam::demo;

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

struct Config
{
    juce::String kitPath;
    juce::String outputPath;
    juce::String exportSeqPath;
    juce::StringArray scenes;
    double   bpm        { 110.0 };
    double   sampleRate { 0.0 };    // 0 = 48000 offline, the device's own rate live
    int      blockSize  { 0 };      // 0 = 64 offline, the device's own buffer live
    double   gainDb     { 0.0 };
    double   humanize   { 0.0 };
    uint64_t seed       { 1 };
    bool     stress     { false };
    bool     list       { false };
    bool     check      { false };
};

void printUsage()
{
    std::cerr
        << "Usage: flam-demo --kit <flamkit.yaml | kit folder> [options]\n\n"
        << "Modes (default: play live through the default audio device)\n"
        << "  -o, --output <wav>   render offline to a stereo WAV instead of playing\n"
        << "  --check              lint the kit and probe every piece's level; exit 1 on errors\n"
        << "  --list               print the kit's role map and scene list, then exit\n"
        << "  --export-seq <json>  write the sequence as flam-render JSON (no playback unless -o)\n\n"
        << "Selection\n"
        << "  --scene <ids>        comma-separated scene ids (default: all except stress)\n"
        << "  --stress             append the stress scene\n"
        << "  --bpm <n>            base tempo for the accents and grooves scenes (default: 110)\n\n"
        << "Engine\n"
        << "  --sr <hz>            sample rate (default: 48000 offline, device default live)\n"
        << "  --block <n>          block size (default: 64 offline, device default live)\n"
        << "  --gain <dB>          master volume, -96..+6 (default: 0)\n"
        << "  --humanize <0..1>    engine velocity humanization (default: 0)\n"
        << "  --seed <n>           round-robin RNG seed (default: 1)\n\n"
        << "Scenes\n";

    for (const auto& scene : demo::sceneCatalog())
        std::cerr << "  " << std::left << std::setw(12) << scene.id << scene.summary << "\n";
}

bool parseArgs(int argc, char* argv[], Config& cfg, bool& helpRequested)
{
    for (int i = 1; i < argc; ++i)
    {
        const juce::String arg(argv[i]);
        const bool hasNext = i + 1 < argc;

        if (arg == "--kit" && hasNext)                             cfg.kitPath       = argv[++i];
        else if ((arg == "-o" || arg == "--output") && hasNext)    cfg.outputPath    = argv[++i];
        else if (arg == "--export-seq" && hasNext)                 cfg.exportSeqPath = argv[++i];
        else if (arg == "--scene" && hasNext)                      cfg.scenes.addTokens(argv[++i], ",", "");
        else if (arg == "--bpm" && hasNext)                        cfg.bpm        = std::atof(argv[++i]);
        else if (arg == "--sr" && hasNext)                         cfg.sampleRate = std::atof(argv[++i]);
        else if (arg == "--block" && hasNext)                      cfg.blockSize  = std::atoi(argv[++i]);
        else if (arg == "--gain" && hasNext)                       cfg.gainDb     = std::atof(argv[++i]);
        else if (arg == "--humanize" && hasNext)                   cfg.humanize   = std::atof(argv[++i]);
        else if (arg == "--seed" && hasNext)                       cfg.seed       = std::strtoull(argv[++i], nullptr, 10);
        else if (arg == "--stress")                                cfg.stress     = true;
        else if (arg == "--list")                                  cfg.list       = true;
        else if (arg == "--check")                                 cfg.check      = true;
        else if (arg == "--help" || arg == "-h")                   { helpRequested = true; return false; }
        else if (! arg.startsWith("-") && cfg.kitPath.isEmpty())   cfg.kitPath    = arg;
        else { std::cerr << "Unknown or incomplete argument: " << arg << "\n\n"; return false; }
    }

    if (cfg.kitPath.isEmpty())                 { std::cerr << "Error: --kit is required\n\n"; return false; }
    if (cfg.bpm < 30.0 || cfg.bpm > 300.0)     { std::cerr << "Error: --bpm must be 30-300\n\n"; return false; }
    if (cfg.sampleRate < 0.0)                  { std::cerr << "Error: --sr must be > 0\n\n"; return false; }
    if (cfg.blockSize < 0)                     { std::cerr << "Error: --block must be > 0\n\n"; return false; }

    // Resolve the scene list: "all" or nothing means the default set.
    cfg.scenes.trim();
    cfg.scenes.removeEmptyStrings();
    juce::StringArray resolved;
    for (const auto& id : cfg.scenes)
    {
        const auto& catalog = demo::sceneCatalog();
        if (id == "all")
        {
            for (const auto& scene : catalog)
                if (scene.inDefaultSet)
                    resolved.addIfNotAlreadyThere(scene.id);
        }
        else if (std::any_of(catalog.begin(), catalog.end(), [&](const auto& scene) { return id == scene.id; }))
        {
            resolved.add(id);
        }
        else
        {
            std::cerr << "Error: unknown scene '" << id << "'\n\n";
            return false;
        }
    }
    if (resolved.isEmpty())
        for (const auto& scene : demo::sceneCatalog())
            if (scene.inDefaultSet)
                resolved.add(scene.id);
    if (cfg.stress)
        resolved.addIfNotAlreadyThere("stress");
    cfg.scenes = resolved;
    return true;
}

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

juce::String clockTime(double ms)
{
    const int seconds = static_cast<int>(ms / 1000.0);
    return juce::String(seconds / 60) + ":" + juce::String(seconds % 60).paddedLeft('0', 2);
}

juce::String decibels(float linear)
{
    if (linear <= 1.0e-5f)
        return "-inf";
    return juce::String(juce::Decibels::gainToDecibels(linear), 1);
}

// ---------------------------------------------------------------------------
// EngineRig — FlamEngine + Mixer wired the way PluginProcessor wires them
// ---------------------------------------------------------------------------

class EngineRig
{
public:
    void prepare(const juce::File& kitFile, const flam::DrumKit& kit, const Config& cfg,
                 double sampleRate, int maxBlockSize, bool offline)
    {
        maxBlock = maxBlockSize;

        engine.setOfflineMode(offline);   // offline: whole samples in RAM, no streaming thread races
        engine.seedRNG(cfg.seed);
        engine.setHumanizationAmount(static_cast<float>(cfg.humanize));
        engine.prepareToPlay(sampleRate, maxBlock);

        std::cout << "Loading samples (" << (offline ? "full, offline" : "100 ms preload + streaming") << ") ..." << std::flush;
        const auto loadStart = juce::Time::getMillisecondCounterHiRes();
        engine.loadKit(kitFile);
        engine.waitForKitLoaded();
        std::cout << " " << juce::String((juce::Time::getMillisecondCounterHiRes() - loadStart) / 1000.0, 2) << " s\n";

        const int numChannels = engine.getRequiredChannelCount();
        std::vector<juce::String> channelNames;
        for (int i = 0; i < numChannels; ++i)
            channelNames.push_back(i < static_cast<int>(kit.channelNames.size())
                                       ? kit.channelNames[static_cast<size_t>(i)]
                                       : "Channel " + juce::String(i + 1));

        mixer.setNumChannels(numChannels, channelNames);
        mixer.prepareToPlay(sampleRate, maxBlock);
        mixer.setMasterVolume(static_cast<float>(cfg.gainDb));

        // Channels 0-1 = Main Mix stereo, 2+ = per-mic buses (unused here).
        mixerOut.setSize(2 + numChannels, maxBlock);
        engineOut.setSize(2, maxBlock);
    }

    /** Renders up to maxBlockSize samples of Main Mix. Audio-thread safe: no allocation. */
    void process(juce::MidiBuffer& midi, int numSamples)
    {
        jassert(numSamples <= maxBlock);

        // A non-owning view over preallocated memory, so shorter blocks never reallocate.
        float* channels[2] = { engineOut.getWritePointer(0), engineOut.getWritePointer(1) };
        juce::AudioBuffer<float> view(channels, 2, numSamples);
        engine.processBlock(view, midi);

        mixerOut.setSize(mixerOut.getNumChannels(), numSamples, false, false, true);
        mixer.process(engine.getMultiChannelBuffer(), mixerOut, numSamples);
    }

    const float* left() const   { return mixerOut.getReadPointer(0); }
    const float* right() const  { return mixerOut.getReadPointer(1); }
    float peak(int numSamples) const
    {
        return juce::jmax(mixerOut.getMagnitude(0, 0, numSamples), mixerOut.getMagnitude(1, 0, numSamples));
    }

    int activeVoices() const    { return engine.getVoiceManager()->getActiveVoiceCount(); }
    int maxBlockSize() const    { return maxBlock; }
    void release()              { engine.releaseResources(); }

private:
    flam::FlamEngine engine;
    flam::Mixer mixer;
    juce::AudioBuffer<float> engineOut, mixerOut;
    int maxBlock{0};
};

// ---------------------------------------------------------------------------
// Transport — feeds the sequence to the rig and gathers per-scene statistics
// ---------------------------------------------------------------------------

struct SceneStats
{
    juce::int64 blocks{0};
    double loadSum{0.0};    // block render time / block duration
    double loadMax{0.0};
    float  peak{0.0f};
    int    peakVoices{0};
};

class Transport
{
public:
    Transport(EngineRig& rigIn, const demo::Sequence& sequence, double sampleRateIn)
        : rig(rigIn), sampleRate(sampleRateIn), stats(juce::jmax(size_t{1}, sequence.scenes.size()))
    {
        auto toSamples = [this](double ms) { return static_cast<juce::int64>(ms * sampleRate / 1000.0 + 0.5); };

        events.reserve(sequence.events.size());
        for (const auto& event : sequence.events)
            events.push_back({ toSamples(event.timeMs), event.note, event.velocity });

        for (const auto& scene : sequence.scenes)
            sceneEnds.push_back(toSamples(scene.endMs));

        total = toSamples(sequence.lengthMs);
        midi.ensureSize(8192);
    }

    /** Renders the next numSamples (<= rig.maxBlockSize()). Called from the audio thread
     *  in live mode, so everything here is allocation- and lock-free. */
    void render(int numSamples)
    {
        const auto start = position.load(std::memory_order_relaxed);

        midi.clear();
        while (nextEvent < events.size() && events[nextEvent].pos < start + numSamples)
        {
            const auto& event = events[nextEvent++];
            midi.addEvent(juce::MidiMessage::noteOn(1, event.note, static_cast<juce::uint8>(event.velocity)),
                          juce::jlimit(0, numSamples - 1, static_cast<int>(event.pos - start)));
        }

        while (sceneIndex + 1 < sceneEnds.size() && start >= sceneEnds[sceneIndex])
            ++sceneIndex;

        const auto ticks = juce::Time::getHighResolutionTicks();
        rig.process(midi, numSamples);
        const double renderSeconds = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - ticks);
        const double load = renderSeconds / (numSamples / sampleRate);

        auto& scene = stats[sceneIndex];
        ++scene.blocks;
        scene.loadSum   += load;
        scene.loadMax    = juce::jmax(scene.loadMax, load);
        scene.peak       = juce::jmax(scene.peak, rig.peak(numSamples));
        scene.peakVoices = juce::jmax(scene.peakVoices, rig.activeVoices());

        position.store(start + numSamples, std::memory_order_relaxed);
    }

    juce::int64 totalSamples() const  { return total; }
    juce::int64 positionSamples() const { return position.load(std::memory_order_relaxed); }
    double positionMs() const         { return static_cast<double>(positionSamples()) * 1000.0 / sampleRate; }
    bool finished() const             { return positionSamples() >= total; }

    /** Only valid once rendering has stopped. */
    const std::vector<SceneStats>& sceneStats() const { return stats; }

private:
    struct SampleEvent { juce::int64 pos; int note; int velocity; };

    EngineRig& rig;
    const double sampleRate;
    std::vector<SampleEvent> events;
    std::vector<juce::int64> sceneEnds;
    std::vector<SceneStats> stats;
    juce::MidiBuffer midi;
    juce::int64 total{0};
    size_t nextEvent{0};
    size_t sceneIndex{0};
    std::atomic<juce::int64> position{0};
};

/** Prints scene headers and cues as playback reaches them. */
class Narrator
{
public:
    explicit Narrator(const demo::Sequence& sequenceIn) : sequence(sequenceIn) {}

    void advanceTo(double ms)
    {
        for (;;)
        {
            const bool sceneDue = nextScene < sequence.scenes.size() && sequence.scenes[nextScene].startMs <= ms;
            const bool cueDue   = nextCue < sequence.cues.size() && sequence.cues[nextCue].timeMs <= ms;

            if (sceneDue && (! cueDue || sequence.scenes[nextScene].startMs <= sequence.cues[nextCue].timeMs))
            {
                const auto& scene = sequence.scenes[nextScene++];
                std::cout << "\n[" << nextScene << "/" << sequence.scenes.size() << "] "
                          << clockTime(scene.startMs) << "  " << scene.title << "\n";
            }
            else if (cueDue)
            {
                const auto& cue = sequence.cues[nextCue++];
                std::cout << "      " << clockTime(cue.timeMs) << "  " << cue.text << "\n";
            }
            else
            {
                break;
            }
        }
        std::cout << std::flush;
    }

private:
    const demo::Sequence& sequence;
    size_t nextScene{0}, nextCue{0};
};

void printStats(const demo::Sequence& sequence, const std::vector<SceneStats>& stats, int maxPolyphony)
{
    std::cout << "\n" << std::left << std::setw(12) << "Scene" << std::right
              << std::setw(8) << "Length" << std::setw(11) << "Peak dBFS" << std::setw(8) << "Voices"
              << std::setw(10) << "Avg load" << std::setw(10) << "Max load" << "\n";

    bool clipped = false;
    for (size_t i = 0; i < sequence.scenes.size() && i < stats.size(); ++i)
    {
        const auto& scene = sequence.scenes[i];
        const auto& s = stats[i];
        const double avgLoad = s.blocks > 0 ? s.loadSum / static_cast<double>(s.blocks) : 0.0;
        clipped = clipped || s.peak > 1.0f;

        std::cout << std::left << std::setw(12) << scene.id << std::right
                  << std::setw(8) << clockTime(scene.endMs - scene.startMs)
                  << std::setw(11) << (decibels(s.peak) + (s.peak > 1.0f ? "!" : ""))
                  << std::setw(8) << s.peakVoices
                  << std::setw(9) << juce::String(avgLoad * 100.0, 1) << "%"
                  << std::setw(9) << juce::String(s.loadMax * 100.0, 1) << "%\n";
    }

    std::cout << "\nVoices = peak simultaneous voices (kit polyphony limit: " << maxPolyphony << ").\n"
              << "Load   = time to render a block / the block's duration; 100% means a dropout.\n";
   #if JUCE_DEBUG
    std::cout << "Note: this is a Debug build, so loads are several times higher than Release.\n";
   #endif
    if (clipped)
    {
        float worst = 0.0f;
        for (const auto& s : stats)
            worst = juce::jmax(worst, s.peak);
        std::cout << "Warning: scenes marked '!' peak above 0 dBFS - the Main Mix clips. Try --gain -"
                  << static_cast<int>(std::ceil(juce::Decibels::gainToDecibels(worst))) << ".\n";
    }
}

// ---------------------------------------------------------------------------
// Modes
// ---------------------------------------------------------------------------

void printKitSummary(const flam::DrumKit& kit, const juce::File& kitFile)
{
    std::cout << "Kit: " << kit.name;
    if (kit.author.isNotEmpty())
        std::cout << "  (" << kit.author.upToFirstOccurrenceOf(";", false, false) << ")";
    std::cout << "\n     " << kitFile.getFullPathName() << "\n     "
              << kit.getDrumPieceCount() << " pieces, " << kit.getTotalSampleCount() << " samples, "
              << (kit.channelNames.empty() ? juce::String("unnamed") : juce::String(static_cast<int>(kit.channelNames.size())))
              << " channels\n";
}

int printLint(const flam::DrumKit& kit)
{
    using Severity = demo::LintIssue::Severity;
    const auto issues = demo::lintKit(kit);
    int errors = 0;

    for (const auto& issue : issues)
    {
        const char* label = issue.severity == Severity::Error ? "ERROR" : issue.severity == Severity::Warning ? "WARN " : "info ";
        std::cout << "  " << label << "  " << issue.message << "\n";
        errors += issue.severity == Severity::Error ? 1 : 0;
    }
    if (issues.empty())
        std::cout << "  no issues found in the kit definition\n";
    return errors;
}

void runList(const flam::DrumKit& kit, const demo::Sequence& sequence)
{
    const demo::RoleMap roles(kit);

    std::cout << "\n" << std::left << std::setw(12) << "Role" << std::setw(30) << "Piece" << std::right
              << std::setw(5) << "Note" << std::setw(8) << "Layers" << std::setw(5) << "RR" << std::setw(7) << "Choke" << "\n";
    for (const auto& piece : roles.all())
        std::cout << std::left << std::setw(12) << demo::roleName(piece.role)
                  << std::setw(30) << piece.name.substring(0, 29) << std::right
                  << std::setw(5) << piece.midiNote
                  << std::setw(8) << piece.layerVelocities.size()
                  << std::setw(5) << piece.maxRoundRobins()
                  << std::setw(7) << (piece.chokeGroup >= 0 ? juce::String(piece.chokeGroup) : juce::String("-")) << "\n";

    std::cout << "\nKit definition checks:\n";
    printLint(kit);

    std::cout << "\nSelected scenes (" << clockTime(sequence.lengthMs) << " total, "
              << sequence.events.size() << " hits):\n";
    for (const auto& scene : sequence.scenes)
        std::cout << "  " << std::left << std::setw(12) << scene.id << std::right << std::setw(6)
                  << clockTime(scene.endMs - scene.startMs) << "  " << scene.title << "\n";
}

bool exportSequence(const demo::Sequence& sequence, const juce::String& path)
{
    juce::String json = "[\n";
    for (size_t i = 0; i < sequence.events.size(); ++i)
    {
        const auto& event = sequence.events[i];
        json << "  {\"time_ms\": " << juce::String(event.timeMs, 3) << ", \"note\": " << event.note
             << ", \"velocity\": " << event.velocity << "}" << (i + 1 < sequence.events.size() ? ",\n" : "\n");
    }
    json << "]\n";

    if (! juce::File::getCurrentWorkingDirectory().getChildFile(path).replaceWithText(json))
    {
        std::cerr << "Error: cannot write sequence file: " << path << "\n";
        return false;
    }
    std::cout << "Wrote " << sequence.events.size() << " events to " << path << "\n";
    return true;
}

/** Hits every piece on its own, from silence, and reports what comes out. */
int runCheck(const Config& cfg, const juce::File& kitFile, const flam::DrumKit& kit)
{
    std::cout << "\nKit definition checks:\n";
    int errors = printLint(kit);

    const double sampleRate = cfg.sampleRate > 0.0 ? cfg.sampleRate : 48000.0;
    const int blockSize = cfg.blockSize > 0 ? cfg.blockSize : 256;
    constexpr double maxTailSeconds = 12.0;
    const std::array<int, 3> velocities { 30, 80, 127 };

    std::cout << "\n";
    EngineRig rig;
    rig.prepare(kitFile, kit, cfg, sampleRate, blockSize, true);

    juce::MidiBuffer midi;
    const demo::RoleMap roles(kit);

    std::cout << "\nLevel probe (each piece struck alone, peak of the Main Mix):\n"
              << std::left << std::setw(30) << "Piece" << std::right << std::setw(5) << "Note";
    for (const int velocity : velocities)
        std::cout << std::setw(9) << ("v" + juce::String(velocity) + " dB");
    std::cout << std::setw(9) << "Tail s" << "\n";

    for (const auto& piece : roles.all())
    {
        std::array<float, 3> peaks{};
        double tailSeconds = 0.0;

        for (size_t i = 0; i < velocities.size(); ++i)
        {
            midi.clear();
            midi.addEvent(juce::MidiMessage::noteOn(1, piece.midiNote, static_cast<juce::uint8>(velocities[i])), 0);

            // Render until the voice has rung out, so the next strike starts from silence.
            juce::int64 rendered = 0;
            do
            {
                rig.process(midi, blockSize);
                midi.clear();
                peaks[i] = juce::jmax(peaks[i], rig.peak(blockSize));
                rendered += blockSize;
            }
            while (rig.activeVoices() > 0 && static_cast<double>(rendered) < maxTailSeconds * sampleRate);

            tailSeconds = static_cast<double>(rendered) / sampleRate;
        }

        juce::StringArray flags;
        // A harder hit that comes out more than 1 dB quieter points at a mis-mapped layer.
        constexpr float oneDbDown = 0.891f;
        if (peaks[2] <= 1.0e-5f)
        {
            flags.add("SILENT");
            ++errors;
        }
        else
        {
            for (size_t i = 1; i < peaks.size(); ++i)
                if (peaks[i] < peaks[i - 1] * oneDbDown)
                    flags.add("v" + juce::String(velocities[i]) + " quieter than v" + juce::String(velocities[i - 1]));
        }
        if (peaks[2] > 1.0f)
            flags.add("clips");

        std::cout << std::left << std::setw(30) << piece.name.substring(0, 29) << std::right << std::setw(5) << piece.midiNote;
        for (const float peak : peaks)
            std::cout << std::setw(9) << decibels(peak);
        std::cout << std::setw(9) << (tailSeconds >= maxTailSeconds ? ">" + juce::String(maxTailSeconds, 0) : juce::String(tailSeconds, 2))
                  << (flags.isEmpty() ? juce::String() : "   <-- " + flags.joinIntoString(", ")) << "\n";
    }

    rig.release();
    std::cout << "\n" << (errors == 0 ? "PASS: no errors." : "FAIL: " + juce::String(errors) + " error(s).") << "\n";
    return errors == 0 ? 0 : 1;
}

int runRender(const Config& cfg, const juce::File& kitFile, const flam::DrumKit& kit, const demo::Sequence& sequence)
{
    const double sampleRate = cfg.sampleRate > 0.0 ? cfg.sampleRate : 48000.0;
    const int blockSize = cfg.blockSize > 0 ? cfg.blockSize : 64;

    const auto outFile = juce::File::getCurrentWorkingDirectory().getChildFile(cfg.outputPath);
    outFile.deleteFile();
    auto stream = outFile.createOutputStream();
    if (stream == nullptr)
    {
        std::cerr << "Error: cannot open output file for writing: " << cfg.outputPath << "\n";
        return 1;
    }

    juce::WavAudioFormat wavFormat;
    std::unique_ptr<juce::AudioFormatWriter> writer(wavFormat.createWriterFor(stream.get(), sampleRate, 2, 24, {}, 0));
    if (writer == nullptr)
    {
        std::cerr << "Error: could not create WAV writer for: " << cfg.outputPath << "\n";
        return 1;
    }
    stream.release();   // the writer owns it now

    EngineRig rig;
    rig.prepare(kitFile, kit, cfg, sampleRate, blockSize, true);

    Transport transport(rig, sequence, sampleRate);
    Narrator narrator(sequence);

    const auto wallStart = juce::Time::getMillisecondCounterHiRes();
    while (! transport.finished())
    {
        narrator.advanceTo(transport.positionMs());
        const int numSamples = static_cast<int>(juce::jmin(static_cast<juce::int64>(blockSize),
                                                           transport.totalSamples() - transport.positionSamples()));
        transport.render(numSamples);

        const float* channels[2] = { rig.left(), rig.right() };
        writer->writeFromFloatArrays(channels, 2, numSamples);
    }
    const double wallSeconds = (juce::Time::getMillisecondCounterHiRes() - wallStart) / 1000.0;

    writer.reset();   // flushes and closes the WAV
    rig.release();

    printStats(sequence, transport.sceneStats(), kit.settings.maxPolyphony);
    std::cout << "\nRendered " << clockTime(sequence.lengthMs) << " of audio in " << juce::String(wallSeconds, 1)
              << " s (" << juce::String(sequence.lengthMs / 1000.0 / juce::jmax(0.001, wallSeconds), 1)
              << "x realtime) at " << static_cast<int>(sampleRate) << " Hz, block " << blockSize << "\n"
              << "Wrote " << outFile.getFullPathName() << "\n";
    return 0;
}

std::atomic<bool> stopRequested{false};
void handleInterrupt(int) { stopRequested.store(true); }

class LiveCallback : public juce::AudioIODeviceCallback
{
public:
    LiveCallback(EngineRig& rigIn, Transport& transportIn) : rig(rigIn), transport(transportIn) {}

    void audioDeviceIOCallbackWithContext(const float* const*, int, float* const* output, int numOutputs,
                                          int numSamples, const juce::AudioIODeviceCallbackContext&) override
    {
        // Devices may deliver more than the buffer size we prepared for; render in slices.
        for (int done = 0; done < numSamples;)
        {
            const int slice = juce::jmin(rig.maxBlockSize(), numSamples - done);
            const bool playing = ! transport.finished();
            if (playing)
                transport.render(slice);

            for (int ch = 0; ch < numOutputs; ++ch)
            {
                if (output[ch] == nullptr)
                    continue;
                if (playing && ch < 2)
                    juce::FloatVectorOperations::copy(output[ch] + done, ch == 0 ? rig.left() : rig.right(), slice);
                else
                    juce::FloatVectorOperations::clear(output[ch] + done, slice);
            }
            done += slice;
        }
    }

    void audioDeviceAboutToStart(juce::AudioIODevice*) override {}
    void audioDeviceStopped() override {}

private:
    EngineRig& rig;
    Transport& transport;
};

int runLive(const Config& cfg, const juce::File& kitFile, const flam::DrumKit& kit, const demo::Sequence& sequence)
{
    juce::AudioDeviceManager deviceManager;
    auto error = deviceManager.initialise(0, 2, nullptr, true);

    if (error.isEmpty() && (cfg.sampleRate > 0.0 || cfg.blockSize > 0))
    {
        auto setup = deviceManager.getAudioDeviceSetup();
        if (cfg.sampleRate > 0.0) setup.sampleRate = cfg.sampleRate;
        if (cfg.blockSize > 0)    setup.bufferSize = cfg.blockSize;
        const auto setupError = deviceManager.setAudioDeviceSetup(setup, true);
        if (setupError.isNotEmpty())
            std::cerr << "Warning: device rejected --sr/--block (" << setupError << "); using its defaults\n";
    }

    auto* device = deviceManager.getCurrentAudioDevice();
    if (error.isNotEmpty() || device == nullptr)
    {
        std::cerr << "Error: no audio output device available"
                  << (error.isNotEmpty() ? " (" + error + ")" : juce::String()) << "\n"
                  << "       Render to a file instead:  flam-demo --kit <kit> -o demo.wav\n";
        return 1;
    }

    const double sampleRate = device->getCurrentSampleRate();
    const int blockSize = device->getCurrentBufferSizeSamples();
    std::cout << "\nDevice: " << device->getName() << "  |  " << static_cast<int>(sampleRate) << " Hz, "
              << blockSize << "-sample buffer (" << juce::String(blockSize * 1000.0 / sampleRate, 1) << " ms)\n";

    EngineRig rig;
    rig.prepare(kitFile, kit, cfg, sampleRate, blockSize, false);

    Transport transport(rig, sequence, sampleRate);
    Narrator narrator(sequence);
    LiveCallback callback(rig, transport);

    std::signal(SIGINT, handleInterrupt);
    std::cout << "Playing " << clockTime(sequence.lengthMs) << " - Ctrl-C to stop early.\n";

    const int xrunsBefore = deviceManager.getXRunCount();
    deviceManager.addAudioCallback(&callback);

    while (! transport.finished() && ! stopRequested.load())
    {
        narrator.advanceTo(transport.positionMs());
        juce::Thread::sleep(20);
    }

    deviceManager.removeAudioCallback(&callback);
    const int xruns = deviceManager.getXRunCount() - xrunsBefore;
    deviceManager.closeAudioDevice();
    rig.release();

    if (stopRequested.load())
        std::cout << "\nStopped at " << clockTime(transport.positionMs()) << ".\n";

    printStats(sequence, transport.sceneStats(), kit.settings.maxPolyphony);
    std::cout << "\nDevice xruns (dropouts) during playback: " << juce::jmax(0, xruns) << "\n";
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    // The engine (an AudioProcessorGraph) and AudioDeviceManager both expect JUCE's
    // message manager to exist, even in a console app. No window system is touched.
    const juce::ScopedJuceInitialiser_GUI juceInit;

    Config cfg;
    bool helpRequested = false;
    if (! parseArgs(argc, argv, cfg, helpRequested))
    {
        printUsage();
        return helpRequested ? 0 : 1;
    }

    auto kitFile = juce::File::getCurrentWorkingDirectory().getChildFile(cfg.kitPath);
    if (kitFile.isDirectory())
        kitFile = kitFile.getChildFile("flamkit.yaml");

    // Parse the kit definition up front (no audio is read here) to plan the performance.
    flam::FlamKitLoader loader;
    const auto kit = loader.loadKit(kitFile);
    if (kit == nullptr)
    {
        std::cerr << "Error: " << loader.getLastError() << "\n";
        return 1;
    }

    printKitSummary(*kit, kitFile);

    if (cfg.check)
        return runCheck(cfg, kitFile, *kit);

    demo::Options options;
    options.scenes = cfg.scenes;
    options.bpm    = cfg.bpm;
    const auto sequence = demo::buildSequence(*kit, options);

    if (cfg.list)
    {
        runList(*kit, sequence);
        return 0;
    }

    if (sequence.events.empty())
    {
        std::cerr << "Error: nothing to play - the kit has no playable pieces\n";
        return 1;
    }

    if (cfg.exportSeqPath.isNotEmpty())
    {
        if (! exportSequence(sequence, cfg.exportSeqPath))
            return 1;
        if (cfg.outputPath.isEmpty())
            return 0;
    }

    return cfg.outputPath.isNotEmpty() ? runRender(cfg, kitFile, *kit, sequence)
                                       : runLive(cfg, kitFile, *kit, sequence);
}
