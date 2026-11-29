// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// The mixer's per-block DSP: the 10-band graphic EQ, the compressor and the limiter. Each must
// process exactly the frames it is given, give the same output however the audio is split into
// blocks, treat every channel alike, and take parameter changes on the audio thread without a
// heap call.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>

#include "Core/Mixer.h"
#include "DSP/CompressorProcessor.h"
#include "DSP/LimiterProcessor.h"
#include "DSP/TenBandGraphicEQ.h"
#include "AudioThreadAllocations.h"

#include <atomic>
#include <cmath>
#include <thread>
#include <vector>

#pragma GCC diagnostic ignored "-Wfloat-equal"   // exactness is the point

using namespace flam;

namespace {

// Bursts of decaying noise and silence (where the low bands ring out), 3 s.
juce::AudioBuffer<float> testSignal(double rate, int numChannels, bool sameOnEveryChannel)
{
    const int frames = static_cast<int>(rate * 3.0);
    juce::AudioBuffer<float> signal(numChannels, frames);
    juce::Random random(42);

    for (int ch = 0; ch < numChannels; ++ch)
    {
        auto* data = signal.getWritePointer(ch);
        for (int i = 0; i < frames; ++i)
        {
            const int sinceBurst = i % static_cast<int>(rate * 0.75);
            const float envelope = std::exp(-static_cast<float>(sinceBurst) / static_cast<float>(rate * 0.05));
            data[i] = sinceBurst < rate * 0.4 ? (random.nextFloat() * 2.0f - 1.0f) * 0.8f * envelope : 0.0f;
        }
        if (sameOnEveryChannel && ch > 0)
            signal.copyFrom(ch, 0, signal, 0, 0, frames);
    }
    return signal;
}

// Processes `signal` in place in blocks of `blockSizes` (repeated). Each block's buffer runs to
// the end of the signal, so frames past numSamples must be left alone for the result to match.
template <typename Processor>
void processInBlocks(Processor& processor, juce::AudioBuffer<float>& signal, const std::vector<int>& blockSizes)
{
    size_t next = 0;
    for (int pos = 0; pos < signal.getNumSamples();)
    {
        const int n = juce::jmin(blockSizes[next++ % blockSizes.size()], signal.getNumSamples() - pos);
        juce::AudioBuffer<float> rest(signal.getArrayOfWritePointers(), signal.getNumChannels(), pos,
                                      signal.getNumSamples() - pos);
        processor.process(rest, n);
        pos += n;
    }
}

float maxDifference(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b)
{
    REQUIRE(a.getNumChannels() == b.getNumChannels());
    REQUIRE(a.getNumSamples() == b.getNumSamples());
    float worst = 0.0f;
    for (int ch = 0; ch < a.getNumChannels(); ++ch)
        for (int i = 0; i < a.getNumSamples(); ++i)
            worst = std::max(worst, std::abs(a.getSample(ch, i) - b.getSample(ch, i)));
    return worst;
}

float channelDifference(const juce::AudioBuffer<float>& audio, int a, int b)
{
    float worst = 0.0f;
    for (int i = 0; i < audio.getNumSamples(); ++i)
        worst = std::max(worst, std::abs(audio.getSample(a, i) - audio.getSample(b, i)));
    return worst;
}

// Every band non-flat but one, the 16 kHz band included.
constexpr float kGains[TenBandGraphicEQ::NUM_BANDS] = { 6.0f, -4.0f, 3.0f, 0.0f, -6.0f, 5.0f, -3.0f, 4.0f, -5.0f, 6.0f };

void configure(TenBandGraphicEQ& eq, double rate)
{
    eq.prepareToPlay(rate, 512);
    eq.setEnabled(true);
    for (int b = 0; b < TenBandGraphicEQ::NUM_BANDS; ++b)
        eq.setBandGain(b, kGains[b]);
}

double rmsDb(const juce::AudioBuffer<float>& audio, int channel, int start, int length)
{
    return juce::Decibels::gainToDecibels(static_cast<double>(audio.getRMSLevel(channel, start, length)));
}

juce::AudioBuffer<float> sine(double rate, double frequency, int frames, int numChannels)
{
    juce::AudioBuffer<float> audio(numChannels, frames);
    for (int ch = 0; ch < numChannels; ++ch)
        for (int i = 0; i < frames; ++i)
            audio.setSample(ch, i, 0.1f * static_cast<float>(std::sin(2.0 * juce::MathConstants<double>::pi * frequency * i / rate)));
    return audio;
}

void requireCountingOnLinux()
{
    // glibc interposing, or the sanitizer allocator's hooks: available in every Linux build.
    REQUIRE(flamtest::allocationCountingAvailable() == flamtest::allocationCountingExpected);
    if (!flamtest::allocationCountingAvailable())
        SKIP("heap-call counting is unavailable on this platform");
}

} // namespace

