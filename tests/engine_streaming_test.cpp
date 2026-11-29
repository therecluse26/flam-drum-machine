// engine_streaming_test.cpp — FlamEngine streaming, timing and one-shot behaviour.
//
// Generates multi-channel WAV kits on disk, renders them through FlamEngine and checks:
//   - a long 13-channel sample streams to its last frame (non-realtime: exact; realtime,
//     paced like a sound card: exact with zero underruns),
//   - output is identical at host block sizes 32 / 64 / 512 / 1024,
//   - note-ons sound at their exact sample offset,
//   - a 40-hit burst plays every tail inside the fixed stream pool,
//   - MIDI note-off leaves a hit alone while a choke group still stops it,
//   - the audio path makes no heap calls,
//   - kits at another rate than the host's: preloads converted at load, tails on the disk
//     workers; the preload/tail seam, length and ending, block-size invariance, a rate
//     change, the converted-sample cache, and matched rates untouched,
//   - the kit lifecycle under load: kit and cache retirement (stress, for the
//     sanitizers), readiness, the non-realtime kit wait and disk deadline, pad hits during
//     a bounce, the bound on open files, retried files, the tail tier latch and idle
//     workers backing off; real-time rendering never blocks or opens a file.

#include <catch2/catch_test_macros.hpp>

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>

#include "Core/FlamEngine.h"
#include "Core/VoiceManager.h"
#include "Core/SampleStreamingManager.h"
#include "Core/SampleRateConverter.h"
#include "Core/ConvertedSampleCache.h"
#include "Core/RealtimeProbe.h"
#include "Formats/FlamKitLoader.h"
#include "AudioThreadAllocations.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <new>
#include <thread>
#include <utility>
#include <vector>

// These tests demand bit-exact output, so exact float comparison is the point.
#pragma GCC diagnostic ignored "-Wfloat-equal"

namespace {

constexpr double HOST_RATE = 44100.0;
constexpr int    MIC_CHANNELS = 13;

using SampleFn = std::function<float(int channel, juce::int64 frame)>;

/** Deterministic, channel-distinct noise in [-0.5, 0.5). */
float noise(int channel, juce::int64 frame, juce::uint32 seed)
{
    auto x = static_cast<juce::uint32>(frame) * 2654435761u
           ^ static_cast<juce::uint32>(channel + 1) * 40503u
           ^ seed * 69069u;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x >> 15;
    return static_cast<float>(x & 0xFFFFFFu) / 16777216.0f - 0.5f;
}

/** Scratch directory under $TMPDIR (or the system temp dir), removed afterwards. */
struct TempDir
{
    juce::File dir;

    TempDir()
    {
        const auto tmp = juce::SystemStats::getEnvironmentVariable("TMPDIR", {});
        const juce::File base = tmp.isNotEmpty() ? juce::File(tmp)
                                                 : juce::File::getSpecialLocation(juce::File::tempDirectory);
        // A UUID, not getNonexistentChildFile(): parallel test processes (ctest -j) would
        // race to the same "nonexistent" name and delete each other's files.
        dir = base.getChildFile("flam-streaming-test-" + juce::Uuid().toString());
        dir.getChildFile("samples").createDirectory();
    }
    ~TempDir() { dir.deleteRecursively(); }
};

void writeWav(const juce::File& file, int numChannels, int numFrames, double sampleRate,
              const SampleFn& fn, int bitsPerSample = 24)
{
    juce::AudioBuffer<float> buffer(numChannels, numFrames);
    for (int ch = 0; ch < numChannels; ++ch)
        for (int i = 0; i < numFrames; ++i)
            buffer.setSample(ch, i, fn(ch, i));

    file.deleteFile();
    auto stream = file.createOutputStream();
    REQUIRE(stream != nullptr);

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatWriter> writer(
        wav.createWriterFor(stream.get(), sampleRate, static_cast<unsigned int>(numChannels),
                            bitsPerSample, {}, 0));
    REQUIRE(writer != nullptr);
    stream.release();   // owned by the writer now
    REQUIRE(writer->writeFromAudioSampleBuffer(buffer, 0, numFrames));
}

/** The file's audio exactly as the engine's reader decodes it. */
juce::AudioBuffer<float> readWav(const juce::File& file)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(file));
    REQUIRE(reader != nullptr);

    juce::AudioBuffer<float> buffer(static_cast<int>(reader->numChannels),
                                    static_cast<int>(reader->lengthInSamples));
    REQUIRE(reader->read(&buffer, 0, buffer.getNumSamples(), 0, true, true));
    return buffer;
}

struct PieceSpec
{
    juce::String file;   // relative to the kit, e.g. "samples/kick.wav"
    int midiNote;
    int chokeGroup = -1;
};

juce::File writeKit(const juce::File& dir, const std::vector<PieceSpec>& pieces, int maxPolyphony,
                    int numChannels = MIC_CHANNELS)
{
    juce::String yaml;
    yaml << "name: \"Streaming Test Kit\"\n"
         << "author: \"FLAM Test Suite\"\n"
         << "version: \"1.0.0\"\n"
         << "description: \"Generated by engine_streaming_test\"\n"
         << "channels:\n";
    for (int ch = 0; ch < numChannels; ++ch)
        yaml << "  - name: \"Mic " << (ch + 1) << "\"\n";
    yaml << "settings:\n"
         << "  masterGain: 1.0\n"
         << "  maxPolyphony: " << maxPolyphony << "\n"
         << "  useRoundRobin: true\n"
         << "  defaultHumanization: 0.0\n"
         << "pieces:\n";
    for (const auto& piece : pieces)
    {
        yaml << "  - name: \"Piece " << piece.midiNote << "\"\n"
             << "    midiNote: " << piece.midiNote << "\n"
             << "    articulations:\n"
             << "      - name: \"Hit\"\n"
             << "        chokeGroup: " << piece.chokeGroup << "\n"
             << "        attackTime: 0.001\n"
             << "        holdTime: 0.0\n"
             << "        decayTime: 0.0\n"
             << "        sustainLevel: 1.0\n"
             << "        releaseTime: 0.05\n"
             << "        layers:\n"
             << "          - sampleFile: \"" << piece.file << "\"\n"
             << "            velocityMin: 0.0\n"
             << "            velocityMax: 1.0\n"
             << "            gain: 1.0\n"
             << "            roundRobinGroup: 0\n";
    }

    auto kitFile = dir.getChildFile("flamkit.yaml");
    REQUIRE(kitFile.replaceWithText(yaml));
    return kitFile;
}

/** The kit's attack (1 ms, then full sustain) as SampleVoice applies it, per frame. */
std::vector<float> attackEnvelope(int numFrames, double hostRate = HOST_RATE)
{
    juce::ADSR adsr;
    adsr.setSampleRate(hostRate);
    adsr.setParameters({ 0.001f, 0.001f, 1.0f, 0.05f });   // SampleVoice clamps decay to 1 ms
    adsr.noteOn();
    std::vector<float> env(static_cast<size_t>(numFrames));
    for (auto& e : env)
        e = adsr.getNextSample();
    return env;
}

struct Event
{
    juce::int64 frame;
    int note;
    int velocity = 127;    // 127 -> velocity 1.0f exactly
    bool noteOff = false;
};

struct Render
{
    juce::AudioBuffer<float> audio;   // engine multi-channel output
    uint64_t underruns{0};
    long long heapCalls{0};
    int maxActiveVoices{0};
    std::vector<int> activeVoicesAfterBlock;
    size_t poolBytesAtLoad{0}, poolBytesAtEnd{0};
    double maxWakeLatenessMs{0.0};    // paced: how late the render loop woke, worst block
    int numConverters{0};
    flam::ConvertedSampleCache::Stats cache;
};

using TailQuality = flam::SampleStreamingManager::TailQuality;

struct RenderOptions
{
    int blockSize = 512;
    bool nonRealtime = true;
    bool paceLikeSoundCard = false;
    int numChannels = MIC_CHANNELS;
    double hostRate = HOST_RATE;
    TailQuality tailQuality = TailQuality::automatic;
    size_t cacheBudget = flam::ConvertedSampleCache::DEFAULT_BUDGET_BYTES;
};

/** Renders `total` frames of the event list (frames relative to the first block) from a
 *  prepared engine, as a host would: one processBlock per block, on an "audio" thread. */
void renderBlocks(flam::FlamEngine& engine, const std::vector<Event>& events, juce::int64 total,
                  const RenderOptions& options, Render& result)
{
    const int blockSize = options.blockSize;
    const int numChannels = options.numChannels;

    result.audio.setSize(numChannels, static_cast<int>(total));
    result.audio.clear();
    result.activeVoicesAfterBlock.reserve(static_cast<size_t>(total / blockSize + 1));

    juce::AudioBuffer<float> io(2, blockSize);
    juce::MidiBuffer midi;
    midi.ensureSize(4096);
    size_t next = 0;

    const auto heapCallsBefore = flamtest::audioThreadHeapCalls();
    const auto start = std::chrono::steady_clock::now();

    for (juce::int64 pos = 0; pos < total; pos += blockSize)
    {
        const int n = static_cast<int>(juce::jmin(static_cast<juce::int64>(blockSize), total - pos));

        midi.clear();
        while (next < events.size() && events[next].frame < pos + n)
        {
            const auto& e = events[next++];
            const auto message = e.noteOff ? juce::MidiMessage::noteOff(1, e.note)
                                           : juce::MidiMessage::noteOn(1, e.note, static_cast<juce::uint8>(e.velocity));
            midi.addEvent(message, static_cast<int>(e.frame - pos));
        }

        juce::AudioBuffer<float> block(io.getArrayOfWritePointers(), 2, n);
        {
            const flamtest::AudioThreadScope audioThread;
            engine.processBlock(block, midi);
        }

        const auto& out = engine.getMultiChannelBuffer();
        for (int ch = 0; ch < numChannels; ++ch)
            result.audio.copyFrom(ch, static_cast<int>(pos), out, ch, 0, n);

        const int active = engine.getVoiceManager()->getActiveVoiceCount();
        result.maxActiveVoices = juce::jmax(result.maxActiveVoices, active);
        result.activeVoicesAfterBlock.push_back(active);

        if (options.paceLikeSoundCard)
        {
            const auto due = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                         std::chrono::duration<double>(static_cast<double>(pos + n) / options.hostRate));
            std::this_thread::sleep_until(due);
            const std::chrono::duration<double, std::milli> late = std::chrono::steady_clock::now() - due;
            result.maxWakeLatenessMs = juce::jmax(result.maxWakeLatenessMs, late.count());
        }
    }

    result.heapCalls = flamtest::audioThreadHeapCalls() - heapCallsBefore;
    result.cache = engine.getVoiceManager()->getStreamingManager().getCache().getStats();
}

void configure(flam::FlamEngine& engine, const RenderOptions& options)
{
    engine.setNonRealtime(options.nonRealtime);
    engine.seedRNG(1);
    auto& streamer = engine.getVoiceManager()->getStreamingManager();
    streamer.setTailQuality(options.tailQuality);
    streamer.getCache().setBudget(options.cacheBudget);
}

/** Loads the kit into a fresh engine and renders `total` frames of the event list. */
Render render(const juce::File& kitFile, const std::vector<Event>& events, juce::int64 total,
              const RenderOptions& options)
{
    // An engine is a juce::AudioProcessorGraph, which starts a JUCE timer: the message manager
    // must exist first, as it always does in a plugin host.
    const juce::ScopedJuceInitialiser_GUI juceInit;
    flam::FlamEngine engine;
    configure(engine, options);
    engine.prepareToPlay(options.hostRate, options.blockSize);
    engine.loadKit(kitFile);
    engine.waitForKitLoaded();

    Render result;
    result.poolBytesAtLoad = engine.getVoiceManager()->getStreamPoolBytes();
    result.numConverters = engine.getVoiceManager()->getStreamingManager().getNumConverters();
    renderBlocks(engine, events, total, options, result);
    result.underruns = engine.getStreamUnderrunCount();
    result.poolBytesAtEnd = engine.getVoiceManager()->getStreamPoolBytes();
    engine.releaseResources();
    return result;
}

Render render(const juce::File& kitFile, const std::vector<Event>& events, juce::int64 total,
              int blockSize, bool nonRealtime, bool paceLikeSoundCard = false,
              int numChannels = MIC_CHANNELS)
{
    RenderOptions options;
    options.blockSize = blockSize;
    options.nonRealtime = nonRealtime;
    options.paceLikeSoundCard = paceLikeSoundCard;
    options.numChannels = numChannels;
    return render(kitFile, events, total, options);
}

