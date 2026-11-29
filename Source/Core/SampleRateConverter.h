// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <memory>
#include <vector>

namespace flam {

/**
 * The exact ratio between two sample rates, reduced. Target frame h sits at source
 * position h * sourceFrames / targetFrames, so every position is computed in integers and
 * never drifts. Rates are compared at 1 mHz resolution; 44.1 -> 48 kHz is 147/160.
 */
struct RateRatio
{
    juce::int64 sourceFrames{1};   // M: source frames per cycle
    juce::int64 targetFrames{1};   // L: target frames per cycle (the polyphase phases)

    static RateRatio between(double sourceRate, double targetRate) noexcept;

    /** The rate in mHz: two rates match when their keys are equal. */
    static juce::int64 rateKey(double rate) noexcept;

    bool isUnity() const noexcept { return sourceFrames == targetFrames; }

    /** Target frames covering `frames` source frames, i.e. the same duration:
     *  ceil(frames * L / M). */
    juce::int64 targetLengthOf(juce::int64 frames) const noexcept;
};

enum class ConversionQuality
{
    realtime,   // tails streamed during live playback
    best        // preloads, the converted-sample cache, non-realtime tails
};

/**
 * Polyphase Kaiser-windowed-sinc sample-rate converter for one rate pair and tier.
 *
 * Immutable after construction (which allocates and is not real-time safe), so one
 * instance serves any number of threads. process() is allocation-free and stateless:
 * every target frame is computed from the source alone, as the band-limited source
 * evaluated at that frame's exact time, with zero group delay. Two conversions of the
 * same source therefore agree frame for frame however they are chunked, which is what
 * makes the preload/tail seam continuous and offline renders block-size invariant.
 *
 * Ratios that reduce to at most MAX_EXACT_PHASES target frames per cycle (44.1 <-> 48,
 * 88.2, 96, 22.05, 32 kHz, ...) use an exact table, one row per phase. Any other ratio
 * interpolates linearly between the rows of a finer table.
 *
 * The table is built with only IEEE-754 basic operations and sqrt, and the dot product
 * has a fixed summation order, so output is bit-identical across runs and platforms
 * (with floating-point contraction disabled for SampleRateConverter.cpp).
 */
class SampleRateConverter
{
public:
    // The kernel length grows with source / target (about 168 taps per unit for the best
    // tier): 4096 meets the design attenuation up to about 24:1 (e.g. 768 -> 32 kHz).
    // A steeper ratio keeps its band edges and gets what 4096 taps reach
    // (getAchievedAttenuationDb), still about 86 dB at 768 -> 22.05 kHz.
    static constexpr int MAX_TAPS = 4096;
    static constexpr juce::int64 MAX_EXACT_PHASES = 1024;

    SampleRateConverter(double sourceRate, double targetRate, ConversionQuality quality);

    const RateRatio& getRatio() const noexcept { return ratio; }
    ConversionQuality getQuality() const noexcept { return quality; }
    int getNumTaps() const noexcept { return numTaps; }
    bool hasExactPhases() const noexcept { return exactPhases; }
    size_t getTableBytes() const noexcept { return table.size() * sizeof(float); }

    /** Passband edge (flat to here) and the frequency from which images and aliases are
     *  rejected, both in Hz. */
    double getPassbandHz() const noexcept { return passbandHz; }
    double getStopbandHz() const noexcept { return stopbandHz; }
    /** The tier's stopband attenuation target, dB. */
    double getDesignAttenuationDb() const noexcept { return attenuationDb; }
    /** The stopband attenuation this kernel is designed for: the tier's target, or less
     *  when the ratio needs more than MAX_TAPS taps. */
    double getAchievedAttenuationDb() const noexcept { return achievedAttenuationDb; }

    /** Source frames [start, end) that target frames [targetStart, targetStart + count)
     *  read. Frames outside the sample must be supplied as zeros. */
    juce::Range<juce::int64> getSourceRange(juce::int64 targetStart, int count) const noexcept;

    /** Writes target frames [targetStart, targetStart + count) of each channel to
     *  dest[ch][0, count). source[ch][i] is source frame sourceStart + i, and must cover
     *  getSourceRange(targetStart, count). Real-time safe. */
    void process(const float* const* source, juce::int64 sourceStart, int numChannels,
                 juce::int64 targetStart, int count, float* const* dest) const noexcept;

private:
    RateRatio ratio;
    ConversionQuality quality;
    int numTaps{0};
    int half{0};                    // taps either side of the target time
    bool exactPhases{true};
    int interpolationPhases{0};     // rows per source frame when !exactPhases
    juce::int64 positionStep{0};    // M / L
    juce::int64 phaseStep{0};       // M % L
    std::vector<float> table;       // rows x numTaps
    double passbandHz{0}, stopbandHz{0}, attenuationDb{0}, achievedAttenuationDb{0};
};

/** Both tiers for one source rate at the host rate. */
struct RateConverters
{
    RateConverters(double sourceRate, double targetRate)
        : realtime(sourceRate, targetRate, ConversionQuality::realtime)
        , best(sourceRate, targetRate, ConversionQuality::best)
        , sourceKey(RateRatio::rateKey(sourceRate))
    {
    }

    const SampleRateConverter& forQuality(ConversionQuality q) const noexcept
    {
        return q == ConversionQuality::best ? best : realtime;
    }

    const SampleRateConverter realtime;
    const SampleRateConverter best;
    const juce::int64 sourceKey;
};

/** The converters a kit needs at one host rate: one entry per source rate that differs
 *  from it. Built by the kit loader, immutable once published. */
struct ConverterBank
{
    double targetRate{0.0};
    std::vector<std::unique_ptr<const RateConverters>> entries;

    /** Converters for `sourceRate`, or nullptr (also when it matches the host rate). */
    const RateConverters* find(double sourceRate) const noexcept;

    /** Adds the converters for `sourceRate` unless present or matching; returns them. */
    const RateConverters* add(double sourceRate);
};

} // namespace flam