// ---------------------------------------------------------------------------
// TenBandGraphicEQ

TEST_CASE("The graphic EQ gives the same output for any block size", "[dsp][eq]")
{
    const double rate = GENERATE(48000.0, 44100.0);
    const int channels = GENERATE(1, 2);
    CAPTURE(rate, channels);

    const auto input = testSignal(rate, channels, false);
    auto render = [&](const std::vector<int>& blockSizes) {
        TenBandGraphicEQ eq;
        configure(eq, rate);
        auto audio = input;
        processInBlocks(eq, audio, blockSizes);
        return audio;
    };

    const auto whole = render({ input.getNumSamples() });
    // It does something: not the input, and finite.
    REQUIRE(maxDifference(whole, input) > 0.05f);
    for (int ch = 0; ch < channels; ++ch)
        REQUIRE(std::isfinite(whole.getMagnitude(ch, 0, whole.getNumSamples())));

    // Bit for bit: the filter is a per-sample recursion whose state is carried exactly (in
    // double) from one block to the next, and the coefficients do not change, so nothing
    // depends on where a block ends. Denormals are flushed per operation, the same way in
    // every split.
    for (const auto& blockSizes : std::vector<std::vector<int>> { { 32 }, { 64 }, { 512 }, { 1, 7, 0, 333, 1000 } })
    {
        CAPTURE(blockSizes);
        CHECK(maxDifference(render(blockSizes), whole) == 0.0f);
    }
}

TEST_CASE("The graphic EQ processes exactly numSamples frames", "[dsp][eq]")
{
    TenBandGraphicEQ eq;
    configure(eq, 48000.0);

    juce::AudioBuffer<float> audio(2, 512);
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < 512; ++i)
            audio.setSample(ch, i, i < 256 ? 0.5f : 1000.0f);

    eq.process(audio, 256);
    for (int ch = 0; ch < 2; ++ch)
    {
        CHECK(audio.getSample(ch, 0) != 0.5f);           // processed
        CHECK(audio.getMagnitude(ch, 256, 256) == 1000.0f);
        CHECK(audio.findMinMax(ch, 256, 256).getStart() == 1000.0f);  // untouched
    }

    // numSamples beyond the buffer: only the buffer.
    juce::AudioBuffer<float> small(1, 16);
    small.clear();
    small.setSample(0, 0, 1.0f);
    eq.process(small, 4096);
    CHECK(std::isfinite(small.getMagnitude(0, 0, 16)));
}

TEST_CASE("The graphic EQ treats both channels alike", "[dsp][eq]")
{
    const double rate = GENERATE(48000.0, 44100.0);
    const int blockSize = GENERATE(64, 512);
    CAPTURE(rate, blockSize);

    TenBandGraphicEQ eq;
    configure(eq, rate);
    auto audio = testSignal(rate, 2, true);
    const auto input = audio;
    processInBlocks(eq, audio, { blockSize });

    CHECK(maxDifference(audio, input) > 0.05f);   // both channels equalised...
    CHECK(channelDifference(audio, 0, 1) == 0.0f);  // ...identically

    // And each like a mono EQ with the same settings.
    TenBandGraphicEQ mono;
    configure(mono, rate);
    juce::AudioBuffer<float> left(1, input.getNumSamples());
    left.copyFrom(0, 0, input, 0, 0, input.getNumSamples());
    processInBlocks(mono, left, { blockSize });
    float worst = 0.0f;
    for (int i = 0; i < left.getNumSamples(); ++i)
        worst = std::max(worst, std::abs(left.getSample(0, i) - audio.getSample(1, i)));
    CHECK(worst == 0.0f);
}