/** Largest |a - b| over every channel and frame. */
float maxDifference(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b)
{
    REQUIRE(a.getNumChannels() == b.getNumChannels());
    REQUIRE(a.getNumSamples() == b.getNumSamples());
    float worst = 0.0f;
    for (int ch = 0; ch < a.getNumChannels(); ++ch)
        for (int i = 0; i < a.getNumSamples(); ++i)
            worst = juce::jmax(worst, std::abs(a.getSample(ch, i) - b.getSample(ch, i)));
    return worst;
}

/** Adds `source` (gain = attack envelope) into `dest` starting at `at`. */
void addHit(juce::AudioBuffer<float>& dest, const juce::AudioBuffer<float>& source, juce::int64 at,
            const std::vector<float>& env)
{
    const int numCh = juce::jmin(dest.getNumChannels(), source.getNumChannels());
    const int frames = static_cast<int>(juce::jmin(static_cast<juce::int64>(source.getNumSamples()),
                                                   dest.getNumSamples() - at));
    for (int ch = 0; ch < numCh; ++ch)
    {
        auto* d = dest.getWritePointer(ch, static_cast<int>(at));
        const auto* s = source.getReadPointer(ch);
        for (int i = 0; i < frames; ++i)
            d[i] += s[i] * env[static_cast<size_t>(i)];
    }
}

void requireNoAudioThreadHeapCalls(const Render& r)
{
    if (!flamtest::allocationCountingAvailable())
    {
        WARN("heap-call counting is unavailable in this build (sanitizer); skipped");
        return;
    }
    INFO("heap calls on the audio thread: " << r.heapCalls);
    REQUIRE(r.heapCalls == 0);
}

/** First frame in [from, to) where channel `ch` of a and b differ, or -1. */
int firstMismatch(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b, int ch, int from, int to)
{
    for (int i = from; i < to; ++i)
        if (a.getSample(ch, i) != b.getSample(ch, i))
            return i;
    return -1;
}

int firstNonZero(const juce::AudioBuffer<float>& audio, int channel)
{
    for (int i = 0; i < audio.getNumSamples(); ++i)
        if (audio.getSample(channel, i) != 0.0f)
            return i;
    return -1;
}

constexpr int LONG_FRAMES = static_cast<int>(HOST_RATE * 2.5);   // 2.5 s, ~7 ring wraps

/** One piece (note 36): a 2.5 s, 13-channel, 24-bit sample. */
struct LongSampleKit
{
    TempDir temp;
    juce::File kit;
    juce::AudioBuffer<float> source;

    LongSampleKit()
    {
        const auto wav = temp.dir.getChildFile("samples/long.wav");
        writeWav(wav, MIC_CHANNELS, LONG_FRAMES, HOST_RATE,
                 [](int ch, juce::int64 i) { return noise(ch, i, 7); });
        kit = writeKit(temp.dir, { { "samples/long.wav", 36 } }, 64);
        source = readWav(wav);
    }

    juce::AudioBuffer<float> expected(juce::int64 at, juce::int64 total) const
    {
        juce::AudioBuffer<float> out(MIC_CHANNELS, static_cast<int>(total));
        out.clear();
        addHit(out, source, at, attackEnvelope(source.getNumSamples()));
        return out;
    }
};

/** Late data must be silence, never shifted: every rendered sample either matches the
 *  expected one or is zero, and zeros appear only when the engine counted an underrun. */
void requireLateDataIsSilence(const Render& r, const juce::AudioBuffer<float>& expected)
{
    long long silenced = 0, misplaced = 0;
    for (int ch = 0; ch < expected.getNumChannels(); ++ch)
        for (int i = 0; i < expected.getNumSamples(); ++i)
        {
            const float got = r.audio.getSample(ch, i), want = expected.getSample(ch, i);
            if (got == want)
                continue;
            if (got == 0.0f)
                ++silenced;
            else
                ++misplaced;
        }

    INFO("underruns: " << r.underruns << ", silenced samples: " << silenced << ", misplaced: " << misplaced);
    REQUIRE(misplaced == 0);
    REQUIRE((r.underruns > 0) == (silenced > 0));
}

/**
 * A realtime render paced like a sound card can underrun only if the machine starves the
 * disk workers. The render loop's own wake-up lateness measures that starvation: an attempt
 * that woke more than CONTENDED_MS late is "contended". Up to three attempts; the first
 * uncontended one must play every frame exactly. If all three are contended (a saturated
 * CI box), the test is reported as skipped, not passed: it proved nothing about keeping up.
 */
constexpr double CONTENDED_MS = 10.0;   // a tenth of the 100 ms preload a new stream has to fill

void requirePacedRenderKeepsUp(const std::function<Render()>& renderPaced,
                               const juce::AudioBuffer<float>& expected)
{
    for (int attempt = 1; attempt <= 3; ++attempt)
    {
        const auto r = renderPaced();
        INFO("attempt " << attempt << ": woke up to " << r.maxWakeLatenessMs << " ms late, underruns "
                        << r.underruns);
        requireLateDataIsSilence(r, expected);
        requireNoAudioThreadHeapCalls(r);

        if (r.maxWakeLatenessMs <= CONTENDED_MS)
        {
            REQUIRE(r.underruns == 0);
            REQUIRE(maxDifference(r.audio, expected) == 0.0f);
            return;
        }
        if (r.underruns == 0)
            REQUIRE(maxDifference(r.audio, expected) == 0.0f);
        WARN("paced attempt " << attempt << " was contended (woke " << r.maxWakeLatenessMs
                              << " ms late, " << r.underruns << " underruns)");
    }
    SKIP("every paced attempt woke more than " << CONTENDED_MS
         << " ms late (machine contended): only the late-data invariants were checked");
}

/** Target frames [0, H) of the whole sample converted in one call, frames outside the file
 *  read as zeros: what the engine must reproduce for a sample at another rate. */
juce::AudioBuffer<float> convertWhole(const juce::AudioBuffer<float>& source, double sourceRate,
                                      double hostRate, flam::ConversionQuality quality)
{
    const flam::SampleRateConverter converter(sourceRate, hostRate, quality);
    const int numCh = source.getNumChannels();
    const auto hostFrames = static_cast<int>(converter.getRatio().targetLengthOf(source.getNumSamples()));
    const auto range = converter.getSourceRange(0, hostFrames);

    juce::AudioBuffer<float> padded(numCh, static_cast<int>(range.getLength()));
    padded.clear();
    const auto from = juce::jmax(juce::int64{0}, range.getStart());
    const auto to = juce::jmin(static_cast<juce::int64>(source.getNumSamples()), range.getEnd());
    for (int ch = 0; ch < numCh; ++ch)
        padded.copyFrom(ch, static_cast<int>(from - range.getStart()), source, ch, static_cast<int>(from),
                        static_cast<int>(to - from));

    juce::AudioBuffer<float> out(numCh, hostFrames);
    converter.process(padded.getArrayOfReadPointers(), range.getStart(), numCh, 0, hostFrames,
                      out.getArrayOfWritePointers());
    return out;
}

/** `total` frames holding `hit` (host-rate audio) from `at`, with the kit's attack. */
juce::AudioBuffer<float> expectedHit(const juce::AudioBuffer<float>& hit, juce::int64 at, juce::int64 total,
                                     double hostRate)
{
    juce::AudioBuffer<float> out(hit.getNumChannels(), static_cast<int>(total));
    out.clear();
    addHit(out, hit, at, attackEnvelope(hit.getNumSamples(), hostRate));
    return out;
}

/** Frequency from rising zero crossings (linearly interpolated) over [from, from + count). */
double measureFrequency(const juce::AudioBuffer<float>& audio, int channel, int from, int count, double rate)
{
    const float* x = audio.getReadPointer(channel);
    double first = 0.0, last = 0.0;
    int crossings = 0;
    for (int i = from; i < from + count - 1; ++i)
        if (x[i] < 0.0f && x[i + 1] >= 0.0f)
        {
            const double t = i + static_cast<double>(x[i]) / static_cast<double>(x[i] - x[i + 1]);
            if (crossings++ == 0)
                first = t;
            last = t;
        }
    return crossings < 2 ? 0.0 : (crossings - 1) * rate / (last - first);
}

/** Polls `done` every millisecond; false after `timeoutMs`. */
bool waitFor(const std::function<bool()>& done, int timeoutMs = 60000)
{
    const auto deadline = juce::Time::getMillisecondCounter() + static_cast<juce::uint32>(timeoutMs);
    while (!done())
    {
        if (juce::Time::getMillisecondCounter() > deadline)
            return false;
        juce::Thread::sleep(1);
    }
    return true;
}

/** One engine driven step by step: play, wait, change rate, play again. */
struct Rig
{
    // An engine is a juce::AudioProcessorGraph, which starts a JUCE timer: the message manager
    // must exist first, as it always does in a plugin host.
    juce::ScopedJuceInitialiser_GUI juceInit;
    flam::FlamEngine engine;
    RenderOptions options;
    long long heapCalls{0};

    explicit Rig(const RenderOptions& o) : options(o)
    {
        configure(engine, options);
        engine.prepareToPlay(options.hostRate, options.blockSize);
    }

    void load(const juce::File& kit)
    {
        engine.loadKit(kit);
        engine.waitForKitLoaded();
    }

    void prepare(double rate)
    {
        options.hostRate = rate;
        engine.prepareToPlay(rate, options.blockSize);
    }

    flam::SampleStreamingManager& streamer() { return engine.getVoiceManager()->getStreamingManager(); }
    flam::ConvertedSampleCache::Stats cache() { return streamer().getCache().getStats(); }

    juce::AudioBuffer<float> play(const std::vector<Event>& events, juce::int64 total)
    {
        Render r;
        renderBlocks(engine, events, total, options, r);
        heapCalls += r.heapCalls;
        return r.audio;
    }
};

/** A 0.5-amplitude sine, faded out linearly over the last `fadeFrames` frames (if any). */
SampleFn fadedSine(double hz, double rate, int numFrames, int fadeFrames, int onlyChannel = -1)
{
    return [=](int ch, juce::int64 i)
    {
        if (onlyChannel >= 0 && ch != onlyChannel)
            return 0.0f;
        const auto left = static_cast<double>(numFrames - 1 - i);
        const double fade = fadeFrames > 0 ? juce::jmin(1.0, left / fadeFrames) : 1.0;
        return static_cast<float>(0.5 * fade * std::sin(juce::MathConstants<double>::twoPi * hz
                                                        * static_cast<double>(i) / rate + 0.3 * ch));
    };
}

} // namespace

// ---------------------------------------------------------------------------

TEST_CASE("Non-realtime streaming plays a long 13-channel sample to its last frame", "[streaming]")
{
    LongSampleKit fixture;
    const juce::int64 at = 100, total = at + LONG_FRAMES + 2048;

    const auto r = render(fixture.kit, { { at, 36 } }, total, 512, /*nonRealtime*/ true);

    INFO("max |rendered - source| = " << maxDifference(r.audio, fixture.expected(at, total)));
    REQUIRE(maxDifference(r.audio, fixture.expected(at, total)) == 0.0f);
    REQUIRE(r.underruns == 0);
    requireNoAudioThreadHeapCalls(r);

    // Matched rates: the direct path, no converter, nothing cached.
    REQUIRE(r.numConverters == 0);
    REQUIRE(r.cache.bytes == 0);
    REQUIRE(r.cache.fills == 0);
    REQUIRE(r.cache.hits == 0);
}

TEST_CASE("Realtime streaming keeps up when paced like a sound card", "[streaming][realtime]")
{
    LongSampleKit fixture;
    const juce::int64 at = 100, total = at + LONG_FRAMES + 1024;

    requirePacedRenderKeepsUp([&] { return render(fixture.kit, { { at, 36 } }, total, 512, /*nonRealtime*/ false,
                                                  /*paceLikeSoundCard*/ true); },
                              fixture.expected(at, total));
}

