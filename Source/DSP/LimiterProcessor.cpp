// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "LimiterProcessor.h"

namespace flam {

LimiterProcessor::LimiterProcessor()
{
    // Set conservative defaults
    thresholdDb.store(-0.1f);  // Just below 0 dBFS
    releaseMs.store(50.0f);     // Fast release for transparency
}

void LimiterProcessor::prepareToPlay(double sr)
{
    sampleRate = sr;
    envelope = 0.0f;
}

void LimiterProcessor::process(juce::AudioBuffer<float>& buffer, int numSamples)
{
    // Early return if bypassed
    if (!enabled.load())
        return;

    // Load parameters once per block for consistency
    const float threshold = thresholdDb.load();
    const float release = releaseMs.load() / 1000.0f;  // Convert to seconds

    // Calculate release coefficient
    const float releaseCoeff = std::exp(-1.0f / (release * static_cast<float>(sampleRate)));

    // Linked detection: one envelope follows the loudest channel, sample by sample, and every
    // channel gets the same gain, so no channel passes the threshold and the balance is kept.
    const int numChannels = buffer.getNumChannels();
    const int frames = juce::jmin(numSamples, buffer.getNumSamples());
    float* const* data = buffer.getArrayOfWritePointers();

    for (int i = 0; i < frames; ++i)
    {
        float peak = 0.0f;
        for (int ch = 0; ch < numChannels; ++ch)
            peak = juce::jmax(peak, std::abs(data[ch][i]));

        // Convert to dB (add small value to avoid log(0))
        const float inputLevelDb = 20.0f * std::log10(peak + 1e-6f);

        // Envelope follower with instant attack
        if (inputLevelDb > envelope)
        {
            // Instant attack for limiter
            envelope = inputLevelDb;
        }
        else
        {
            // Release: signal below envelope
            envelope = releaseCoeff * envelope + (1.0f - releaseCoeff) * inputLevelDb;
        }

        // Calculate gain reduction (hard limiting = infinite ratio)
        float gainReductionDb = 0.0f;
        if (envelope > threshold)
        {
            // Reduce by full amount over threshold
            gainReductionDb = envelope - threshold;
        }

        // Convert gain reduction to linear
        const float gain = std::pow(10.0f, -gainReductionDb / 20.0f);

        for (int ch = 0; ch < numChannels; ++ch)
            data[ch][i] *= gain;
    }
}

void LimiterProcessor::setThreshold(float newThreshold)
{
    newThreshold = juce::jlimit(-1.0f, 0.0f, newThreshold);
    thresholdDb.store(newThreshold);
}

void LimiterProcessor::setRelease(float newRelease)
{
    newRelease = juce::jlimit(10.0f, 500.0f, newRelease);
    releaseMs.store(newRelease);
}

void LimiterProcessor::reset()
{
    envelope = 0.0f;
}

} // namespace flam