TEST_CASE("The graphic EQ boosts and cuts by the band gain, with JUCE's peaking-filter curve", "[dsp][eq]")
{
    // The response of the old JUCE IIR implementation (same RBJ formula and Q), measured with
    // sines in steady state: at a band's centre and at a neighbouring band's centre.
    const double rate = 48000.0;
    const int frames = static_cast<int>(rate);
    const float gainDb = GENERATE(12.0f, -12.0f, 4.5f);
    CAPTURE(gainDb);

    TenBandGraphicEQ eq;
    eq.prepareToPlay(rate, 512);
    eq.setEnabled(true);
    eq.setBandGain(5, gainDb);  // 1 kHz

    const auto reference = juce::dsp::IIR::Coefficients<double>::makePeakFilter(
        rate, 1000.0, 1.0 / std::sqrt(2.0), juce::Decibels::decibelsToGain(static_cast<double>(gainDb)));

    for (const double frequency : { 1000.0, 2000.0, 500.0, 100.0 })
    {
        CAPTURE(frequency);
        auto audio = sine(rate, frequency, frames, 2);
        const auto input = audio;
        processInBlocks(eq, audio, { 512 });

        const double expectedDb = juce::Decibels::gainToDecibels(reference->getMagnitudeForFrequency(frequency, rate));
        for (int ch = 0; ch < 2; ++ch)
        {
            const double measured = rmsDb(audio, ch, frames / 2, frames / 2) - rmsDb(input, ch, frames / 2, frames / 2);
            CHECK(std::abs(measured - expectedDb) < 0.01);
        }
    }
    CHECK(std::abs(juce::Decibels::gainToDecibels(reference->getMagnitudeForFrequency(1000.0, rate)) - gainDb) < 1.0e-6);
}

TEST_CASE("The graphic EQ matches a double-precision JUCE peaking-filter cascade", "[dsp][eq]")
{
    // The reference: JUCE's own peaking filters (the old implementation's), in double, sample by
    // sample. The EQ runs its cascade in double too and rounds each sample to float once, so it
    // is within float rounding of it. (The old implementation ran the cascade in float and was
    // up to 5e-4 away from it, about -70 dB below the peak.)
    const double rate = GENERATE(44100.0, 48000.0, 96000.0);
    CAPTURE(rate);

    const auto input = testSignal(rate, 1, false);
    std::vector<double> reference(static_cast<size_t>(input.getNumSamples()));
    for (int i = 0; i < input.getNumSamples(); ++i)
        reference[static_cast<size_t>(i)] = input.getSample(0, i);
    for (int b = 0; b < TenBandGraphicEQ::NUM_BANDS; ++b)
    {
        juce::dsp::IIR::Filter<double> filter(juce::dsp::IIR::Coefficients<double>::makePeakFilter(
            rate, static_cast<double>(TenBandGraphicEQ::BAND_FREQUENCIES[b]), 1.0 / std::sqrt(2.0),
            juce::Decibels::decibelsToGain(static_cast<double>(kGains[b]))));
        for (auto& sample : reference)
            sample = filter.processSample(sample);
    }

    TenBandGraphicEQ eq;
    configure(eq, rate);
    auto output = input;
    processInBlocks(eq, output, { 256 });

    double worst = 0.0;
    for (int i = 0; i < output.getNumSamples(); ++i)
        worst = std::max(worst, std::abs(reference[static_cast<size_t>(i)] - output.getSample(0, i)));
    // Float rounding of samples up to ~1.5 in magnitude is up to ~9e-8 per sample; measured ~6e-8.
    CHECK(worst < 2.0e-7);
}

TEST_CASE("The graphic EQ is flat at 0 dB and a band at or above Nyquist is flat", "[dsp][eq]")
{
    TenBandGraphicEQ eq;
    eq.prepareToPlay(48000.0, 512);
    eq.setEnabled(true);
    auto audio = testSignal(48000.0, 2, false);
    const auto input = audio;
    eq.process(audio, audio.getNumSamples());
    CHECK(maxDifference(audio, input) == 0.0f);

    // 22.05 kHz: the 16 kHz band is above Nyquist (11.025 kHz); it stays flat, finite and quiet.
    TenBandGraphicEQ low;
    low.prepareToPlay(22050.0, 512);
    low.setEnabled(true);
    low.setBandGain(9, 12.0f);
    auto lowAudio = testSignal(22050.0, 1, false);
    const auto lowInput = lowAudio;
    low.process(lowAudio, lowAudio.getNumSamples());
    CHECK(maxDifference(lowAudio, lowInput) == 0.0f);
}