TEST_CASE("Realtime underruns play silence but keep the rest of the hit time-aligned", "[streaming][realtime]")
{
    LongSampleKit fixture;
    const juce::int64 at = 100, total = at + LONG_FRAMES + 1024;
    const auto expected = fixture.expected(at, total);
    const juce::int64 preloadEnd = at + flam::SampleStreamingManager::getPreloadSamples(HOST_RATE);

    RenderOptions options;
    options.blockSize = 64;
    options.nonRealtime = false;
    Rig rig(options);
    rig.load(fixture.kit);

    // The disk workers start nothing, so the stream can't fill: past its preload the hit
    // underruns for certain.
    rig.streamer().setWorkersPaused(true);
    const juce::int64 stalledEnd = preloadEnd + 8192;
    const auto stalled = rig.play({ { at, 36 } }, stalledEnd);
    const auto underrunsWhileStalled = rig.engine.getStreamUnderrunCount();

    // Resume, and let the workers fill the ring ahead of the voice: the next 8192 frames
    // are then in RAM, however fast the loop renders.
    rig.streamer().setWorkersPaused(false);
    auto streamedEnd = [&]
    {
        juce::int64 end = 0;
        for (int slot = 0; slot < flam::VoiceManager::TOTAL_VOICE_SLOTS; ++slot)
            end = juce::jmax(end, rig.streamer().getAvailableEnd(slot));
        return end;   // in the sample's frames
    };
    REQUIRE(waitFor([&] { return streamedEnd() >= stalledEnd - at + 8192; }));
    const auto resumed = rig.play({}, 8192);
    const auto underrunsAfterResume = rig.engine.getStreamUnderrunCount();
    // The rest non-realtime, so it is complete: the hit must still be in step.
    rig.engine.setNonRealtime(true);
    const auto rest = rig.play({}, total - stalledEnd - 8192);

    juce::AudioBuffer<float> got(MIC_CHANNELS, static_cast<int>(total));
    for (int ch = 0; ch < MIC_CHANNELS; ++ch)
    {
        got.copyFrom(ch, 0, stalled, ch, 0, static_cast<int>(stalledEnd));
        got.copyFrom(ch, static_cast<int>(stalledEnd), resumed, ch, 0, 8192);
        got.copyFrom(ch, static_cast<int>(stalledEnd + 8192), rest, ch, 0, rest.getNumSamples());
    }

    INFO("underruns while stalled: " << underrunsWhileStalled);
    REQUIRE(underrunsWhileStalled > 0);
    REQUIRE(underrunsAfterResume == underrunsWhileStalled);   // the resumed stretch was in RAM
    REQUIRE(rig.engine.getStreamUnderrunCount() == underrunsWhileStalled);
    const auto silenceStart = static_cast<int>(preloadEnd), silenceFrames = static_cast<int>(stalledEnd - preloadEnd);
    for (int ch = 0; ch < MIC_CHANNELS; ++ch)
    {
        INFO("channel " << ch);
        // The preload plays; the stalled stretch after it is silence, though the sample isn't.
        REQUIRE(firstMismatch(got, expected, ch, 0, silenceStart) == -1);
        REQUIRE(got.getMagnitude(ch, silenceStart, silenceFrames) == 0.0f);
        REQUIRE(expected.getMagnitude(ch, silenceStart, silenceFrames) > 0.0f);
        // After the stall the hit carries on where it would have been, to its last frame:
        // not shifted later by the frames it missed.
        REQUIRE(firstMismatch(got, expected, ch, silenceStart + silenceFrames, static_cast<int>(total)) == -1);
    }
    if (flamtest::allocationCountingAvailable())
        REQUIRE(rig.heapCalls == 0);
}

TEST_CASE("Heap-call counter sees allocations made inside an audio-thread scope", "[alloc]")
{
    REQUIRE(flamtest::allocationCountingAvailable() == flamtest::allocationCountingExpected);   // glibc or sanitizer hooks

    if (!flamtest::allocationCountingAvailable())
    {
        WARN("heap-call counting is unavailable on this platform; skipped");
        return;
    }

    // Through volatile pointers so the compiler can't elide the pairs (an optimising build
    // may drop a new-expression whose result is unused).
    void* (*volatile allocate)(size_t) = std::malloc;
    void (*volatile release)(void*) = std::free;
   #if ! JUCE_WINDOWS
    void* (*volatile allocateAligned)(size_t, size_t) = std::aligned_alloc;
    int (*volatile allocatePosix)(void**, size_t, size_t) = posix_memalign;
   #endif
    void* (*volatile allocateNew)(std::size_t) = ::operator new;
    void (*volatile releaseNew)(void*) = ::operator delete;
    void* (*volatile allocateNewArray)(std::size_t) = ::operator new[];
    void (*volatile releaseNewArray)(void*) = ::operator delete[];
    void* (*volatile allocateNewAligned)(std::size_t, std::align_val_t) = ::operator new;
    void (*volatile releaseNewAligned)(void*, std::align_val_t) = ::operator delete;

    const auto before = flamtest::audioThreadHeapCalls();
    release(allocate(64));
    REQUIRE(flamtest::audioThreadHeapCalls() == before);   // not counted outside a scope

    auto counted = [](const std::function<void()>& calls)
    {
        const auto start = flamtest::audioThreadHeapCalls();
        {
            const flamtest::AudioThreadScope audioThread;
            calls();
        }
        return flamtest::audioThreadHeapCalls() - start;
    };

    CHECK(counted([&] { release(allocate(64)); }) >= 2);
   #if ! JUCE_WINDOWS
    // TSan's runtime runs no allocation hook for these two (their free it does see).
    int alignedCalls = 2;
   #if defined(__SANITIZE_THREAD__)
    alignedCalls = 1;
   #elif defined(__has_feature)
    #if __has_feature(thread_sanitizer)
    alignedCalls = 1;
    #endif
   #endif
    CHECK(counted([&] { release(allocateAligned(64, 256)); }) >= alignedCalls);   // alignment, size
    CHECK(counted([&]
    {
        void* p = nullptr;
        if (allocatePosix(&p, 128, 256) == 0)
            release(p);
    }) >= alignedCalls);
   #endif
    CHECK(counted([&] { releaseNew(allocateNew(32)); }) >= 2);
    CHECK(counted([&] { releaseNewArray(allocateNewArray(32)); }) >= 2);
    CHECK(counted([&] { releaseNewAligned(allocateNewAligned(32, std::align_val_t{ 128 }), std::align_val_t{ 128 }); }) >= 2);
}

TEST_CASE("Stream pool is sized from the kit: one ring per voice slot", "[streaming]")
{
    LongSampleKit fixture;
    // An engine is a juce::AudioProcessorGraph, which starts a JUCE timer: the message manager
    // must exist first, as it always does in a plugin host.
    const juce::ScopedJuceInitialiser_GUI juceInit;
    flam::FlamEngine engine;
    engine.prepareToPlay(HOST_RATE, 512);
    engine.loadKit(fixture.kit);
    engine.waitForKitLoaded();

    const auto* vm = engine.getVoiceManager();
    const size_t perVoice = static_cast<size_t>(MIC_CHANNELS) * flam::SampleStreamingManager::RING_FRAMES * sizeof(float);
    REQUIRE(vm->getStreamPoolChannels() == MIC_CHANNELS);
    REQUIRE(vm->getStreamPoolBytes() == perVoice * flam::VoiceManager::TOTAL_VOICE_SLOTS);

    engine.clearKit();
    REQUIRE(vm->getStreamPoolBytes() == 0);
}

namespace {

/** Five 13-channel pieces, four at 44.1 kHz and one at 48 kHz, and a busy event list:
 *  polyphony 4 forces steals, 42 chokes 46, repeated notes retrigger. */
struct MixedKit
{
    TempDir temp;
    juce::File kit;
    const std::vector<Event> events {
        { 37, 36 }, { 300, 46 }, { 301, 38, 100 }, { 4100, 40 }, { 9000, 42 }, { 9000, 36, 90 },
        { 15000, 38 }, { 20000, 40, 64 }, { 20001, 46 }, { 20033, 36 }, { 33333, 42 },
        { 40000, 40 }, { 40001, 38 }, { 52000, 46 }, { 61111, 36, 80 }, { 61112, 40 },
    };
    const juce::int64 total = 61112 + 72000;

