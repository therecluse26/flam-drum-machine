// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "FlamEngine.h"
#include "VoiceManager.h"
#include "../Formats/FlamKitLoader.h"

namespace flam {

FlamEngine::FlamEngine()
    : voiceManager(std::make_unique<VoiceManager>())
    , kitLoader(std::make_unique<FlamKitLoader>())
{
    setPlayConfigDetails(0, 2, 44100.0, 512);
}

FlamEngine::~FlamEngine() = default;

void FlamEngine::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    currentBlockSize = samplesPerBlock;

    voiceManager->prepareToPlay(sampleRate, samplesPerBlock);

    // Pre-size to the maximum possible channel count (16 mic channels, matching the
    // 17-bus plugin layout: Bus 0 = stereo Main Mix, Buses 1–16 = mono per-channel).
    // Allocating the ceiling here means processBlock() never needs to resize on
    // the audio thread, which would risk heap allocation and priority inversion.
    internalBuffer.setSize(16, samplesPerBlock, false, false, true);

    AudioProcessorGraph::prepareToPlay(sampleRate, samplesPerBlock);
}

void FlamEngine::releaseResources()
{
    AudioProcessorGraph::releaseResources();

    voiceManager->releaseResources();
}

void FlamEngine::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;

    const int numSamples = juce::jmin(buffer.getNumSamples(), internalBuffer.getNumSamples());
    internalBuffer.clear();

    // Render up to each event, then apply it. A note-on at offset k sounds at exactly k,
    // and the choke, retrigger release or steal fade it causes starts there too.
    int rendered = 0;
    for (const auto metadata : midiMessages)
    {
        const int eventPos = juce::jlimit(0, juce::jmax(0, numSamples - 1), metadata.samplePosition);
        if (eventPos > rendered)
        {
            voiceManager->renderNextBlock(internalBuffer, rendered, eventPos - rendered);
            rendered = eventPos;
        }
        handleMidiEvent(metadata.getMessage());
    }

    if (rendered < numSamples)
        voiceManager->renderNextBlock(internalBuffer, rendered, numSamples - rendered);

    // Zero the legacy stereo output — callers use getMultiChannelBuffer() instead.
    // All post-render processing (EQ, compression, gain, mixing) lives in the Mixer layer.
    buffer.clear();

    midiMessages.clear();
}

void FlamEngine::loadKit(const juce::File& kitFile)
{
    // Do the loading synchronously - the caller is responsible for threading
    // This avoids nested thread launches which can cause race conditions
    auto kit = kitLoader->loadKit(kitFile);
    if (kit)
    {
        voiceManager->loadKit(std::move(kit));
    }
}

void FlamEngine::clearKit()
{
    voiceManager->clearKit();
}

void FlamEngine::setHumanizationAmount(float amount)
{
    humanization.store(juce::jlimit(0.0f, 1.0f, amount));
}

void FlamEngine::setLatencyCompensation(int samples)
{
    latencyCompensation.store(std::max(0, samples));
}

void FlamEngine::handleMidiEvent(const juce::MidiMessage& message)
{
    // Note-off is ignored: a drum hit is one-shot and plays its whole sample unless a
    // choke group, a same-note retrigger or a voice steal stops it.
    if (message.isNoteOn())
    {
        const float velocity = applyHumanization(message.getVelocity() / 127.0f);
        voiceManager->triggerNote(message.getNoteNumber(), velocity, 0);   // already at the event
    }
}

float FlamEngine::applyHumanization(float velocity)
{
    const float humanizationFactor = humanization.load();
    if (humanizationFactor > 0.0f)
    {
        float random;
        {
            const juce::SpinLock::ScopedLockType lock(randomLock);
            random = randomGenerator.nextFloat();
        }
        const float randomOffset = (random - 0.5f) * 2.0f * humanizationFactor * 0.1f;
        velocity = juce::jlimit(0.0f, 1.0f, velocity + randomOffset);
    }
    return velocity;
}

void FlamEngine::triggerNote(int midiNote, float velocity, int sampleOffset)
{
    velocity = applyHumanization(velocity);
    voiceManager->triggerNote(midiNote, velocity, sampleOffset);
}

void FlamEngine::seedRNG(uint64_t seed) noexcept
{
    {
        const juce::SpinLock::ScopedLockType lock(randomLock);
        randomGenerator = juce::Random(static_cast<juce::int64>(seed));
    }
    voiceManager->seedRNG(seed);
}

void FlamEngine::setOfflineMode(bool offline)
{
    voiceManager->setOfflineMode(offline);
}

void FlamEngine::setNonRealtime(bool isNonRealtime) noexcept
{
    AudioProcessorGraph::setNonRealtime(isNonRealtime);
    voiceManager->setNonRealtime(isNonRealtime);
}

uint64_t FlamEngine::getStreamUnderrunCount() const noexcept
{
    return voiceManager->getStreamUnderrunCount();
}

bool FlamEngine::isKitLoaded() const
{
    return voiceManager->isKitLoaded();
}

void FlamEngine::waitForKitLoaded() const
{
    voiceManager->waitForKitLoaded();
}

void FlamEngine::releaseNote(int midiNote, int sampleOffset)
{
    voiceManager->releaseNote(midiNote, sampleOffset);
}

int FlamEngine::getRequiredChannelCount() const
{
    return voiceManager->getRequiredChannelCount();
}

} // namespace flam