TEST_CASE("Graphic EQ band changes on the audio thread make no heap calls", "[dsp][eq][alloc]")
{
    requireCountingOnLinux();

    TenBandGraphicEQ eq;
    eq.prepareToPlay(48000.0, 512);
    auto audio = testSignal(48000.0, 2, false);
    juce::AudioBuffer<float> block(2, 512);

    long long heapCalls = 0;
    {
        const flamtest::AudioThreadScope audioThread;
        const auto before = flamtest::audioThreadHeapCalls();

        // A change before every block: gains, enabling, a reset to flat. The first block is the
        // first after prepareToPlay(), which computes every band.
        for (int k = 0; k < 200; ++k)
        {
            if (k % 50 == 0)
                eq.setEnabled(true);
            if (k % 37 == 36)
                eq.reset();
            eq.setBandGain(k % TenBandGraphicEQ::NUM_BANDS, static_cast<float>(k % 25 - 12));

            for (int ch = 0; ch < 2; ++ch)
                block.copyFrom(ch, 0, audio, ch, (k * 512) % (audio.getNumSamples() - 512), 512);
            eq.process(block, 512);

            if (k % 50 == 49)
                eq.setEnabled(false);
        }
        heapCalls = flamtest::audioThreadHeapCalls() - before;
    }

    INFO("heap calls: " << heapCalls);
    CHECK(heapCalls == 0);
}

TEST_CASE("Graphic EQ bands can change on another thread while the audio thread processes", "[dsp][eq]")
{
    // The channel EQs are set from the message thread while the audio thread runs them (the
    // master from the audio thread itself). Under ThreadSanitizer this is a race check.
    TenBandGraphicEQ eq;
    eq.prepareToPlay(48000.0, 512);
    eq.setEnabled(true);

    std::atomic<bool> done { false };
    std::thread messageThread([&] {
        for (int k = 0; !done.load(); ++k)
        {
            eq.setBandGain(k % TenBandGraphicEQ::NUM_BANDS, static_cast<float>(k % 25 - 12));
            if (k % 100 == 99)
                eq.reset();
            if (k % 300 == 299)
                eq.setEnabled(true);
            (void) eq.getBandGain(k % TenBandGraphicEQ::NUM_BANDS);
            std::this_thread::yield();
        }
    });

    auto audio = testSignal(48000.0, 2, false);
    processInBlocks(eq, audio, { 64 });
    done = true;
    messageThread.join();

    for (int ch = 0; ch < 2; ++ch)
        CHECK(std::isfinite(audio.getMagnitude(ch, 0, audio.getNumSamples())));
    for (int b = 0; b < TenBandGraphicEQ::NUM_BANDS; ++b)
        CHECK(std::abs(eq.getBandGain(b)) <= TenBandGraphicEQ::MAX_GAIN_DB);
}

// ---------------------------------------------------------------------------
// Master EQ through the mixer

TEST_CASE("The master EQ equalises both channels of the Main Mix", "[dsp][eq][mixer]")
{
    // Before: the master EQ ran JUCE's mono filter on the stereo master, so only the left
    // channel was equalised.
    constexpr double rate = 48000.0;
    constexpr int frames = 48000;
    constexpr int blockSize = 256;

    auto render = [&](bool eqOn) {
        Mixer mixer;
        mixer.setNumChannels(1, { "Close" });
        mixer.prepareToPlay(rate, blockSize);
        mixer.setMasterEQEnabled(eqOn);
        mixer.setMasterEQBandGain(5, 12.0f);  // 1 kHz

        auto input = sine(rate, 1000.0, frames, 1);
        juce::AudioBuffer<float> output(2 + Mixer::maxChannels, frames);
        juce::AudioBuffer<float> outBlock(2 + Mixer::maxChannels, blockSize);
        for (int pos = 0; pos < frames; pos += blockSize)
        {
            // 48000 is not a multiple of 256: the last block is short, and must not read past the input.
            const int count = juce::jmin(blockSize, frames - pos);
            const juce::AudioBuffer<float> in(input.getArrayOfWritePointers(), 1, pos, count);
            mixer.process(in, outBlock, count);
            for (int ch = 0; ch < 2; ++ch)
                output.copyFrom(ch, pos, outBlock, ch, 0, count);
        }
        return output;
    };

    const auto flat = render(false);
    const auto boosted = render(true);
    for (int ch = 0; ch < 2; ++ch)
    {
        CAPTURE(ch);
        const double gain = rmsDb(boosted, ch, frames / 2, frames / 2) - rmsDb(flat, ch, frames / 2, frames / 2);
        CHECK(std::abs(gain - 12.0) < 0.05);
    }
}