    MixedKit()
    {
        const auto samples = temp.dir.getChildFile("samples");
        writeWav(samples.getChildFile("a.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 1.5), HOST_RATE,
                 [](int ch, juce::int64 i) { return noise(ch, i, 1); });
        writeWav(samples.getChildFile("b.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 1.0), HOST_RATE,
                 [](int ch, juce::int64 i) { return noise(ch, i, 2); });
        writeWav(samples.getChildFile("c48k.wav"), MIC_CHANNELS, 48000, 48000.0,
                 [](int ch, juce::int64 i) { return noise(ch, i, 3); });
        writeWav(samples.getChildFile("hh_closed.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 0.3), HOST_RATE,
                 [](int ch, juce::int64 i) { return noise(ch, i, 4); });
        writeWav(samples.getChildFile("hh_open.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 1.2), HOST_RATE,
                 [](int ch, juce::int64 i) { return noise(ch, i, 5); });

        kit = writeKit(temp.dir, { { "samples/a.wav", 36 },
                                   { "samples/b.wav", 38 },
                                   { "samples/c48k.wav", 40 },
                                   { "samples/hh_closed.wav", 42, 1 },
                                   { "samples/hh_open.wav", 46, 1 } }, 4);
    }

    /** Renders at 32-frame blocks, then requires 64, 512 and 1024 to match exactly. */
    void requireBlockSizeInvariant(RenderOptions options) const
    {
        options.blockSize = 32;
        const auto reference = render(kit, events, total, options);
        REQUIRE(reference.underruns == 0);
        REQUIRE(reference.numConverters == 1);   // one source rate differs from the host's
        requireNoAudioThreadHeapCalls(reference);

        for (const int blockSize : { 64, 512, 1024 })
        {
            options.blockSize = blockSize;
            const auto r = render(kit, events, total, options);
            INFO("block size " << blockSize << ": max difference from 32-frame blocks = "
                               << maxDifference(r.audio, reference.audio));
            REQUIRE(maxDifference(r.audio, reference.audio) == 0.0f);
            REQUIRE(r.underruns == 0);
        }
    }
};

} // namespace

TEST_CASE("Output is identical at every host block size", "[streaming][timing]")
{
    // On the 44.1 kHz host, c48k.wav is converted (preload at load, tail on the disk workers).
    MixedKit fixture;
    fixture.requireBlockSizeInvariant(RenderOptions{});
}

TEST_CASE("Output at another host rate is identical at every host block size", "[streaming][timing][resampler]")
{
    // On a 48 kHz host the four 44.1 kHz samples are converted and c48k.wav plays directly.
    MixedKit fixture;
    RenderOptions options;
    options.hostRate = 48000.0;

    SECTION("best tier (non-realtime)")
    {
        fixture.requireBlockSizeInvariant(options);
    }

    SECTION("realtime tier")
    {
        // Forced while rendering non-realtime, so nothing underruns. No cache: a cached hit
        // is the best tier, and whether a hit finds its entry filled depends on timing.
        options.tailQuality = TailQuality::realtime;
        options.cacheBudget = 0;
        fixture.requireBlockSizeInvariant(options);
    }
}

TEST_CASE("A note-on sounds at exactly its sample offset", "[timing]")
{
    TempDir temp;
    const auto samples = temp.dir.getChildFile("samples");
    // Short (preload-only) stereo hits: piece 36 sounds only on channel 0, piece 38 only on 1.
    writeWav(samples.getChildFile("left.wav"), 2, 2205, HOST_RATE,
             [](int ch, juce::int64) { return ch == 0 ? 0.5f : 0.0f; });
    writeWav(samples.getChildFile("right.wav"), 2, 2205, HOST_RATE,
             [](int ch, juce::int64) { return ch == 1 ? 0.5f : 0.0f; });
    const auto kit = writeKit(temp.dir, { { "samples/left.wav", 36 }, { "samples/right.wav", 38 } }, 16, 2);

    SECTION("one note mid-block")
    {
        const auto r = render(kit, { { 137, 36 } }, 1024, 512, false, false, 2);
        REQUIRE(firstNonZero(r.audio, 0) == 137);
    }

    SECTION("two notes in one block each land at their own offset")
    {
        for (const int blockSize : { 512, 64 })
        {
            const auto r = render(kit, { { 100, 36 }, { 300, 38 } }, 1024, blockSize, false, false, 2);
            INFO("block size " << blockSize);
            REQUIRE(firstNonZero(r.audio, 0) == 100);
            REQUIRE(firstNonZero(r.audio, 1) == 300);
        }
    }
}

TEST_CASE("A 40-hit burst plays every tail inside the fixed stream pool", "[streaming][burst]")
{
    TempDir temp;
    const auto samples = temp.dir.getChildFile("samples");
    std::vector<juce::AudioBuffer<float>> sources;
    for (int f = 0; f < 4; ++f)
    {
        const auto wav = samples.getChildFile("burst" + juce::String(f) + ".wav");
        writeWav(wav, MIC_CHANNELS, static_cast<int>(HOST_RATE), HOST_RATE,
                 [f](int ch, juce::int64 i) { return noise(ch, i, static_cast<juce::uint32>(10 + f)); });
        sources.push_back(readWav(wav));
    }

    constexpr int HITS = 40;
    std::vector<PieceSpec> pieces;
    std::vector<Event> events;
    for (int h = 0; h < HITS; ++h)
    {
        pieces.push_back({ "samples/burst" + juce::String(h % 4) + ".wav", 36 + h });
        events.push_back({ 50 + h * 37, 36 + h });   // a hit every 0.84 ms
    }
    const auto kit = writeKit(temp.dir, pieces, 64);
    const juce::int64 total = events.back().frame + static_cast<juce::int64>(HOST_RATE) + 1024;

    // Expected: every hit's whole sample, summed in trigger order (= voice-slot order).
    juce::AudioBuffer<float> expected(MIC_CHANNELS, static_cast<int>(total));
    expected.clear();
    const auto env = attackEnvelope(static_cast<int>(HOST_RATE));
    for (int h = 0; h < HITS; ++h)
        addHit(expected, sources[static_cast<size_t>(h % 4)], events[static_cast<size_t>(h)].frame, env);

    const auto r = render(kit, events, total, 256, /*nonRealtime*/ true);

    REQUIRE(r.maxActiveVoices == HITS);
    REQUIRE(r.poolBytesAtLoad > 0);
    REQUIRE(r.poolBytesAtEnd == r.poolBytesAtLoad);   // no growth: one fixed ring per voice slot
    REQUIRE(r.underruns == 0);
    INFO("max |rendered - expected| = " << maxDifference(r.audio, expected));
    REQUIRE(maxDifference(r.audio, expected) == 0.0f);
    requireNoAudioThreadHeapCalls(r);

    // Realtime, paced like a sound card. Whether the disk keeps up depends on the machine
    // (an idle debug build has no underruns), so assert what must hold regardless: late
    // data never shortens or drops a hit, and the pool doesn't grow.
    constexpr int BLOCK = 256;
    const auto rt = render(kit, events, total, BLOCK, /*nonRealtime*/ false, /*paceLikeSoundCard*/ true);
    INFO("realtime underruns: " << rt.underruns);
    REQUIRE(rt.poolBytesAtEnd == rt.poolBytesAtLoad);
    REQUIRE(rt.activeVoicesAfterBlock.size() == static_cast<size_t>((total + BLOCK - 1) / BLOCK));
    for (size_t b = 0; b < rt.activeVoicesAfterBlock.size(); ++b)
    {
        // A hit is still sounding after a block until the block that renders past its end.
        const juce::int64 blockEnd = juce::jmin(total, static_cast<juce::int64>(b + 1) * BLOCK);
        int sounding = 0;
        for (const auto& e : events)
            if (e.frame < blockEnd && e.frame + static_cast<juce::int64>(HOST_RATE) >= blockEnd)
                ++sounding;
        INFO("block " << b);
        REQUIRE(rt.activeVoicesAfterBlock[b] == sounding);
    }
    REQUIRE(rt.activeVoicesAfterBlock.back() == 0);
    if (rt.underruns == 0)
        REQUIRE(maxDifference(rt.audio, expected) == 0.0f);
}

TEST_CASE("MIDI note-off does not shorten a hit; a choke group still stops it", "[oneshot]")
{
    TempDir temp;
    const auto samples = temp.dir.getChildFile("samples");
    writeWav(samples.getChildFile("long.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 1.5), HOST_RATE,
             [](int ch, juce::int64 i) { return noise(ch, i, 21); });
    // Open hat sounds on channel 0 only, closed hat on channel 1 only.
    writeWav(samples.getChildFile("open.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 1.0), HOST_RATE,
             [](int ch, juce::int64 i) { return ch == 0 ? 0.25f + 0.1f * noise(ch, i, 22) : 0.0f; });
    writeWav(samples.getChildFile("closed.wav"), MIC_CHANNELS, static_cast<int>(HOST_RATE * 0.5), HOST_RATE,
             [](int ch, juce::int64 i) { return ch == 1 ? 0.25f + 0.1f * noise(ch, i, 23) : 0.0f; });
    const auto kit = writeKit(temp.dir, { { "samples/long.wav", 36 },
                                          { "samples/closed.wav", 42, 0 },
                                          { "samples/open.wav", 46, 0 } }, 32);

    SECTION("note-off")
    {
        const juce::int64 total = static_cast<juce::int64>(HOST_RATE * 1.6);
        const auto withoutOff = render(kit, { { 200, 36 } }, total, 512, true);
        const auto withOff    = render(kit, { { 200, 36 }, { 5000, 36, 0, true } }, total, 512, true);
        REQUIRE(maxDifference(withOff.audio, withoutOff.audio) == 0.0f);
        REQUIRE(firstNonZero(withOff.audio, 0) == 200);
    }

    SECTION("choke group")
    {
        const juce::int64 total = static_cast<juce::int64>(HOST_RATE * 1.1);
        const juce::int64 chokeAt = 10000;
        const auto open   = render(kit, { { 200, 46 } }, total, 512, true);
        const auto choked = render(kit, { { 200, 46 }, { chokeAt, 42 } }, total, 512, true);

        // Identical until the choke, then a 40 ms release to silence.
        for (int i = 0; i < chokeAt; ++i)
            REQUIRE(choked.audio.getSample(0, i) == open.audio.getSample(0, i));

        REQUIRE(choked.audio.getSample(0, static_cast<int>(chokeAt) + 10) != 0.0f);

        const int releaseEnd = static_cast<int>(chokeAt) + static_cast<int>(std::ceil(0.040 * HOST_RATE)) + 4;
        REQUIRE(choked.audio.getMagnitude(0, releaseEnd, static_cast<int>(total) - releaseEnd) == 0.0f);
        REQUIRE(open.audio.getMagnitude(0, releaseEnd, 1000) > 0.1f);   // unchoked keeps ringing

        // The closed hat itself plays on channel 1 from the choke onward.
        REQUIRE(firstNonZero(choked.audio, 1) == static_cast<int>(chokeAt));
    }
}

// ---------------------------------------------------------------------------
// Samples at another rate than the host's

namespace {

constexpr std::pair<double, double> UP { 44100.0, 48000.0 };     // source rate, host rate
constexpr std::pair<double, double> DOWN { 48000.0, 44100.0 };

} // namespace

TEST_CASE("A sample at another rate plays as its whole-sample conversion, bit for bit", "[streaming][resampler]")
{
    // Non-realtime, both parts are the best tier: the preload converted at load and the tail
    // converted on a disk worker. The converter is stateless, so together they are exactly
    // one conversion of the whole file.
    for (const auto& [sourceRate, hostRate] : { UP, DOWN })
    {
        TempDir temp;
        const auto wav = temp.dir.getChildFile("samples/long.wav");
        const int frames = static_cast<int>(sourceRate * 2.0) + 37;
        writeWav(wav, MIC_CHANNELS, frames, sourceRate, [](int ch, juce::int64 i) { return noise(ch, i, 31); });
        const auto kit = writeKit(temp.dir, { { "samples/long.wav", 36 } }, 64);
        const auto converted = convertWhole(readWav(wav), sourceRate, hostRate, flam::ConversionQuality::best);

        RenderOptions options;
        options.hostRate = hostRate;
        const juce::int64 at = 100, total = at + converted.getNumSamples() + 700;
        const auto r = render(kit, { { at, 36 } }, total, options);

        INFO(sourceRate << " Hz sample on a " << hostRate << " Hz host");
        REQUIRE(r.numConverters == 1);
        REQUIRE(maxDifference(r.audio, expectedHit(converted, at, total, hostRate)) == 0.0f);
        REQUIRE(r.underruns == 0);
        requireNoAudioThreadHeapCalls(r);
    }
}

TEST_CASE("The preload/tail seam is continuous when the tail is the realtime tier", "[streaming][resampler][seam]")
{
    // A 1 kHz sine at 0.5: a dropped or repeated frame at the seam moves the output by up
    // to 0.5 * 2 pi * 1 kHz / rate (about 0.065) and a gap by 0.5, while on a steady sine
    // the two tiers differ by about 1e-6. (They differ by more at the file's abrupt end,
    // which has energy up to Nyquist, so the bound is checked around the seam.) The preload
    // is the best tier; a realtime tail starts on the best tier and crossfades to the
    // realtime tier over SEAM_FRAMES.
    for (const auto& [sourceRate, hostRate] : { UP, DOWN })
    {
        TempDir temp;
        const auto wav = temp.dir.getChildFile("samples/sine.wav");
        const int frames = static_cast<int>(sourceRate);
        writeWav(wav, 2, frames, sourceRate, fadedSine(1000.0, sourceRate, frames, 0));
        const auto kit = writeKit(temp.dir, { { "samples/sine.wav", 36 } }, 16, 2);
        const auto source = readWav(wav);
        const auto best = convertWhole(source, sourceRate, hostRate, flam::ConversionQuality::best);
        const auto realtime = convertWhole(source, sourceRate, hostRate, flam::ConversionQuality::realtime);
        const int hostFrames = best.getNumSamples();

        RenderOptions options;
        options.hostRate = hostRate;
        options.numChannels = 2;
        options.tailQuality = TailQuality::realtime;   // the realtime tier, rendered without underruns
        options.cacheBudget = 0;
        const juce::int64 at = 100, total = at + hostFrames + 512;
        const auto r = render(kit, { { at, 36 } }, total, options);

        const auto env = attackEnvelope(hostFrames, hostRate);
        const int seam = flam::SampleStreamingManager::getPreloadSamples(hostRate);
        const int seamEnd = seam + flam::SampleStreamingManager::SEAM_FRAMES;
        float worstVsBest = 0.0f, tierGap = 0.0f;
        int preloadMismatches = 0, tailMismatches = 0, blendOutside = 0;
        for (int ch = 0; ch < 2; ++ch)
            for (int h = 0; h < hostFrames; ++h)
            {
                const float got = r.audio.getSample(ch, static_cast<int>(at) + h);
                const float b = best.getSample(ch, h) * env[static_cast<size_t>(h)];
                const float t = realtime.getSample(ch, h) * env[static_cast<size_t>(h)];
                if (h >= seam - 2048 && h < seamEnd + 2048)
                {
                    worstVsBest = juce::jmax(worstVsBest, std::abs(got - b));
                    tierGap = juce::jmax(tierGap, std::abs(t - b));
                }
                if (h < seam && got != b)
                    ++preloadMismatches;
                else if (h >= seamEnd && got != t)
                    ++tailMismatches;
                else if (h >= seam && h < seamEnd && std::abs(got - b) > std::abs(t - b) + 1.0e-7f)
                    ++blendOutside;   // a blend lies between the tiers
            }

        INFO(sourceRate << " Hz sample on a " << hostRate << " Hz host: worst |out - best| = " << worstVsBest
                        << ", tiers differ by up to " << tierGap);
        REQUIRE(r.underruns == 0);
        REQUIRE(tierGap > 0.0f);              // the tail really is the other tier
        REQUIRE(preloadMismatches == 0);      // [0, seam): the preload, exactly
        REQUIRE(tailMismatches == 0);         // past the crossfade: the realtime tier, exactly
        REQUIRE(blendOutside == 0);
        REQUIRE(worstVsBest < 1.0e-4f);       // no click, gap, or dropped or repeated frame
        REQUIRE(r.audio.getMagnitude(static_cast<int>(at) + hostFrames, static_cast<int>(total - at) - hostFrames) == 0.0f);
    }
}

TEST_CASE("A converted sample lasts exactly its length in host frames and ends cleanly", "[streaming][resampler]")
{
    // 3000 source frames are 3266 host frames, inside the 4800-frame preload; 57331 are
    // 62402, streamed. Both fade out over their last 10 ms. The hits end mid-block.
    TempDir temp;
    const auto [sourceRate, hostRate] = UP;
    struct Piece { const char* file; int note; int frames; juce::int64 hostFrames; };
    const Piece pieces[] { { "samples/short.wav", 36, 3000, 3266 }, { "samples/long.wav", 38, 57331, 62402 } };
    std::vector<PieceSpec> specs;
    for (const auto& p : pieces)
    {
        writeWav(temp.dir.getChildFile(p.file), 2, p.frames, sourceRate, fadedSine(997.0, sourceRate, p.frames, 441));
        specs.push_back({ p.file, p.note });
    }
    const auto kit = writeKit(temp.dir, specs, 16, 2);

    for (const auto& p : pieces)
        for (const int blockSize : { 512, 100 })
        {
            const auto converted = convertWhole(readWav(temp.dir.getChildFile(p.file)), sourceRate, hostRate,
                                                flam::ConversionQuality::best);
            REQUIRE(converted.getNumSamples() == p.hostFrames);   // ceil(frames * 160 / 147)

            RenderOptions options;
            options.hostRate = hostRate;
            options.numChannels = 2;
            options.blockSize = blockSize;
            const juce::int64 at = 77, end = at + p.hostFrames, total = end + 3 * blockSize + 13;
            const auto r = render(kit, { { at, p.note } }, total, options);

            INFO(p.file << ", block size " << blockSize);
            REQUIRE(maxDifference(r.audio, expectedHit(converted, at, total, hostRate)) == 0.0f);
            REQUIRE(r.audio.getMagnitude(static_cast<int>(end), static_cast<int>(total - end)) == 0.0f);
            for (int ch = 0; ch < 2; ++ch)   // the last frame played is near zero: no click
                REQUIRE(std::abs(r.audio.getSample(ch, static_cast<int>(end) - 1)) < 0.01f);

            // The voice frees itself once it has played its last frame.
            for (size_t b = 0; b < r.activeVoicesAfterBlock.size(); ++b)
            {
                const juce::int64 blockEnd = juce::jmin(total, static_cast<juce::int64>(b + 1) * blockSize);
                INFO("block " << b);
                if (blockEnd > at && blockEnd < end)
                    REQUIRE(r.activeVoicesAfterBlock[b] == 1);
                else if (blockEnd > end)
                    REQUIRE(r.activeVoicesAfterBlock[b] == 0);
            }
            REQUIRE(r.underruns == 0);
        }
}

TEST_CASE("Realtime streaming of a converted sample keeps up when paced like a sound card", "[streaming][realtime][resampler]")
{
    // 2.5 s, 13 channels, 44.1 kHz on a 48 kHz host: the realtime tier, converted on the
    // disk workers while the render loop sleeps like a sound card's callback.
    TempDir temp;
    writeWav(temp.dir.getChildFile("samples/long.wav"), MIC_CHANNELS, LONG_FRAMES, HOST_RATE,
             [](int ch, juce::int64 i) { return noise(ch, i, 7); });
    const auto kit = writeKit(temp.dir, { { "samples/long.wav", 36 } }, 64);
    const juce::int64 at = 100, total = at + static_cast<juce::int64>(2.5 * 48000.0) + 1024;

    // The reference: the same tier rendered non-realtime (the seam test ties that tier to
    // the converter).
    RenderOptions options;
    options.hostRate = 48000.0;
    options.tailQuality = TailQuality::realtime;
    options.cacheBudget = 0;
    const auto reference = render(kit, { { at, 36 } }, total, options);
    REQUIRE(reference.underruns == 0);

    options.nonRealtime = false;
    options.paceLikeSoundCard = true;
    options.tailQuality = TailQuality::automatic;   // realtime, because the render is
    requirePacedRenderKeepsUp([&] { return render(kit, { { at, 36 } }, total, options); }, reference.audio);
}

TEST_CASE("Changing the host rate rebuilds the preloads: right pitch, nothing stale", "[streaming][resampler][rate]")
{
    // Note 36: a 1 kHz sine at 44.1 kHz on channel 0. Note 38: a 1 kHz sine at 48 kHz on
    // channel 1. Each rate converts one of them and plays the other directly.
    TempDir temp;
    writeWav(temp.dir.getChildFile("samples/s44.wav"), 2, 44100, 44100.0, fadedSine(1000.0, 44100.0, 44100, 441, 0));
    writeWav(temp.dir.getChildFile("samples/s48.wav"), 2, 48000, 48000.0, fadedSine(1000.0, 48000.0, 48000, 480, 1));
    const auto kit = writeKit(temp.dir, { { "samples/s44.wav", 36 }, { "samples/s48.wav", 38 } }, 16, 2);
    const std::vector<Event> events { { 50, 36 }, { 50, 38 } };
    auto totalAt = [](double rate) { return static_cast<juce::int64>(rate * 1.1); };

    // What a fresh engine plays at each rate, and that both pieces sound at 1 kHz in it.
    auto fresh = [&](double rate)
    {
        RenderOptions options;
        options.hostRate = rate;
        options.numChannels = 2;
        auto audio = render(kit, events, totalAt(rate), options).audio;
        for (int ch = 0; ch < 2; ++ch)
        {
            INFO("fresh engine at " << rate << " Hz, channel " << ch);
            REQUIRE(std::abs(measureFrequency(audio, ch, 1000, static_cast<int>(rate * 0.5), rate) - 1000.0) < 0.1);
        }
        return audio;
    };
    const auto fresh44 = fresh(44100.0), fresh48 = fresh(48000.0);

    RenderOptions options;
    options.hostRate = 44100.0;
    options.numChannels = 2;
    Rig rig(options);
    rig.load(kit);
    REQUIRE(maxDifference(rig.play(events, totalAt(44100.0)), fresh44) == 0.0f);

    // To 48 kHz, and render straight away, as a bounce at a new rate does: the first block
    // waits for the rebuild (holding no lock), so both hits play, from the new preloads.
    const auto waitsBefore = flam::rtprobe::blockingWaits.load();
    rig.prepare(48000.0);
    const bool rebuilding = !rig.engine.isKitLoaded();
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);
    REQUIRE(rig.engine.getKitWaitTimeoutCount() == 0);
    if (rebuilding)
        REQUIRE(flam::rtprobe::blockingWaits.load() > waitsBefore);   // it did wait
    else
        WARN("the rebuild finished before the first block: the wait wasn't exercised this run");
    REQUIRE(rig.engine.getVoiceManager()->getPreloadRate() == 48000.0);
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);

    // Real time, a note during a rebuild is dropped (nothing waits, nothing plays at the
    // old pitch), or, if the rebuild has finished, plays in step: every frame is the fresh
    // engine's or silence (a dropped note, or data the disk delivered late).
    rig.engine.setNonRealtime(false);
    rig.streamer().setTailQuality(TailQuality::best);   // the tier fresh48's tail used
    rig.prepare(44100.0);
    rig.prepare(48000.0);
    const auto realtimeWaits = flam::rtprobe::blockingWaits.load();
    const auto duringRebuild = rig.play(events, totalAt(48000.0));
    REQUIRE(flam::rtprobe::blockingWaits.load() == realtimeWaits);
    long long misplaced = 0;
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < duringRebuild.getNumSamples(); ++i)
        {
            const float got = duringRebuild.getSample(ch, i);
            if (got != 0.0f && got != fresh48.getSample(ch, i))
                ++misplaced;
        }
    REQUIRE(misplaced == 0);
    rig.engine.waitForKitLoaded();
    rig.engine.setNonRealtime(true);
    rig.streamer().setTailQuality(TailQuality::automatic);

    // Cache the converted piece at 48 kHz (the rate change emptied the cache; two hits
    // make a candidate), and play it from the cache. Wait for it to be listed: `fills`
    // also counts what the earlier 48 kHz plays cached before the rate change emptied it.
    REQUIRE(rig.cache().entries == 0);
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);
    REQUIRE(waitFor([&] { return rig.cache().entries >= 1; }));
    const auto hitsBefore = rig.cache().hits;
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);
    REQUIRE(rig.cache().hits == hitsBefore + 1);

