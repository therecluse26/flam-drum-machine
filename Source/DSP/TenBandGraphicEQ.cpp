// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "TenBandGraphicEQ.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace flam {

TenBandGraphicEQ::TenBandGraphicEQ()
{
    for (auto& gain : bandGains)
        gain.store(0.0f);

    // Not computed for any rate yet: the first process() computes every band.
    appliedGains.fill(std::numeric_limits<float>::quiet_NaN());
}

void TenBandGraphicEQ::prepareToPlay(double sr, int /*maximumBlockSize*/)
{
    sampleRate = sr;
    clearState();
    stateNeedsClear.store(false);

    // The coefficients depend on the rate: recompute every band on the next block.
    appliedGains.fill(std::numeric_limits<float>::quiet_NaN());
    coefficientsNeedUpdate.store(true, std::memory_order_release);
}

void TenBandGraphicEQ::process(juce::AudioBuffer<float>& buffer, int numSamples)
{
    if (!enabled.load(std::memory_order_acquire))
        return;

    // Only a few atomics when nothing changed; neither branch allocates.
    if (stateNeedsClear.exchange(false, std::memory_order_acquire))
        clearState();
    if (coefficientsNeedUpdate.exchange(false, std::memory_order_acquire))
        updateChangedBands();

    // The mixer passes the stereo master or a mono channel strip.
    jassert(buffer.getNumChannels() <= MAX_CHANNELS);
    const int channels = juce::jmin(buffer.getNumChannels(), MAX_CHANNELS);
    const int frames = juce::jmin(numSamples, buffer.getNumSamples());
    if (frames <= 0)
        return;

    // The low bands' state would decay into denormals in the silence after a hit; flushing them
    // to zero is per operation, so the output still does not depend on the block size.
    const juce::ScopedNoDenormals noDenormals;
    const auto coeffs = bands;

    for (int ch = 0; ch < channels; ++ch)
    {
        // The whole cascade runs in double, sample by sample, and the sample is rounded to float
        // once. The state is carried exactly from block to block.
        double z[NUM_BANDS][2];
        std::copy(&state[ch][0][0], &state[ch][0][0] + NUM_BANDS * 2, &z[0][0]);

        float* data = buffer.getWritePointer(ch);
        for (int i = 0; i < frames; ++i)
        {
            double x = static_cast<double>(data[i]);
            for (int b = 0; b < NUM_BANDS; ++b)
            {
                const auto& c = coeffs[static_cast<size_t>(b)];
                const double y = c.b0 * x + z[b][0];
                z[b][0] = c.b1 * x - c.a1 * y + z[b][1];
                z[b][1] = c.b2 * x - c.a2 * y;
                x = y;
            }
            data[i] = static_cast<float>(x);
        }

        std::copy(&z[0][0], &z[0][0] + NUM_BANDS * 2, &state[ch][0][0]);
    }
}

void TenBandGraphicEQ::setEnabled(bool shouldBeEnabled)
{
    // The state left from when the EQ was last enabled belongs to other audio: clear it before
    // process() can see the EQ enabled (process() is not called while it is disabled).
    if (shouldBeEnabled && !enabled.load(std::memory_order_relaxed))
        stateNeedsClear.store(true, std::memory_order_release);

    enabled.store(shouldBeEnabled, std::memory_order_release);
}

void TenBandGraphicEQ::setBandGain(int bandIndex, float gainDb)
{
    if (bandIndex < 0 || bandIndex >= NUM_BANDS)
        return;

    bandGains[static_cast<size_t>(bandIndex)].store(juce::jlimit(MIN_GAIN_DB, MAX_GAIN_DB, gainDb),
                                                    std::memory_order_relaxed);
    // After the gain: process() reads the gains once it has seen this flag.
    coefficientsNeedUpdate.store(true, std::memory_order_release);
}

float TenBandGraphicEQ::getBandGain(int bandIndex) const
{
    if (bandIndex < 0 || bandIndex >= NUM_BANDS)
        return 0.0f;

    return bandGains[static_cast<size_t>(bandIndex)].load(std::memory_order_relaxed);
}

void TenBandGraphicEQ::reset()
{
    for (auto& gain : bandGains)
        gain.store(0.0f, std::memory_order_relaxed);

    coefficientsNeedUpdate.store(true, std::memory_order_release);
}

TenBandGraphicEQ::Biquad TenBandGraphicEQ::makePeak(double rate, double frequency, float gainDb) noexcept
{
    // A flat band, or one the rate cannot represent, passes the signal through.
    if (juce::exactlyEqual(gainDb, 0.0f) || !(rate > 0.0) || frequency >= 0.5 * rate)
        return {};

    // RBJ Audio EQ Cookbook peaking filter (the formula juce::dsp::IIR uses), Q = 1/sqrt(2).
    constexpr double q = 0.70710678118654752440;
    const double a = std::pow(10.0, static_cast<double>(gainDb) / 40.0);
    const double omega = 2.0 * juce::MathConstants<double>::pi * frequency / rate;
    const double alpha = std::sin(omega) / (2.0 * q);
    const double c2 = -2.0 * std::cos(omega);
    const double a0 = 1.0 + alpha / a;

    Biquad biquad;
    biquad.b0 = (1.0 + alpha * a) / a0;
    biquad.b1 = c2 / a0;
    biquad.b2 = (1.0 - alpha * a) / a0;
    biquad.a1 = c2 / a0;
    biquad.a2 = (1.0 - alpha / a) / a0;
    return biquad;
}

void TenBandGraphicEQ::updateChangedBands() noexcept
{
    // Only bands whose gain changed: the others keep coefficients and state untouched.
    for (size_t b = 0; b < static_cast<size_t>(NUM_BANDS); ++b)
    {
        const float gain = bandGains[b].load(std::memory_order_relaxed);
        if (juce::exactlyEqual(gain, appliedGains[b]))
            continue;

        bands[b] = makePeak(sampleRate, static_cast<double>(BAND_FREQUENCIES[b]), gain);
        appliedGains[b] = gain;
    }
}

void TenBandGraphicEQ::clearState() noexcept
{
    std::fill(&state[0][0][0], &state[0][0][0] + MAX_CHANNELS * NUM_BANDS * 2, 0.0);
}

} // namespace flam
