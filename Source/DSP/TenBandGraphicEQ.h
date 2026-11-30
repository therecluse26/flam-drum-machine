// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <atomic>

namespace flam {

/**
 * @brief 10-band graphic EQ: fixed-frequency peaking filters an octave apart.
 *
 * Each band can be adjusted from -12 dB to +12 dB. Up to MAX_CHANNELS channels, each with its
 * own filter state, so every channel is equalised identically.
 *
 * Threading: setEnabled(), setBandGain() and reset() may be called from any thread, including
 * the audio thread, while audio is processed: they only store atomics. process() picks the
 * change up at the start of its next block and recomputes the coefficients of the bands that
 * changed there, without allocating; the filter state is kept, so a gain change takes effect
 * at a block boundary as it always has. prepareToPlay() is not real-time safe and must not
 * run concurrently with process().
 */
class TenBandGraphicEQ
{
public:
    static constexpr int NUM_BANDS = 10;
    static constexpr int MAX_CHANNELS = 2;  // the master is stereo, channel strips are mono

    // Band centres, an octave apart.
    static constexpr float BAND_FREQUENCIES[NUM_BANDS] = {
        31.25f, 62.5f, 125.0f, 250.0f, 500.0f,
        1000.0f, 2000.0f, 4000.0f, 8000.0f, 16000.0f
    };

    static constexpr float MIN_GAIN_DB = -12.0f;
    static constexpr float MAX_GAIN_DB = 12.0f;

    TenBandGraphicEQ();
    ~TenBandGraphicEQ() = default;

    /**
     * @brief Prepare for processing at a sample rate; clears the filter state.
     * @param maximumBlockSize Unused: process() takes blocks of any size.
     */
    void prepareToPlay(double sampleRate, int maximumBlockSize);

    /**
     * @brief Equalise the first numSamples frames of the buffer in place.
     *
     * Processes exactly min(numSamples, buffer.getNumSamples()) frames of the first
     * MAX_CHANNELS channels; further channels are left as they are. The output does not depend
     * on how the audio is split into blocks. Real-time safe and allocation-free; does nothing
     * while disabled.
     */
    void process(juce::AudioBuffer<float>& buffer, int numSamples);

    /** Enable or bypass. Any thread. Enabling starts the filters from silence. */
    void setEnabled(bool shouldBeEnabled);
    bool isEnabled() const { return enabled.load(std::memory_order_relaxed); }

    /** Set a band's gain in dB, clamped to [MIN_GAIN_DB, MAX_GAIN_DB]. Any thread. */
    void setBandGain(int bandIndex, float gainDb);
    float getBandGain(int bandIndex) const;

    /** Every band to 0 dB (flat). Any thread. */
    void reset();

private:
    // One biquad (RBJ peaking filter), normalised so a0 = 1, in transposed direct form II.
    struct Biquad
    {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    };

    static Biquad makePeak(double sampleRate, double frequency, float gainDb) noexcept;
    void updateChangedBands() noexcept;  // audio thread
    void clearState() noexcept;          // audio thread (or prepareToPlay)

    // Written by any thread, read by process().
    std::atomic<bool> enabled{false};
    std::array<std::atomic<float>, NUM_BANDS> bandGains;  // dB
    std::atomic<bool> coefficientsNeedUpdate{true};       // set after a gain is stored
    std::atomic<bool> stateNeedsClear{false};             // set before enabling

    // process() (audio thread) only, and prepareToPlay().
    double sampleRate{44100.0};
    std::array<float, NUM_BANDS> appliedGains{};          // gain each band's coefficients are for
    std::array<Biquad, NUM_BANDS> bands;
    double state[MAX_CHANNELS][NUM_BANDS][2]{};           // z1, z2 per channel and band

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(TenBandGraphicEQ)
};

} // namespace flam