    // Back to 44.1 kHz: the 48 kHz conversions (preloads and cache) are gone.
    rig.prepare(44100.0);
    rig.engine.waitForKitLoaded();
    REQUIRE(rig.engine.getVoiceManager()->getPreloadRate() == 44100.0);
    REQUIRE(rig.cache().bytes == 0);
    REQUIRE(maxDifference(rig.play(events, totalAt(44100.0)), fresh44) == 0.0f);

    // And to 48 kHz once more, from nothing cached.
    rig.prepare(48000.0);
    rig.engine.waitForKitLoaded();
    REQUIRE(maxDifference(rig.play(events, totalAt(48000.0)), fresh48) == 0.0f);

    if (flamtest::allocationCountingAvailable())
        REQUIRE(rig.heapCalls == 0);
}

namespace {

/** Stereo, 1 s, 44.1 kHz: A (note 36) sounds on channel 0 only, B to E (notes 38 to 41)
 *  on channel 1 only. On a 48 kHz host each converts to 48000 x 2 frames: one cache entry
 *  is 384000 bytes. */
struct CacheKit
{
    static constexpr double HOST = 48000.0;
    static constexpr juce::int64 HOST_FRAMES = 48000;
    static constexpr size_t ENTRY_BYTES = static_cast<size_t>(HOST_FRAMES) * 2 * sizeof(float);

    TempDir temp;
    juce::File kit;
    juce::AudioBuffer<float> convertedA;

    CacheKit()
    {
        std::vector<PieceSpec> pieces;
        for (int p = 0; p < 5; ++p)
        {
            const juce::String file = "samples/p" + juce::String(p) + ".wav";
            const int channel = p == 0 ? 0 : 1;
            writeWav(temp.dir.getChildFile(file), 2, 44100, 44100.0,
                     [p, channel](int ch, juce::int64 i)
                     { return ch == channel ? noise(ch, i, static_cast<juce::uint32>(41 + p)) : 0.0f; });
            pieces.push_back({ file, p == 0 ? 36 : 37 + p });
        }
        kit = writeKit(temp.dir, pieces, 16, 2);
        convertedA = convertWhole(readWav(temp.dir.getChildFile("samples/p0.wav")), 44100.0, HOST,
                                  flam::ConversionQuality::best);
        REQUIRE(convertedA.getNumSamples() == HOST_FRAMES);
    }

    static RenderOptions options(size_t budget = flam::ConvertedSampleCache::DEFAULT_BUDGET_BYTES)
    {
        RenderOptions o;
        o.hostRate = HOST;
        o.numChannels = 2;
        o.cacheBudget = budget;
        return o;
    }
};

} // namespace

TEST_CASE("Repeated hits on a converted sample are served from the cache", "[streaming][resampler][cache]")
{
    CacheKit fixture;
    Rig rig(CacheKit::options());
    rig.load(fixture.kit);
    const juce::int64 total = CacheKit::HOST_FRAMES + 1024;
    const auto expected = expectedHit(fixture.convertedA, 0, total, CacheKit::HOST);

    // Two hits make it a candidate; a disk worker converts it whole in the background.
    const auto first = rig.play({ { 0, 36 } }, total);
    REQUIRE(maxDifference(first, expected) == 0.0f);
    rig.play({ { 0, 36 } }, total);
    REQUIRE(waitFor([&] { return rig.cache().fills >= 1; }));

    const auto cached = rig.cache();
    REQUIRE(cached.entries == 1);
    REQUIRE(cached.bytes == CacheKit::ENTRY_BYTES);
    REQUIRE(cached.bytes <= cached.budget);

    // The third hit plays from RAM: no stream, nothing read from disk, the same audio.
    const auto framesRead = rig.streamer().getSourceFramesRead();
    const auto third = rig.play({ { 0, 36 } }, total);
    REQUIRE(rig.cache().hits == cached.hits + 1);
    REQUIRE(rig.streamer().getSourceFramesRead() == framesRead);
    REQUIRE(maxDifference(third, expected) == 0.0f);

    if (flamtest::allocationCountingAvailable())
        REQUIRE(rig.heapCalls == 0);
}

TEST_CASE("The cache stays within budget, and evicting an entry a voice plays is safe", "[streaming][resampler][cache]")
{
    // Room for four entries. A is cached and its third hit plays from the entry. While it
    // plays, B to E get three hits each and are cached; E, the most recently hit, evicts
    // A (as many hits, least recently hit). A keeps playing from its evicted entry, which
    // is freed once the voice ends.
    CacheKit fixture;
    const size_t budget = 4 * CacheKit::ENTRY_BYTES;
    Rig rig(CacheKit::options(budget));
    rig.load(fixture.kit);
    const juce::int64 total = CacheKit::HOST_FRAMES + 1024;

    auto requireWithinBudget = [&]
    {
        const auto s = rig.cache();
        INFO("cache: " << s.bytes << " of " << s.budget << " bytes, " << s.entries << " entries, "
                       << s.retired << " retired");
        REQUIRE(s.bytes <= budget);
        REQUIRE(s.entries <= 4);
    };

    rig.play({ { 0, 36 } }, total);
    rig.play({ { 0, 36 } }, total);
    REQUIRE(waitFor([&] { return rig.cache().fills >= 1; }));
    requireWithinBudget();

    // A, from the cache. Everything rendered from here on is concatenated: channel 0 must
    // be exactly A's one hit.
    juce::AudioBuffer<float> heard(2, static_cast<int>(total));
    int pos = 0;
    auto append = [&](const juce::AudioBuffer<float>& block)
    {
        for (int ch = 0; ch < 2; ++ch)
            heard.copyFrom(ch, pos, block, ch, 0, block.getNumSamples());
        pos += block.getNumSamples();
    };
    append(rig.play({ { 0, 36 } }, 4096));
    REQUIRE(rig.cache().hits == 1);

    uint64_t fills = 1;
    for (int note = 38; note <= 41; ++note)
    {
        append(rig.play({ { 0, note }, { 64, note }, { 128, note } }, 1024));
        INFO("note " << note);
        REQUIRE(waitFor([&] { return rig.cache().fills >= fills + 1; }));
        ++fills;
        requireWithinBudget();
    }

    const auto afterE = rig.cache();
    REQUIRE(afterE.retired == 1);           // A: evicted, still playing
    REQUIRE(afterE.evictions >= 1);

    append(rig.play({}, total - pos));
    const auto expected = expectedHit(fixture.convertedA, 0, total, CacheKit::HOST);
    float worst = 0.0f;
    for (int i = 0; i < static_cast<int>(total); ++i)
        worst = juce::jmax(worst, std::abs(heard.getSample(0, i) - expected.getSample(0, i)));
    REQUIRE(worst == 0.0f);

    REQUIRE(waitFor([&] { return rig.cache().retired == 0; }));   // freed once A ended
    requireWithinBudget();

    if (flamtest::allocationCountingAvailable())
        REQUIRE(rig.heapCalls == 0);
}

// ---------------------------------------------------------------------------
// Kit lifecycle under load, readiness, bounded waits, files

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/** The render-path probe counters (Source/Core/RealtimeProbe.h) since construction. */
struct Probes
{
    uint64_t waits = flam::rtprobe::blockingWaits.load();
    uint64_t opens = flam::rtprobe::fileOpens.load();

