// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "Mixer.h"
#include <cmath>

namespace flam {

namespace {

constexpr int kNumSaturationModes = 3;  // SaturationProcessor::Tape / Tube / Digital

int clampSaturationMode(int mode)
{
    return juce::jlimit(0, kNumSaturationModes - 1, mode);
}

// Values read back from a saved ValueTree are untrusted: a hand-edited or corrupt session can
// hold non-numeric text or inf/NaN. Fall back to the default instead of feeding NaN to the DSP.
float readFloat(const juce::ValueTree& tree, const juce::Identifier& name, float fallback)
{
    if (!tree.hasProperty(name))
        return fallback;

    const double value = tree.getProperty(name);
    return std::isfinite(value) ? static_cast<float>(value) : fallback;
}

int readInt(const juce::ValueTree& tree, const juce::Identifier& name, int fallback)
{
    return tree.hasProperty(name) ? static_cast<int>(tree.getProperty(name)) : fallback;
}

bool readBool(const juce::ValueTree& tree, const juce::Identifier& name, bool fallback)
{
    return tree.hasProperty(name) ? static_cast<bool>(tree.getProperty(name)) : fallback;
}

} // namespace

Mixer::Mixer()
{
    // Initialize with sensible defaults
    masterVolumeDb.store(0.0f);
    masterVolumeGain.store(1.0f);
}

// ============================================================================
// Configuration

void Mixer::setNumChannels(int numChannels, const std::vector<juce::String>& channelNames)
{
    numChannels = juce::jlimit(0, maxChannels, numChannels);

    const juce::ScopedWriteLock sl(channelsLock);

    channels.clear();
    channels.reserve(static_cast<size_t>(numChannels));

    for (int i = 0; i < numChannels; ++i)
    {
        auto strip = std::make_unique<ChannelStrip>();
        const auto index = static_cast<size_t>(i);
        strip->name = (index < channelNames.size()) ? channelNames[index] : "Channel " + juce::String(i + 1);
        channels.push_back(std::move(strip));
    }

    numChannelsCached.store(numChannels);
}

void Mixer::prepareToPlay(double sampleRate, int maximumBlockSize)
{
    const juce::ScopedWriteLock sl(channelsLock);

    currentSampleRate = sampleRate;
    maxBlockSize = maximumBlockSize;

    // Prepare master FX
    masterEQ.prepareToPlay(sampleRate, maximumBlockSize);
    masterSaturation.prepareToPlay(sampleRate);
    masterCompressor.prepareToPlay(sampleRate);
    masterLimiter.prepareToPlay(sampleRate);

    // Allocate master FX buffer (stereo)
    masterFXBuffer.setSize(2, maximumBlockSize, false, false, true);

    // Prepare channel FX and allocate per-channel buffers
    channelFXBuffers.clear();
    channelFXBuffers.reserve(channels.size());

    for (auto& channel : channels)
    {
        channel->eq.prepareToPlay(sampleRate, maximumBlockSize);
        channel->saturation.prepareToPlay(sampleRate);
        channel->compressor.prepareToPlay(sampleRate);

        // Allocate mono buffer for this channel
        juce::AudioBuffer<float> buffer(1, maximumBlockSize);
        channelFXBuffers.push_back(std::move(buffer));
    }
}

// ============================================================================
// Output routing

void Mixer::setChannelOutput(int channelIndex, OutputDestination output)
{
    // Out-of-range destinations (e.g. from a corrupt session) would index past the output
    // buses in routeChannelToBus(); fall back to the Main Mix instead.
    int dest = static_cast<int>(output);
    if (dest < static_cast<int>(OutputDestination::MainMix) || dest > static_cast<int>(OutputDestination::Bus16))
        dest = static_cast<int>(OutputDestination::MainMix);

    withChannel(channelIndex, [dest](ChannelStrip& ch) { ch.outputDestination.store(dest); });
}

Mixer::OutputDestination Mixer::getChannelOutput(int channelIndex) const
{
    return readChannel(channelIndex, OutputDestination::MainMix, [](const ChannelStrip& ch) {
        return static_cast<OutputDestination>(ch.outputDestination.load());
    });
}

// ============================================================================
// Per-channel controls

void Mixer::setChannelVolume(int channelIndex, float volumeDb)
{
    volumeDb = juce::jlimit(-96.0f, 6.0f, volumeDb);
    const float gain = dbToGain(volumeDb);

    withChannel(channelIndex, [volumeDb, gain](ChannelStrip& ch) {
        ch.volumeDb.store(volumeDb);
        ch.volumeGain.store(gain);
    });
}

float Mixer::getChannelVolume(int channelIndex) const
{
    return readChannel(channelIndex, 0.0f, [](const ChannelStrip& ch) { return ch.volumeDb.load(); });
}

void Mixer::setChannelPan(int channelIndex, float pan)
{
    pan = juce::jlimit(-1.0f, 1.0f, pan);
    withChannel(channelIndex, [pan](ChannelStrip& ch) { ch.pan.store(pan); });
}

float Mixer::getChannelPan(int channelIndex) const
{
    return readChannel(channelIndex, 0.0f, [](const ChannelStrip& ch) { return ch.pan.load(); });
}

void Mixer::setChannelSolo(int channelIndex, bool solo)
{
    withChannel(channelIndex, [solo](ChannelStrip& ch) { ch.solo.store(solo); });
}

bool Mixer::isChannelSolo(int channelIndex) const
{
    return readChannel(channelIndex, false, [](const ChannelStrip& ch) { return ch.solo.load(); });
}

void Mixer::setChannelMute(int channelIndex, bool mute)
{
    withChannel(channelIndex, [mute](ChannelStrip& ch) { ch.mute.store(mute); });
}

bool Mixer::isChannelMute(int channelIndex) const
{
    return readChannel(channelIndex, false, [](const ChannelStrip& ch) { return ch.mute.load(); });
}

// ============================================================================
// Per-channel EQ controls

void Mixer::setChannelEQEnabled(int channelIndex, bool enabled)
{
    withChannel(channelIndex, [enabled](ChannelStrip& ch) { ch.eq.setEnabled(enabled); });
}

bool Mixer::isChannelEQEnabled(int channelIndex) const
{
    return readChannel(channelIndex, false, [](const ChannelStrip& ch) { return ch.eq.isEnabled(); });
}

void Mixer::setChannelEQBandGain(int channelIndex, int bandIndex, float gainDb)
{
    withChannel(channelIndex, [bandIndex, gainDb](ChannelStrip& ch) { ch.eq.setBandGain(bandIndex, gainDb); });
}

float Mixer::getChannelEQBandGain(int channelIndex, int bandIndex) const
{
    return readChannel(channelIndex, 0.0f, [bandIndex](const ChannelStrip& ch) { return ch.eq.getBandGain(bandIndex); });
}

// ============================================================================
// Per-channel saturation controls

void Mixer::setChannelSaturationEnabled(int channelIndex, bool enabled)
{
    withChannel(channelIndex, [enabled](ChannelStrip& ch) { ch.saturation.setEnabled(enabled); });
}

bool Mixer::isChannelSaturationEnabled(int channelIndex) const
{
    return readChannel(channelIndex, false, [](const ChannelStrip& ch) { return ch.saturation.isEnabled(); });
}

void Mixer::setChannelSaturationAmount(int channelIndex, float amount)
{
    withChannel(channelIndex, [amount](ChannelStrip& ch) { ch.saturation.setAmount(amount); });
}

float Mixer::getChannelSaturationAmount(int channelIndex) const
{
    return readChannel(channelIndex, 0.0f, [](const ChannelStrip& ch) { return ch.saturation.getAmount(); });
}

void Mixer::setChannelSaturationMode(int channelIndex, int mode)
{
    const auto safeMode = static_cast<SaturationProcessor::Mode>(clampSaturationMode(mode));
    withChannel(channelIndex, [safeMode](ChannelStrip& ch) { ch.saturation.setMode(safeMode); });
}

int Mixer::getChannelSaturationMode(int channelIndex) const
{
    return readChannel(channelIndex, 0, [](const ChannelStrip& ch) { return static_cast<int>(ch.saturation.getMode()); });
}

// ============================================================================
// Per-channel compressor controls

void Mixer::setChannelCompressorEnabled(int channelIndex, bool enabled)
{
    withChannel(channelIndex, [enabled](ChannelStrip& ch) { ch.compressor.setEnabled(enabled); });
}

bool Mixer::isChannelCompressorEnabled(int channelIndex) const
{
    return readChannel(channelIndex, false, [](const ChannelStrip& ch) { return ch.compressor.isEnabled(); });
}

void Mixer::setChannelCompressorThreshold(int channelIndex, float thresholdDb)
{
    withChannel(channelIndex, [thresholdDb](ChannelStrip& ch) { ch.compressor.setThreshold(thresholdDb); });
}

float Mixer::getChannelCompressorThreshold(int channelIndex) const
{
    return readChannel(channelIndex, -10.0f, [](const ChannelStrip& ch) { return ch.compressor.getThreshold(); });
}

void Mixer::setChannelCompressorRatio(int channelIndex, float ratio)
{
    withChannel(channelIndex, [ratio](ChannelStrip& ch) { ch.compressor.setRatio(ratio); });
}

float Mixer::getChannelCompressorRatio(int channelIndex) const
{
    return readChannel(channelIndex, 4.0f, [](const ChannelStrip& ch) { return ch.compressor.getRatio(); });
}

void Mixer::setChannelCompressorAttack(int channelIndex, float attackMs)
{
    withChannel(channelIndex, [attackMs](ChannelStrip& ch) { ch.compressor.setAttack(attackMs); });
}

float Mixer::getChannelCompressorAttack(int channelIndex) const
{
    return readChannel(channelIndex, 5.0f, [](const ChannelStrip& ch) { return ch.compressor.getAttack(); });
}

void Mixer::setChannelCompressorRelease(int channelIndex, float releaseMs)
{
    withChannel(channelIndex, [releaseMs](ChannelStrip& ch) { ch.compressor.setRelease(releaseMs); });
}

float Mixer::getChannelCompressorRelease(int channelIndex) const
{
    return readChannel(channelIndex, 100.0f, [](const ChannelStrip& ch) { return ch.compressor.getRelease(); });
}

void Mixer::setChannelCompressorMakeupGain(int channelIndex, float gainDb)
{
    withChannel(channelIndex, [gainDb](ChannelStrip& ch) { ch.compressor.setMakeupGain(gainDb); });
}

float Mixer::getChannelCompressorMakeupGain(int channelIndex) const
{
    return readChannel(channelIndex, 0.0f, [](const ChannelStrip& ch) { return ch.compressor.getMakeupGain(); });
}

// ============================================================================
// Master controls

void Mixer::setMasterVolume(float volumeDb)
{
    volumeDb = juce::jlimit(-96.0f, 6.0f, volumeDb);
    masterVolumeDb.store(volumeDb);
    masterVolumeGain.store(dbToGain(volumeDb));
}

// Master EQ
void Mixer::setMasterEQEnabled(bool enabled)
{
    masterEQ.setEnabled(enabled);
}

bool Mixer::isMasterEQEnabled() const
{
    return masterEQ.isEnabled();
}

void Mixer::setMasterEQBandGain(int bandIndex, float gainDb)
{
    masterEQ.setBandGain(bandIndex, gainDb);
}

float Mixer::getMasterEQBandGain(int bandIndex) const
{
    return masterEQ.getBandGain(bandIndex);
}

// Master Saturation
void Mixer::setMasterSaturationEnabled(bool enabled)
{
    masterSaturation.setEnabled(enabled);
}

bool Mixer::isMasterSaturationEnabled() const
{
    return masterSaturation.isEnabled();
}

void Mixer::setMasterSaturationAmount(float amount)
{
    masterSaturation.setAmount(amount);
}

float Mixer::getMasterSaturationAmount() const
{
    return masterSaturation.getAmount();
}

void Mixer::setMasterSaturationMode(int mode)
{
    masterSaturation.setMode(static_cast<SaturationProcessor::Mode>(clampSaturationMode(mode)));
}

int Mixer::getMasterSaturationMode() const
{
    return static_cast<int>(masterSaturation.getMode());
}

// Master Compressor
void Mixer::setMasterCompressorEnabled(bool enabled)
{
    masterCompressor.setEnabled(enabled);
}

bool Mixer::isMasterCompressorEnabled() const
{
    return masterCompressor.isEnabled();
}

void Mixer::setMasterCompressorThreshold(float thresholdDb)
{
    masterCompressor.setThreshold(thresholdDb);
}

float Mixer::getMasterCompressorThreshold() const
{
    return masterCompressor.getThreshold();
}

void Mixer::setMasterCompressorRatio(float ratio)
{
    masterCompressor.setRatio(ratio);
}

float Mixer::getMasterCompressorRatio() const
{
    return masterCompressor.getRatio();
}

void Mixer::setMasterCompressorAttack(float attackMs)
{
    masterCompressor.setAttack(attackMs);
}

float Mixer::getMasterCompressorAttack() const
{
    return masterCompressor.getAttack();
}

void Mixer::setMasterCompressorRelease(float releaseMs)
{
    masterCompressor.setRelease(releaseMs);
}

float Mixer::getMasterCompressorRelease() const
{
    return masterCompressor.getRelease();
}

void Mixer::setMasterCompressorMakeupGain(float gainDb)
{
    masterCompressor.setMakeupGain(gainDb);
}

float Mixer::getMasterCompressorMakeupGain() const
{
    return masterCompressor.getMakeupGain();
}

// Master Limiter
void Mixer::setMasterLimiterEnabled(bool enabled)
{
    masterLimiter.setEnabled(enabled);
}

bool Mixer::isMasterLimiterEnabled() const
{
    return masterLimiter.isEnabled();
}

void Mixer::setMasterLimiterThreshold(float thresholdDb)
{
    masterLimiter.setThreshold(thresholdDb);
}

float Mixer::getMasterLimiterThreshold() const
{
    return masterLimiter.getThreshold();
}

void Mixer::setMasterLimiterRelease(float releaseMs)
{
    masterLimiter.setRelease(releaseMs);
}

float Mixer::getMasterLimiterRelease() const
{
    return masterLimiter.getRelease();
}

// ============================================================================
// Audio processing

void Mixer::process(
    const juce::AudioBuffer<float>& multiChannelInput,
    juce::AudioBuffer<float>& allOutputBuses,
    int numSamples)
{
    // Clear all output buses
    allOutputBuses.clear(0, numSamples);

    // Check if any Main Mix channels are soloed
    bool anySoloed = false;
    for (const auto& channel : channels)
    {
        if (channel->outputDestination.load() == 0 && channel->solo.load())
        {
            anySoloed = true;
            break;
        }
    }

    // Process each channel
    for (size_t chIdx = 0; chIdx < channels.size(); ++chIdx)
    {
        if (chIdx >= static_cast<size_t>(multiChannelInput.getNumChannels()))
            break;

        auto& channel = *channels[chIdx];
        const int outputDest = channel.outputDestination.load();

        if (outputDest == 0)
        {
            // Route to Main Mix (bus 0) with internal processing
            processChannelToMainMix(chIdx, channel, multiChannelInput, allOutputBuses, numSamples, anySoloed);
        }
        else
        {
            // Route directly to DAW bus (bypass internal mixer)
            routeChannelToBus(chIdx, outputDest, multiChannelInput, allOutputBuses, numSamples);
        }
    }

    // Process Master FX chain on Main Mix
    // Use pre-allocated stereo buffer for master FX processing
    masterFXBuffer.clear(0, numSamples);

    // Copy Main Mix to master FX buffer
    if (allOutputBuses.getNumChannels() >= 2)
    {
        masterFXBuffer.copyFrom(0, 0, allOutputBuses, 0, 0, numSamples);  // L
        masterFXBuffer.copyFrom(1, 0, allOutputBuses, 1, 0, numSamples);  // R

        // Process Master FX chain in order: EQ → Saturation → Compressor → Limiter
        if (masterEQ.isEnabled())
            masterEQ.process(masterFXBuffer, numSamples);

        if (masterSaturation.isEnabled())
            masterSaturation.process(masterFXBuffer, numSamples);

        if (masterCompressor.isEnabled())
            masterCompressor.process(masterFXBuffer, numSamples);

        if (masterLimiter.isEnabled())
            masterLimiter.process(masterFXBuffer, numSamples);

        // Apply master volume
        const float masterGain = masterVolumeGain.load();
        masterFXBuffer.applyGain(0, numSamples, masterGain);

        // Copy processed master back to output
        allOutputBuses.copyFrom(0, 0, masterFXBuffer, 0, 0, numSamples);  // L
        allOutputBuses.copyFrom(1, 0, masterFXBuffer, 1, 0, numSamples);  // R

        // Update master peak meter with fast visual decay
        float masterPeakThisBlock = std::max(
            masterFXBuffer.getMagnitude(0, 0, numSamples),
            masterFXBuffer.getMagnitude(1, 0, numSamples)
        );

        // Fast decay: meter should drop noticeably after each block
        // At 44.1kHz with 128-sample blocks = ~345 blocks/sec
        // This decay rate gives smooth but responsive meter behavior
        float currentMasterPeak = masterPeakLevel.load();
        const float decayFactor = 0.93f;  // Drops to ~1% in 0.5 seconds
        float newMasterPeak = std::max(masterPeakThisBlock, currentMasterPeak * decayFactor);

        if (newMasterPeak > 1.0f)
            masterClipped.store(true);

        masterPeakLevel.store(newMasterPeak);
    }
}

void Mixer::processChannelToMainMix(
    size_t chIdx,
    ChannelStrip& channel,
    const juce::AudioBuffer<float>& multiChannelInput,
    juce::AudioBuffer<float>& allOutputBuses,
    int numSamples,
    bool anySoloed)
{
    // Determine if this channel should be audible
    bool audible = true;

    if (channel.mute.load())
        audible = false;

    if (anySoloed && !channel.solo.load())
        audible = false;

    if (!audible)
        return;

    // Defensive: FX buffers must match the channel count (see the Mixer.h contract — callers
    // pair setNumChannels() with prepareToPlay() under suspended processing). If a caller ever
    // resizes channels without re-preparing, emit silence for this channel instead of indexing
    // out of bounds. Single comparison only, so it stays real-time safe.
    if (chIdx >= channelFXBuffers.size())
        return;

    // Use pre-allocated mono buffer for FX processing
    auto& channelBuffer = channelFXBuffers[chIdx];
    channelBuffer.clear(0, numSamples);
    channelBuffer.copyFrom(0, 0, multiChannelInput, static_cast<int>(chIdx), 0, numSamples);

    // Process FX chain in order: EQ → Saturation → Compressor
    if (channel.eq.isEnabled())
        channel.eq.process(channelBuffer, numSamples);

    if (channel.saturation.isEnabled())
        channel.saturation.process(channelBuffer, numSamples);

    if (channel.compressor.isEnabled())
        channel.compressor.process(channelBuffer, numSamples);

    // Get channel parameters
    const float gain = channel.volumeGain.load();
    const float pan = channel.pan.load();

    // Calculate stereo pan gains (constant power panning)
    const float panAngle = (pan + 1.0f) * juce::MathConstants<float>::pi / 4.0f;
    const float leftGain = std::cos(panAngle) * gain;
    const float rightGain = std::sin(panAngle) * gain;

    // Add channel to Main Mix (bus 0)
    if (allOutputBuses.getNumChannels() >= 2)
    {
        const float* processedData = channelBuffer.getReadPointer(0);
        float* leftOutput = allOutputBuses.getWritePointer(0);   // Main Mix L
        float* rightOutput = allOutputBuses.getWritePointer(1);  // Main Mix R

        float peakThisBlock = 0.0f;

        for (int i = 0; i < numSamples; ++i)
        {
            const float sample = processedData[i];
            leftOutput[i] += sample * leftGain;
            rightOutput[i] += sample * rightGain;

            peakThisBlock = std::max(peakThisBlock, std::abs(sample));
        }

        // Update peak meter with fast visual decay
        // Fast decay: meter should drop noticeably after each block
        float currentPeak = channel.peakLevel.load();
        const float decayFactor = 0.93f;  // Drops to ~1% in 0.5 seconds
        float newPeak = std::max(peakThisBlock, currentPeak * decayFactor);

        if (newPeak > 1.0f)
            channels[chIdx]->clipped.store(true);

        channels[chIdx]->peakLevel.store(newPeak);
    }
}

void Mixer::routeChannelToBus(
    size_t chIdx,
    int busIndex,
    const juce::AudioBuffer<float>& multiChannelInput,
    juce::AudioBuffer<float>& allOutputBuses,
    int numSamples)
{
    // Calculate output channel offset for this bus
    // Bus 0 = channels 0-1 (Main Mix stereo)
    // Bus 1 = channel 2 (mono)
    // Bus 2 = channel 3 (mono)
    // etc.
    const int outputChannelIndex = 2 + (busIndex - 1);

    if (outputChannelIndex >= allOutputBuses.getNumChannels())
        return;  // Safety check

    // Copy channel directly to output bus (no processing)
    const float* inputData = multiChannelInput.getReadPointer(static_cast<int>(chIdx));
    float* outputData = allOutputBuses.getWritePointer(outputChannelIndex);

    float peakThisBlock = 0.0f;

    for (int i = 0; i < numSamples; ++i)
    {
        outputData[i] = inputData[i];
        peakThisBlock = std::max(peakThisBlock, std::abs(inputData[i]));
    }

    // Update peak meter with fast visual decay
    float currentPeak = channels[chIdx]->peakLevel.load();
    const float decayFactor = 0.93f;  // Drops to ~1% in 0.5 seconds
    float newPeak = std::max(peakThisBlock, currentPeak * decayFactor);

    if (newPeak > 1.0f)
        channels[chIdx]->clipped.store(true);

    channels[chIdx]->peakLevel.store(newPeak);
}

// ============================================================================
// Metering

float Mixer::getChannelPeakLevel(int channelIndex) const
{
    return readChannel(channelIndex, 0.0f, [](const ChannelStrip& ch) { return ch.peakLevel.load(); });
}

void Mixer::resetClipIndicators()
{
    {
        const juce::ScopedReadLock sl(channelsLock);
        for (auto& channel : channels)
            channel->clipped.store(false);
    }

    masterClipped.store(false);
}

// ============================================================================
// Bus info

int Mixer::getNumRequiredOutputBuses() const
{
    // Main Mix (stereo) + one mono bus per channel
    return 1 + getNumChannels();
}

juce::String Mixer::getBusName(int busIndex) const
{
    if (busIndex == 0)
        return "Main Mix";

    return readChannel(busIndex - 1, "Bus " + juce::String(busIndex),
                       [](const ChannelStrip& ch) { return ch.name; });
}

// ============================================================================
// State persistence

juce::ValueTree Mixer::getState() const
{
    juce::ValueTree state("MixerState");

    state.setProperty("masterVolume", masterVolumeDb.load(), nullptr);
    state.setProperty("masterEQEnabled", masterEQ.isEnabled(), nullptr);

    // Master EQ bands
    for (int band = 0; band < TenBandGraphicEQ::NUM_BANDS; ++band)
    {
        juce::String bandProp = "masterEQBand" + juce::String(band);
        state.setProperty(bandProp, masterEQ.getBandGain(band), nullptr);
    }

    state.setProperty("masterSatEnabled", masterSaturation.isEnabled(), nullptr);
    state.setProperty("masterSatAmount", masterSaturation.getAmount(), nullptr);
    state.setProperty("masterSatMode", static_cast<int>(masterSaturation.getMode()), nullptr);

    state.setProperty("masterCompEnabled", masterCompressor.isEnabled(), nullptr);
    state.setProperty("masterCompThreshold", masterCompressor.getThreshold(), nullptr);
    state.setProperty("masterCompRatio", masterCompressor.getRatio(), nullptr);
    state.setProperty("masterCompAttack", masterCompressor.getAttack(), nullptr);
    state.setProperty("masterCompRelease", masterCompressor.getRelease(), nullptr);
    state.setProperty("masterCompMakeup", masterCompressor.getMakeupGain(), nullptr);

    state.setProperty("masterLimiterEnabled", masterLimiter.isEnabled(), nullptr);
    state.setProperty("masterLimiterThreshold", masterLimiter.getThreshold(), nullptr);
    state.setProperty("masterLimiterRelease", masterLimiter.getRelease(), nullptr);

    // Channel states — one consistent snapshot of the channel list
    const juce::ScopedReadLock sl(channelsLock);

    for (size_t i = 0; i < channels.size(); ++i)
    {
        juce::ValueTree channelState("Channel");
        channelState.setProperty("index", static_cast<int>(i), nullptr);
        channelState.setProperty("name", channels[i]->name, nullptr);
        channelState.setProperty("outputDest", channels[i]->outputDestination.load(), nullptr);
        channelState.setProperty("volume", channels[i]->volumeDb.load(), nullptr);
        channelState.setProperty("pan", channels[i]->pan.load(), nullptr);
        channelState.setProperty("solo", channels[i]->solo.load(), nullptr);
        channelState.setProperty("mute", channels[i]->mute.load(), nullptr);

        // FX parameters
        channelState.setProperty("eqEnabled", channels[i]->eq.isEnabled(), nullptr);
        for (int band = 0; band < TenBandGraphicEQ::NUM_BANDS; ++band)
        {
            juce::String bandProp = "eqBand" + juce::String(band);
            channelState.setProperty(bandProp, channels[i]->eq.getBandGain(band), nullptr);
        }

        channelState.setProperty("satEnabled", channels[i]->saturation.isEnabled(), nullptr);
        channelState.setProperty("satAmount", channels[i]->saturation.getAmount(), nullptr);
        channelState.setProperty("satMode", static_cast<int>(channels[i]->saturation.getMode()), nullptr);

        channelState.setProperty("compEnabled", channels[i]->compressor.isEnabled(), nullptr);
        channelState.setProperty("compThreshold", channels[i]->compressor.getThreshold(), nullptr);
        channelState.setProperty("compRatio", channels[i]->compressor.getRatio(), nullptr);
        channelState.setProperty("compAttack", channels[i]->compressor.getAttack(), nullptr);
        channelState.setProperty("compRelease", channels[i]->compressor.getRelease(), nullptr);
        channelState.setProperty("compMakeup", channels[i]->compressor.getMakeupGain(), nullptr);

        state.appendChild(channelState, nullptr);
    }

    return state;
}

void Mixer::setState(const juce::ValueTree& state)
{
    if (!state.isValid() || state.getType() != juce::Identifier("MixerState"))
        return;

    // Restore master settings
    setMasterVolume(readFloat(state, "masterVolume", 0.0f));
    setMasterEQEnabled(readBool(state, "masterEQEnabled", false));

    for (int band = 0; band < TenBandGraphicEQ::NUM_BANDS; ++band)
    {
        juce::String bandProp = "masterEQBand" + juce::String(band);
        setMasterEQBandGain(band, readFloat(state, bandProp, 0.0f));
    }

    setMasterSaturationEnabled(readBool(state, "masterSatEnabled", false));
    setMasterSaturationAmount(readFloat(state, "masterSatAmount", 0.5f));
    setMasterSaturationMode(readInt(state, "masterSatMode", 0));

    setMasterCompressorEnabled(readBool(state, "masterCompEnabled", false));
    setMasterCompressorThreshold(readFloat(state, "masterCompThreshold", -10.0f));
    setMasterCompressorRatio(readFloat(state, "masterCompRatio", 4.0f));
    setMasterCompressorAttack(readFloat(state, "masterCompAttack", 5.0f));
    setMasterCompressorRelease(readFloat(state, "masterCompRelease", 100.0f));
    setMasterCompressorMakeupGain(readFloat(state, "masterCompMakeup", 0.0f));

    setMasterLimiterEnabled(readBool(state, "masterLimiterEnabled", false));
    setMasterLimiterThreshold(readFloat(state, "masterLimiterThreshold", -0.1f));
    setMasterLimiterRelease(readFloat(state, "masterLimiterRelease", 50.0f));

    // Restore channel settings (matched by index; each setter re-checks the index under
    // the channel lock, so a concurrent setNumChannels() cannot be indexed past)
    for (int i = 0; i < state.getNumChildren(); ++i)
    {
        juce::ValueTree channelState = state.getChild(i);
        if (!channelState.isValid() || channelState.getType() != juce::Identifier("Channel"))
            continue;

        const int channelIndex = readInt(channelState, "index", -1);
        if (channelIndex < 0 || channelIndex >= getNumChannels())
            continue;

        setChannelOutput(channelIndex, static_cast<OutputDestination>(readInt(channelState, "outputDest", 0)));
        setChannelVolume(channelIndex, readFloat(channelState, "volume", 0.0f));
        setChannelPan(channelIndex, readFloat(channelState, "pan", 0.0f));
        setChannelSolo(channelIndex, readBool(channelState, "solo", false));
        setChannelMute(channelIndex, readBool(channelState, "mute", false));

        setChannelEQEnabled(channelIndex, readBool(channelState, "eqEnabled", false));
        for (int band = 0; band < TenBandGraphicEQ::NUM_BANDS; ++band)
        {
            juce::String bandProp = "eqBand" + juce::String(band);
            setChannelEQBandGain(channelIndex, band, readFloat(channelState, bandProp, 0.0f));
        }

        setChannelSaturationEnabled(channelIndex, readBool(channelState, "satEnabled", false));
        setChannelSaturationAmount(channelIndex, readFloat(channelState, "satAmount", 0.5f));
        setChannelSaturationMode(channelIndex, readInt(channelState, "satMode", 0));

        setChannelCompressorEnabled(channelIndex, readBool(channelState, "compEnabled", false));
        setChannelCompressorThreshold(channelIndex, readFloat(channelState, "compThreshold", -10.0f));
        setChannelCompressorRatio(channelIndex, readFloat(channelState, "compRatio", 4.0f));
        setChannelCompressorAttack(channelIndex, readFloat(channelState, "compAttack", 5.0f));
        setChannelCompressorRelease(channelIndex, readFloat(channelState, "compRelease", 100.0f));
        setChannelCompressorMakeupGain(channelIndex, readFloat(channelState, "compMakeup", 0.0f));
    }
}

std::vector<juce::String> Mixer::getChannelNamesFromState(const juce::ValueTree& state)
{
    std::vector<juce::String> names;

    if (!state.isValid() || state.getType() != juce::Identifier("MixerState"))
        return names;

    for (const auto& channelState : state)
    {
        if (channelState.getType() != juce::Identifier("Channel"))
            continue;

        const int index = readInt(channelState, "index", -1);
        if (index < 0 || index >= maxChannels)
            continue;

        if (index >= static_cast<int>(names.size()))
            names.resize(static_cast<size_t>(index) + 1);

        names[static_cast<size_t>(index)] = channelState.getProperty("name").toString();
    }

    for (size_t i = 0; i < names.size(); ++i)
        if (names[i].isEmpty())
            names[i] = "Channel " + juce::String(static_cast<int>(i) + 1);

    return names;
}

// ============================================================================
// Helper functions

float Mixer::dbToGain(float db) const
{
    return std::pow(10.0f, db / 20.0f);
}

float Mixer::gainToDb(float gain) const
{
    return 20.0f * std::log10(gain);
}

} // namespace flam