// ---------------------------------------------------------------------------
// Compressor and limiter

namespace {

void configure(CompressorProcessor& c, double rate)
{
    c.prepareToPlay(rate);
    c.setEnabled(true);
    c.setThreshold(-24.0f);
    c.setRatio(6.0f);
    c.setAttack(2.0f);
    c.setRelease(80.0f);
    c.setMakeupGain(6.0f);
}

void configure(LimiterProcessor& l, double rate)
{
    l.prepareToPlay(rate);
    l.setEnabled(true);
    l.setThreshold(-1.0f);
    l.setRelease(40.0f);
}

template <typename Processor>
void checkDynamics()
{
    constexpr double rate = 48000.0;

    // Bursts at 2x the test signal, so the limiter limits too.
    auto loud = testSignal(rate, 2, false);
    loud.applyGain(2.0f);

    auto render = [&](const juce::AudioBuffer<float>& input, const std::vector<int>& blockSizes) {
        Processor processor;
        configure(processor, rate);
        auto audio = input;
        processInBlocks(processor, audio, blockSizes);
        return audio;
    };

    SECTION("the same output for any block size, in stereo")
    {
        const auto whole = render(loud, { loud.getNumSamples() });
        REQUIRE(maxDifference(whole, loud) > 0.05f);
        for (const auto& blockSizes : std::vector<std::vector<int>> { { 32 }, { 64 }, { 512 }, { 1, 7, 0, 333, 1000 } })
        {
            CAPTURE(blockSizes);
            CHECK(maxDifference(render(loud, blockSizes), whole) == 0.0f);
        }
    }

    SECTION("identical channels stay identical")
    {
        const auto same = testSignal(rate, 2, true);
        auto doubled = same;
        doubled.applyGain(2.0f);
        const auto out = render(doubled, { 256 });
        CHECK(maxDifference(out, doubled) > 0.05f);
        CHECK(channelDifference(out, 0, 1) == 0.0f);
    }

    SECTION("linked: every channel gets the gain the loudest one sets")
    {
        // Right = left / 2 exactly, so its output must be the left output / 2 exactly; and the
        // left channel is processed as it would be alone (its level sets the gain).
        auto pair = testSignal(rate, 2, true);
        pair.applyGain(2.0f);
        pair.applyGain(1, 0, pair.getNumSamples(), 0.5f);
        const auto out = render(pair, { 256 });

        juce::AudioBuffer<float> leftOnly(1, pair.getNumSamples());
        leftOnly.copyFrom(0, 0, pair, 0, 0, pair.getNumSamples());
        const auto alone = render(leftOnly, { 256 });

        float worstLink = 0.0f, worstAlone = 0.0f;
        for (int i = 0; i < pair.getNumSamples(); ++i)
        {
            worstLink = std::max(worstLink, std::abs(out.getSample(1, i) - 0.5f * out.getSample(0, i)));
            worstAlone = std::max(worstAlone, std::abs(out.getSample(0, i) - alone.getSample(0, i)));
        }
        CHECK(worstLink == 0.0f);
        CHECK(worstAlone == 0.0f);
    }

    SECTION("exactly numSamples frames")
    {
        Processor processor;
        configure(processor, rate);
        juce::AudioBuffer<float> audio(2, 512);
        audio.clear();
        for (int ch = 0; ch < 2; ++ch)
        {
            juce::FloatVectorOperations::fill(audio.getWritePointer(ch), 0.9f, 256);
            juce::FloatVectorOperations::fill(audio.getWritePointer(ch, 256), 1000.0f, 256);
        }
        processor.process(audio, 256);
        for (int ch = 0; ch < 2; ++ch)
        {
            CHECK(audio.getSample(ch, 255) < 0.9f);  // processed
            CHECK(audio.findMinMax(ch, 256, 256) == juce::Range<float>(1000.0f, 1000.0f));
        }
    }
}

} // namespace

TEST_CASE("The compressor is linked across channels and independent of block size", "[dsp][dynamics]")
{
    checkDynamics<CompressorProcessor>();
}

TEST_CASE("The limiter is linked across channels and independent of block size", "[dsp][dynamics]")
{
    checkDynamics<LimiterProcessor>();
}