    uint64_t waitsSince() const { return flam::rtprobe::blockingWaits.load() - waits; }
    uint64_t opensSince() const { return flam::rtprobe::fileOpens.load() - opens; }
};

/** `count` stereo pieces on notes firstNote.., each its own file of `frames` frames at
 *  `rate`, sounding fn(piece, channel, frame). */
struct PiecesKit
{
    TempDir temp;
    juce::File kit;
    std::vector<juce::File> files;
    std::vector<juce::AudioBuffer<float>> sources;

    PiecesKit(int count, int firstNote, int frames, double rate, int maxPolyphony,
              const std::function<float(int, int, juce::int64)>& fn)
    {
        std::vector<PieceSpec> specs;
        for (int p = 0; p < count; ++p)
        {
            const juce::String name = "samples/p" + juce::String(p) + ".wav";
            const auto file = temp.dir.getChildFile(name);
            writeWav(file, 2, frames, rate, [&fn, p](int ch, juce::int64 i) { return fn(p, ch, i); });
            files.push_back(file);
            sources.push_back(readWav(file));
            specs.push_back({ name, firstNote + p });
        }
        kit = writeKit(temp.dir, specs, maxPolyphony, 2);
    }
};

/** Open file descriptors of this process (Linux), or -1. */
int countOpenFds()
{
   #if JUCE_LINUX
    int n = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec))
        ++n;
    return ec ? -1 : n;
   #else
    return -1;
   #endif
}

} // namespace

TEST_CASE("Cache: a fill published after unpublishAll() is dropped, and reset() unlists everything", "[cache]")
{
    // Driven directly, one step at a time, as the threads interleave: the consumer side
    // under the lock, the maintenance side (worker 0) without it.
    juce::SpinLock lock;
    flam::ConvertedSampleCache cache(lock);
    flam::SampleLayer layer;
    auto hit = [&]
    {
        const juce::SpinLock::ScopedLockType consumer(lock);
        return cache.acquire(layer, 44100.0, 1000, 2);
    };

    REQUIRE(hit() == nullptr);
    REQUIRE(hit() == nullptr);   // two hits: a candidate
    cache.maintain();
    auto* entry = cache.nextFill();
    REQUIRE(entry != nullptr);
    entry->filled = 1000;

    SECTION("the kit changes between the fill and its publish (the reviewer's sequence)")
    {
        {
            const juce::SpinLock::ScopedLockType consumer(lock);
            cache.unpublishAll();          // loadKit, under voiceLock
        }
        REQUIRE(cache.publish(entry));     // worker 0, same pass: dropped, not listed
        REQUIRE(cache.getStats().entries == 0);
        cache.reset();                     // retiring the old kit frees every entry
        REQUIRE(hit() == nullptr);         // nothing freed can be found
        REQUIRE(cache.getStats().bytes == 0);
    }

    SECTION("reset() of a cache with a published entry unlists it before freeing it")
    {
        REQUIRE(cache.publish(entry));
        REQUIRE(cache.getStats().entries == 1);
        const auto* found = hit();
        REQUIRE(found == entry);
        {
            const juce::SpinLock::ScopedLockType consumer(lock);
            cache.release(found);
        }
        cache.reset();
        REQUIRE(hit() == nullptr);
        REQUIRE(cache.getStats().entries == 0);
        REQUIRE(cache.getStats().bytes == 0);
    }
}

TEST_CASE("Kit loads, clears and rate changes while notes play and the cache fills", "[streaming][stress]")
{
    // For the sanitizers (ASan: nothing freed is read; TSan: no data race) and for
    // deadlocks. A kit thread loads and clears the kit, a pad thread triggers notes, and
    // the render thread changes rate between blocks and alternates real-time and
    // non-realtime blocks, all at once, while the cache admits, fills, publishes and is
    // retired. (Eviction under load is the budget test's job: every change here empties
    // the cache before it is full.)
    CacheKit fixture;
    auto options = CacheKit::options(4 * CacheKit::ENTRY_BYTES);
    options.blockSize = 256;
    Rig rig(options);
    rig.engine.setNonRealtimeKitWaitMs(50);
    rig.load(fixture.kit);
    const auto statsBefore = rig.cache();

    std::atomic<bool> stop{ false }, quiet{ false };
    std::atomic<int> loads{ 0 }, clears{ 0 }, quietSpells{ 0 };
    std::atomic<double> hostRate{ CacheKit::HOST };
    std::thread kitThread([&]
    {
        juce::Random random(3);
        for (int i = 0; !stop.load(); ++i)
        {
            // At the kit's own rate (44.1 kHz) nothing converts, so there is nothing to wait for.
            const bool settle = i % 4 == 3 && hostRate.load() != 44100.0;
            if (!settle && random.nextInt(5) == 0)
            {
                rig.engine.clearKit();
                ++clears;
            }
            else
            {
                rig.engine.loadKit(fixture.kit);
                ++loads;
            }
            if (settle)
            {
                // Quiet (no load, clear, rate change or pad hit, and one hit round) until the
                // cache fills and publishes, however slow the sanitizer makes loading and
                // converting; the next change then retires what it holds.
                const auto fills = rig.cache().fills;
                const auto since = Clock::now();
                ++quietSpells;
                quiet.store(true);
                while (!stop.load() && rig.cache().fills == fills && msSince(since) < 4000.0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                quiet.store(false);
            }
            else
            {
                // Mid-load, mid-fill: a few milliseconds.
                std::this_thread::sleep_for(std::chrono::milliseconds(2 + random.nextInt(10)));
            }
        }
    });
    std::thread padThread([&]
    {
        juce::Random random(5);
        while (!stop.load())
        {
            // Not while quiet: worker 0 converts for the cache only when no ring needs data.
            if (!quiet.load())
                rig.engine.triggerNote(random.nextBool() ? 36 : 38 + random.nextInt(4), 1.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1 + random.nextInt(40)));
        }
    });

    const double rates[] { 48000.0, 32000.0, 48000.0, 44100.0 };
    const std::vector<Event> hits { { 0, 36 }, { 16, 36 }, { 32, 38 }, { 64, 39 }, { 96, 40 }, { 128, 41 } };
    const auto start = Clock::now();
    auto lastPrepare = start;
    int rounds = 0, prepares = 0, hitSpell = -1;
    auto fillsSoFar = [&] { return rig.cache().fills - statsBefore.fills; };
    while ((prepares < 8 || fillsSoFar() < 3 || msSince(start) < 2000.0) && msSince(start) < 40000.0)
    {
        if (msSince(lastPrepare) >= 300.0 && !quiet.load())   // a rate change now and then, mid-hit
        {
            hostRate.store(rates[prepares % 4]);
            rig.prepare(rates[prepares++ % 4]);
            lastPrepare = Clock::now();
        }
        // Hits every 16th round; their 1 s rings end within the 16, and the pause after
        // leaves the workers without a ring to fill, which is when worker 0 converts for
        // the cache. While quiet, one hit round once the kit is ready (note 36 sounds twice:
        // a candidate), then none, so worker 0 has the time to convert it however slowly.
        bool hitRound = rounds % 16 == 0;
        if (quiet.load())
        {
            const int spell = quietSpells.load();
            hitRound = hitRound && hitSpell != spell && rig.engine.isKitLoaded();
            if (hitRound)
                hitSpell = spell;
        }
        rig.engine.setNonRealtime(rounds % 2 == 0);
        rig.play(hitRound ? hits : std::vector<Event>{}, 4096);
        if (rounds % 16 == 15)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ++rounds;
    }
    stop.store(true);
    kitThread.join();
    padThread.join();

    const auto during = rig.cache();
    INFO(rounds << " render rounds, " << prepares << " rate changes, " << loads.load() << " loads, "
                << clears.load() << " clears; cache: "
                << during.fills - statsBefore.fills << " fills, " << during.evictions - statsBefore.evictions
                << " evictions, " << during.hits - statsBefore.hits << " hits; "
                << rig.engine.getKitWaitTimeoutCount() << " kit-wait timeouts, "
                << rig.engine.getDroppedControlCount() << " pad hits dropped");
    REQUIRE(prepares >= 8);
    REQUIRE(during.fills > statsBefore.fills);   // the cache did fill between the changes

    // Settled, the kit plays exactly: from the converted preload, then from the cache.
    rig.prepare(48000.0);
    rig.load(fixture.kit);
    rig.engine.setNonRealtime(true);
    const juce::int64 total = CacheKit::HOST_FRAMES + 1024;
    const auto expected = expectedHit(fixture.convertedA, 0, total, CacheKit::HOST);
    REQUIRE(maxDifference(rig.play({ { 0, 36 } }, total), expected) == 0.0f);
    const auto fills = rig.cache().fills;
    rig.play({ { 0, 36 } }, total);
    REQUIRE(waitFor([&] { return rig.cache().fills > fills; }));
    const auto cacheHits = rig.cache().hits;
    REQUIRE(maxDifference(rig.play({ { 0, 36 } }, total), expected) == 0.0f);
    REQUIRE(rig.cache().hits == cacheHits + 1);
}

TEST_CASE("isKitLoaded() never reads true while a load or rate rebuild is pending", "[streaming][rate][kit]")
{
    CacheKit fixture;   // 44.1 kHz files: every rate below converts, so each change rebuilds
    Rig rig(CacheKit::options());
    rig.load(fixture.kit);
    const auto* vm = rig.engine.getVoiceManager();

    // The ready generation grows once per load and per rebuild; a same-rate prepareToPlay
    // asks for nothing.
    auto generation = rig.engine.getKitReadyGeneration();
    rig.engine.loadKit(fixture.kit);
    rig.engine.waitForKitLoaded();
    REQUIRE(rig.engine.getKitReadyGeneration() == generation + 1);
    generation = rig.engine.getKitReadyGeneration();
    rig.prepare(32000.0);
    rig.engine.waitForKitLoaded();
    REQUIRE(rig.engine.getKitReadyGeneration() == generation + 1);
    REQUIRE(vm->getPreloadRate() == 32000.0);
    rig.prepare(32000.0);
    REQUIRE(rig.engine.isKitLoaded());
    REQUIRE(rig.engine.getKitReadyGeneration() == generation + 1);

    // The preload rate is 0 only while a load or rebuild is pending (no clearKit here),
    // and the generation grows when the last pending request ends. So isKitLoaded() read
    // true between two zero preload rates of one generation means it was true while a
    // request was pending.
    std::atomic<bool> stop{ false };
    std::atomic<long long> samples{ 0 }, pendingSeen{ 0 }, violations{ 0 };
    std::thread watcher([&]
    {
        while (!stop.load(std::memory_order_relaxed))
        {
            const auto g1 = vm->getKitReadyGeneration();
            const auto r1 = vm->getPreloadRate();
            const bool loaded = vm->isKitLoaded();
            const auto r2 = vm->getPreloadRate();
            const auto g2 = vm->getKitReadyGeneration();
            ++samples;
            if (r1 == 0.0 && r2 == 0.0 && g1 == g2)
            {
                ++pendingSeen;
                if (loaded)
                    ++violations;
            }
        }
    });
    for (int i = 0; i < 40; ++i)
    {
        if (i % 5 == 4)
            rig.engine.loadKit(fixture.kit);
        else
            rig.prepare(i % 2 == 0 ? 48000.0 : 32000.0);
        if (i % 3 == 2)
            juce::Thread::sleep(2);   // let some rebuilds finish, cancel others
    }
    rig.engine.waitForKitLoaded();
    stop.store(true);
    watcher.join();

    INFO(samples.load() << " samples, " << pendingSeen.load() << " while a request was pending");
    REQUIRE(violations.load() == 0);
    REQUIRE(pendingSeen.load() > 0);
    REQUIRE(vm->getPreloadRate() == rig.options.hostRate);
}

TEST_CASE("A non-realtime block waits for a kit load in progress, once per request, never in real time", "[streaming][kit]")
{
    LongSampleKit fixture;
    const juce::int64 total = LONG_FRAMES + 1024;
    const auto expected = fixture.expected(0, total);
    Rig rig(RenderOptions{});
    REQUIRE(rig.engine.getNonRealtimeKitWaitMs() == flam::VoiceManager::KIT_WAIT_TIMEOUT_MS);

    SECTION("loadKit, then render at once (the CLI does): the first note plays")
    {
        rig.engine.loadKit(fixture.kit);   // no waitForKitLoaded()
        REQUIRE(maxDifference(rig.play({ { 0, 36 } }, total), expected) == 0.0f);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 0);
    }

    SECTION("a request that ends while the block waits")
    {
        rig.load(fixture.kit);
        auto request = rig.engine.getVoiceManager()->beginKitRequest();
        REQUIRE_FALSE(rig.engine.isKitLoaded());
        std::thread finisher([&request]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            request.end();
        });
        const Probes probes;
        const auto start = Clock::now();
        const auto audio = rig.play({ { 0, 36 } }, total);
        const double elapsed = msSince(start);
        finisher.join();

        REQUIRE(elapsed >= 90.0);
        REQUIRE(probes.waitsSince() >= 1);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 0);
        REQUIRE(maxDifference(audio, expected) == 0.0f);
    }

    SECTION("a request that never ends: one timeout, then no waiting until the next request")
    {
        rig.load(fixture.kit);
        rig.engine.setNonRealtimeKitWaitMs(50);
        auto* vm = rig.engine.getVoiceManager();
        auto first = vm->beginKitRequest();

        auto start = Clock::now();
        rig.play({}, 512);
        REQUIRE(msSince(start) >= 45.0);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 1);

        const Probes afterGiveUp;
        rig.play({}, 16 * 512);
        REQUIRE(afterGiveUp.waitsSince() == 0);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 1);

        auto second = vm->beginKitRequest();   // a new load: worth waiting for again
        start = Clock::now();
        rig.play({}, 512);
        REQUIRE(msSince(start) >= 45.0);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 2);

        first.end();
        second.end();
        REQUIRE(rig.engine.isKitLoaded());
        REQUIRE(maxDifference(rig.play({ { 0, 36 } }, total), expected) == 0.0f);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 2);
    }

    SECTION("0 disables the wait (the plugin waits itself)")
    {
        rig.load(fixture.kit);
        rig.engine.setNonRealtimeKitWaitMs(0);
        REQUIRE(rig.engine.getNonRealtimeKitWaitMs() == 0);
        auto request = rig.engine.getVoiceManager()->beginKitRequest();
        const Probes probes;
        rig.play({}, 4096);
        REQUIRE(probes.waitsSince() == 0);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 0);
    }

    SECTION("real time never waits for a kit")
    {
        rig.load(fixture.kit);
        rig.engine.setNonRealtime(false);
        auto request = rig.engine.getVoiceManager()->beginKitRequest();
        const Probes probes;
        rig.play({ { 0, 36 } }, total);
        REQUIRE(probes.waitsSince() == 0);
        REQUIRE(probes.opensSince() == 0);
        REQUIRE(rig.engine.getKitWaitTimeoutCount() == 0);
    }
}

TEST_CASE("Probe: real-time rendering never blocks or opens a file", "[streaming][realtime][probe]")
{
    // The probe itself: counted only on a thread inside a render scope.
    {
        const Probes probes;
        FLAM_RT_BLOCKING_WAIT();
        FLAM_RT_FILE_OPEN();
        REQUIRE(probes.waitsSince() == 0);
        REQUIRE(probes.opensSince() == 0);
        {
            FLAM_RT_RENDER_SCOPE();
            FLAM_RT_BLOCKING_WAIT();
            FLAM_RT_FILE_OPEN();
        }
        REQUIRE(probes.waitsSince() == 1);
        REQUIRE(probes.opensSince() == 1);
    }

    SECTION("matched rate: streaming, with the disk keeping up and stalled")
    {
        LongSampleKit fixture;
        RenderOptions options;
        options.blockSize = 64;
        options.nonRealtime = false;
        Rig rig(options);
        rig.load(fixture.kit);

        const Probes probes;
        rig.play({ { 100, 36 } }, LONG_FRAMES + 1024);
        rig.streamer().setWorkersPaused(true);
        rig.play({ { 100, 36 } }, LONG_FRAMES + 1024);   // certain underruns
        rig.streamer().setWorkersPaused(false);
        REQUIRE(rig.engine.getStreamUnderrunCount() > 0);
        REQUIRE(probes.waitsSince() == 0);
        REQUIRE(probes.opensSince() == 0);
    }

    SECTION("converted: streamed, then from the cache")
    {
        CacheKit fixture;
        auto options = CacheKit::options();
        options.nonRealtime = false;
        Rig rig(options);
        rig.load(fixture.kit);

        const Probes probes;
        const juce::int64 total = CacheKit::HOST_FRAMES + 1024;
        rig.play({ { 0, 36 } }, total);
        rig.play({ { 0, 36 } }, total);
        REQUIRE(waitFor([&] { return rig.cache().fills >= 1; }));
        const auto hits = rig.cache().hits;
        rig.play({ { 0, 36 } }, total);
        REQUIRE(rig.cache().hits == hits + 1);
        REQUIRE(probes.waitsSince() == 0);
        REQUIRE(probes.opensSince() == 0);
    }
}

TEST_CASE("A stalled disk costs a non-realtime block one deadline, however many voices wait", "[streaming][deadline]")
{
    // Four voices reach the end of their preloads in the same block while the disk workers
    // start nothing. The block waits once, to its deadline; the other voices give up at
    // the same deadline, and no later block waits for those streams again.
    PiecesKit fixture(4, 36, 44100, HOST_RATE, 16,
                      [](int p, int ch, juce::int64 i) { return noise(ch, i, static_cast<juce::uint32>(60 + p)); });
    RenderOptions options;
    options.numChannels = 2;
    Rig rig(options);
    rig.load(fixture.kit);

    constexpr int TIMEOUT_MS = 300;
    rig.streamer().setNonRealtimeTimeoutMs(TIMEOUT_MS);
    rig.streamer().setWorkersPaused(true);

    const int preload = flam::SampleStreamingManager::getPreloadSamples(HOST_RATE);
    std::vector<juce::int64> starts;
    std::vector<Event> events;
    SECTION("all run out at the same point of the block")
    {
        starts = { 0, 0, 0, 0 };
    }
    SECTION("each runs out between two events of the same block")
    {
        // Voice i runs out at end + 64 i, all in the block that starts at `end`, and an
        // event (a note nothing plays) splits that block there: each voice runs out in its
        // own part. One deadline per part would cost four.
        const int block = options.blockSize;
        const juce::int64 first = (block - preload % block) % block;
        const juce::int64 end = first + preload;
        REQUIRE(end % block == 0);
        REQUIRE(3 * 64 < block);
        for (int i = 0; i < 4; ++i)
        {
            starts.push_back(first + 64 * i);
            if (i > 0)
                events.push_back({ end + 64 * i, 100 });
        }
    }
    for (int i = 0; i < 4; ++i)
        events.push_back({ starts[static_cast<size_t>(i)], 36 + i });
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.frame < b.frame; });

    const juce::int64 total = 44100 + 1024;
    const Probes probes;
    const auto start = Clock::now();
    const auto audio = rig.play(events, total);
    const double elapsed = msSince(start);
    rig.streamer().setWorkersPaused(false);

    INFO("render took " << elapsed << " ms; " << rig.engine.getStreamWaitTimeoutCount() << " streams timed out");
    REQUIRE(elapsed >= TIMEOUT_MS * 0.9);
    REQUIRE(elapsed < TIMEOUT_MS * 2.5);   // one deadline, not one per voice, block or part
    REQUIRE(rig.engine.getStreamWaitTimeoutCount() == 4);
    REQUIRE(probes.waitsSince() >= 1);
    REQUIRE(probes.opensSince() == 0);

    // The preloads played; the rest of each hit is silence.
    juce::AudioBuffer<float> expected(2, static_cast<int>(total));
    expected.clear();
    for (int i = 0; i < 4; ++i)
    {
        juce::AudioBuffer<float> head(2, preload);
        for (int ch = 0; ch < 2; ++ch)
            head.copyFrom(ch, 0, fixture.sources[static_cast<size_t>(i)], ch, 0, preload);
        addHit(expected, head, starts[static_cast<size_t>(i)], attackEnvelope(preload));
    }
    const auto lastEnd = static_cast<int>(*std::max_element(starts.begin(), starts.end()) + preload);
    for (int ch = 0; ch < 2; ++ch)
    {
        float worst = 0.0f;
        for (int i = 0; i < lastEnd; ++i)
            worst = juce::jmax(worst, std::abs(audio.getSample(ch, i) - expected.getSample(ch, i)));
        REQUIRE(worst < 1.0e-6f);
        REQUIRE(audio.getMagnitude(ch, lastEnd, static_cast<int>(total) - lastEnd) == 0.0f);
    }
}

TEST_CASE("A pad hit while a non-realtime render waits for the disk is dropped at once", "[streaming][pads]")
{
    // The render holds the voices while it waits; the pad doesn't spin on them for the
    // wait's length. It is dropped (counted), not deferred: a deferred hit would land at
    // an arbitrary point of the bounce.
    LongSampleKit fixture;
    const juce::int64 total = LONG_FRAMES + 1024;
    Rig rig(RenderOptions{});
    rig.load(fixture.kit);
    rig.streamer().setWorkersPaused(true);

    juce::AudioBuffer<float> audio;
    std::thread render([&] { audio = rig.play({ { 0, 36 } }, total); });
    const bool waiting = waitFor([&] { return rig.streamer().hasWaitingConsumers(); }, 10000);

    const auto droppedBefore = rig.engine.getDroppedControlCount();
    const auto start = Clock::now();
    rig.engine.triggerNote(36, 1.0f);
    const double padMs = msSince(start);
    const auto droppedAfter = rig.engine.getDroppedControlCount();

    rig.streamer().setWorkersPaused(false);
    render.join();

    REQUIRE(waiting);
    INFO("the pad call took " << padMs << " ms");
    // Well inside the lock timeout: spinning until it would take all of it.
    REQUIRE(padMs < flam::VoiceManager::CONTROL_LOCK_TIMEOUT_MS / 2.0);
    REQUIRE(droppedAfter == droppedBefore + 1);
    REQUIRE(maxDifference(audio, fixture.expected(0, total)) == 0.0f);   // complete, without the pad hit
}

TEST_CASE("Eighty streaming voices share a bounded set of open files", "[streaming][files]")
{
    // Every piece is its own file, and every voice streams at once. Each piece sounds only
    // in its own 200-frame window past the preload, so the mix of all 80 is exact in any
    // summing order.
    constexpr int PIECES = 80, SPAN = 200, FRAMES = 22050;
    const int preload = flam::SampleStreamingManager::getPreloadSamples(HOST_RATE);
    REQUIRE(preload + PIECES * SPAN <= FRAMES);
    PiecesKit fixture(PIECES, 30, FRAMES, HOST_RATE, PIECES, [preload](int p, int ch, juce::int64 i)
    {
        const auto from = static_cast<juce::int64>(preload + p * SPAN);
        return i >= from && i < from + SPAN ? noise(ch, i, static_cast<juce::uint32>(100 + p)) : 0.0f;
    });

    RenderOptions options;
    options.numChannels = 2;
    Rig rig(options);
    rig.load(fixture.kit);

    const juce::int64 total = FRAMES + 1024;
    juce::AudioBuffer<float> expected(2, static_cast<int>(total));
    expected.clear();
    std::vector<Event> events;
    for (int p = 0; p < PIECES; ++p)
    {
        addHit(expected, fixture.sources[static_cast<size_t>(p)], 0, attackEnvelope(FRAMES));
        events.push_back({ 0, 30 + p });
    }

    const int fdsBefore = countOpenFds();
    std::atomic<bool> done{ false };
    std::atomic<int> maxOpen{ 0 }, maxFds{ 0 };
    std::thread monitor([&]
    {
        while (!done.load())
        {
            maxOpen.store(juce::jmax(maxOpen.load(), rig.streamer().getNumOpenFiles()));
            maxFds.store(juce::jmax(maxFds.load(), countOpenFds()));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const auto audio = rig.play(events, total);
    done.store(true);
    monitor.join();

    // The promise (see MAX_OPEN_FILES): a few dozen files per engine, far fewer than the
    // voices, so several instances in one host stay inside macOS's default soft limit of
    // 256 descriptors.
    constexpr int LIMIT = 32;
    INFO("open sample files: up to " << maxOpen.load() << "; descriptors " << fdsBefore << " -> up to " << maxFds.load());
    REQUIRE(flam::SampleStreamingManager::MAX_OPEN_FILES <= LIMIT);
    REQUIRE(rig.engine.getStreamUnderrunCount() == 0);
    REQUIRE(maxDifference(audio, expected) == 0.0f);
    REQUIRE(maxOpen.load() > 1);
    REQUIRE(maxOpen.load() <= LIMIT);
    REQUIRE(rig.streamer().getNumOpenFiles() <= LIMIT);
    if (fdsBefore >= 0)
        REQUIRE(maxFds.load() - fdsBefore <= LIMIT + 8);   // a few for the test's own scans
}

TEST_CASE("A sample file that can't be opened for a while is retried, and a bounce waits for it", "[streaming][retry]")
{
    LongSampleKit fixture;
    const juce::int64 total = LONG_FRAMES + 1024;
    const auto expected = fixture.expected(0, total);
    Rig rig(RenderOptions{});
    rig.load(fixture.kit);
    const auto wav = fixture.temp.dir.getChildFile("samples/long.wav");
    const auto away = wav.getSiblingFile("long.wav.away");
    const auto failuresBefore = rig.streamer().getReadFailureCount();

    SECTION("back after a few retries (a drive spinning up): the bounce is complete")
    {
        REQUIRE(wav.moveFileTo(away));
        std::atomic<bool> restored{ false };
        std::thread restorer([&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            restored.store(away.moveFileTo(wav));
        });
        const auto audio = rig.play({ { 0, 36 } }, total);
        restorer.join();

        REQUIRE(restored.load());
        REQUIRE(rig.streamer().getReadFailureCount() > failuresBefore);   // it did fail first
        REQUIRE(rig.engine.getStreamWaitTimeoutCount() == 0);
        REQUIRE(maxDifference(audio, expected) == 0.0f);
    }

    SECTION("gone for good: the bounce gives up on that stream, not on the deadline")
    {
        REQUIRE(wav.moveFileTo(away));
        const auto start = Clock::now();
        const auto audio = rig.play({ { 0, 36 } }, total);
        const double elapsed = msSince(start);
        REQUIRE(away.moveFileTo(wav));

        INFO("render took " << elapsed << " ms");
        REQUIRE(elapsed < 10000.0);   // NON_REALTIME_GIVE_UP_FAILURES failures: about 2.3 s
        REQUIRE(rig.engine.getStreamWaitTimeoutCount() == 0);
        REQUIRE(rig.streamer().getReadFailureCount() - failuresBefore
                >= static_cast<uint64_t>(flam::SampleStreamingManager::NON_REALTIME_GIVE_UP_FAILURES));
        const int preload = flam::SampleStreamingManager::getPreloadSamples(HOST_RATE);
        for (int ch = 0; ch < MIC_CHANNELS; ++ch)
        {
            REQUIRE(firstMismatch(audio, expected, ch, 0, preload) == -1);
            REQUIRE(audio.getMagnitude(ch, preload, static_cast<int>(total) - preload) == 0.0f);
        }
    }
}

TEST_CASE("A cache fill whose file fails is tried again later, not given up for good", "[streaming][cache][retry]")
{
    CacheKit fixture;
    Rig rig(CacheKit::options());
    rig.load(fixture.kit);
    const juce::int64 total = CacheKit::HOST_FRAMES + 1024;
    const auto wav = fixture.temp.dir.getChildFile("samples/p0.wav");
    const auto away = wav.getSiblingFile("p0.wav.away");
    REQUIRE(wav.moveFileTo(away));

    // Two hits make A a candidate (real time: its streams fail too, and play silence).
    rig.engine.setNonRealtime(false);
    rig.play({ { 0, 36 } }, total);
    rig.play({ { 0, 36 } }, total);
    REQUIRE(waitFor([&] { return rig.cache().abandoned >= 1; }, 10000));
    REQUIRE(rig.cache().fills == 0);

    REQUIRE(away.moveFileTo(wav));
    REQUIRE(waitFor([&] { return rig.cache().fills >= 1; }, 10000));   // after RETRY_AFTER_MS

    rig.engine.setNonRealtime(true);
    const auto hits = rig.cache().hits;
    REQUIRE(maxDifference(rig.play({ { 0, 36 } }, total), expectedHit(fixture.convertedA, 0, total, CacheKit::HOST))
            == 0.0f);
    REQUIRE(rig.cache().hits == hits + 1);
}

TEST_CASE("A stream keeps the tail tier it started with when the render mode changes mid-hit", "[streaming][resampler][tier]")
{
    // A hit starts in a real-time block (realtime tier), then the host switches to an
    // offline bounce. The stream stays on the realtime tier: no filter change mid-tail
    // without a crossfade, so the output is that tier's, exactly.
    TempDir temp;
    const int frames = static_cast<int>(HOST_RATE * 1.5);
    writeWav(temp.dir.getChildFile("samples/long.wav"), 2, frames, HOST_RATE,
             [](int ch, juce::int64 i) { return noise(ch, i, 77); });
    const auto kit = writeKit(temp.dir, { { "samples/long.wav", 36 } }, 16, 2);
    const juce::int64 at = 100, total = at + static_cast<juce::int64>(1.5 * 48000.0) + 1024;

    RenderOptions options;
    options.hostRate = 48000.0;
    options.numChannels = 2;
    options.cacheBudget = 0;
    options.tailQuality = TailQuality::realtime;
    const auto reference = render(kit, { { at, 36 } }, total, options).audio;   // complete
    options.tailQuality = TailQuality::best;
    const auto best = render(kit, { { at, 36 } }, total, options).audio;
    REQUIRE(maxDifference(reference, best) > 0.0f);   // the tiers do differ

    options.tailQuality = TailQuality::automatic;
    options.nonRealtime = false;
    Rig rig(options);
    rig.load(kit);
    const auto first = rig.play({ { at, 36 } }, 512);   // real time: the realtime tier
    rig.engine.setNonRealtime(true);                     // automatic would now pick best
    const auto rest = rig.play({}, total - 512);

    juce::AudioBuffer<float> heard(2, static_cast<int>(total));
    for (int ch = 0; ch < 2; ++ch)
    {
        heard.copyFrom(ch, 0, first, ch, 0, 512);
        heard.copyFrom(ch, 512, rest, ch, 0, rest.getNumSamples());
    }
    REQUIRE(rig.engine.getStreamUnderrunCount() == 0);   // the first block plays the preload
    REQUIRE(maxDifference(heard, reference) == 0.0f);
}

TEST_CASE("Idle disk workers back off instead of polling", "[streaming][idle]")
{
    LongSampleKit fixture;
    Rig rig(RenderOptions{});
    auto passesOver = [&](int ms)
    {
        const auto before = rig.streamer().getWorkerPassCount();
        juce::Thread::sleep(ms);
        return rig.streamer().getWorkerPassCount() - before;
    };

    juce::Thread::sleep(100);
    const auto noKit = passesOver(500);       // no rings to fill: asleep until woken
    rig.load(fixture.kit);
    juce::Thread::sleep(200);                 // backed off fully
    const auto idleKit = passesOver(500);     // a kit, no voice

    INFO("worker passes in 500 ms: " << noKit << " without a kit, " << idleKit << " with an idle kit ("
                                     << rig.streamer().getNumDiskWorkers() << " workers)");
    REQUIRE(noKit <= 10);
    // At most one pass per 16 ms per worker (about 63 for two); a fixed 2 ms poll is 500.
    REQUIRE(idleKit <= static_cast<uint64_t>(rig.streamer().getNumDiskWorkers()) * 50);
}

// ---------------------------------------------------------------------------
// Disk-worker capacity. Hidden: flam-tests "[.benchmark][streaming]" -s (Release build).

TEST_CASE("Disk workers: CPU for N ringing 13-channel voices", "[.benchmark][streaming]")
{
    // Eight 4 s, 13-channel, 44.1 kHz files behind 128 pieces. N voices start within the
    // first 50 ms and ring for the whole run; the render loop is paced like a sound card
    // (256-frame blocks). Cache off: every voice streams.
    constexpr int FILES = 8, BLOCK = 256;
    constexpr double SOURCE_RATE = 44100.0, SECONDS = 3.0;
    TempDir temp;
    std::vector<PieceSpec> pieces;
    for (int f = 0; f < FILES; ++f)
        writeWav(temp.dir.getChildFile("samples/ring" + juce::String(f) + ".wav"), MIC_CHANNELS,
                 static_cast<int>(SOURCE_RATE * 4.0), SOURCE_RATE,
                 [f](int ch, juce::int64 i) { return noise(ch, i, static_cast<juce::uint32>(50 + f)); });
    for (int p = 0; p < flam::VoiceManager::MAX_VOICES; ++p)
        pieces.push_back({ "samples/ring" + juce::String(p % FILES) + ".wav", p });
    const auto kitFile = writeKit(temp.dir, pieces, flam::VoiceManager::MAX_VOICES);

    std::cout << "load average: " << juce::File("/proc/loadavg").loadFileAsString().trim()
              << ", " << juce::SystemStats::getNumCpus() << " CPUs\n"
              << "host Hz  workers  voices  worker CPU (cores)  per voice (% core)  underruns  max late ms\n";

    auto run = [&](double hostRate, int workers, int voices)
    {
        flam::FlamKitLoader loader;
        flam::VoiceManager vm(workers);
        vm.getStreamingManager().getCache().setBudget(0);
        vm.prepareToPlay(hostRate, BLOCK);
        vm.loadKit(loader.loadKit(kitFile));
        vm.waitForKitLoaded();

        auto& streamer = vm.getStreamingManager();
        const double cpuBefore = streamer.getWorkerCpuSeconds();
        const auto underrunsBefore = streamer.getUnderrunCount();
        juce::AudioBuffer<float> out(MIC_CHANNELS, BLOCK);
        const auto totalFrames = static_cast<juce::int64>(hostRate * SECONDS);
        const auto spread = static_cast<juce::int64>(hostRate * 0.05);
        int started = 0;
        double maxLateMs = 0.0;

        const auto start = std::chrono::steady_clock::now();
        for (juce::int64 pos = 0; pos < totalFrames; pos += BLOCK)
        {
            while (started < voices && started * spread / voices < pos + BLOCK)
            {
                vm.triggerNote(started, 1.0f, static_cast<int>(juce::jmax(juce::int64{0}, started * spread / voices - pos)));
                ++started;
            }
            out.clear();
            vm.renderNextBlock(out, 0, BLOCK);

            const auto due = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                         std::chrono::duration<double>(static_cast<double>(pos + BLOCK) / hostRate));
            std::this_thread::sleep_until(due);
            maxLateMs = juce::jmax(maxLateMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - due).count());
        }
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const double cores = (streamer.getWorkerCpuSeconds() - cpuBefore) / wall;

        std::cout << juce::String(hostRate, 0).paddedLeft(' ', 7) << "  " << juce::String(workers).paddedLeft(' ', 7)
                  << "  " << juce::String(voices).paddedLeft(' ', 6) << "  " << juce::String(cores, 3).paddedLeft(' ', 18)
                  << "  " << juce::String(100.0 * cores / voices, 3).paddedLeft(' ', 18)
                  << "  " << juce::String(static_cast<juce::int64>(streamer.getUnderrunCount() - underrunsBefore)).paddedLeft(' ', 9)
                  << "  " << juce::String(maxLateMs, 2).paddedLeft(' ', 11) << "\n";
        vm.releaseResources();
    };

    for (const int workers : { 1, 2, 3, 4 })
    {
        for (const int voices : { 8, 16, 32, 64, 128 })
            run(48000.0, workers, voices);
        run(44100.0, workers, 128);   // matched rates: copy only
    }
}
