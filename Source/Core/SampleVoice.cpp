// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "SampleVoice.h"
#include "SampleStreamingManager.h"
#include "../Formats/FlamKitLoader.h"
#include <cmath>
#include <limits>

namespace flam {

namespace {
constexpr float QUICK_RELEASE_SECONDS = 0.040f;
constexpr juce::int64 RELEASE_MARGIN_FRAMES = 4;  // ADSR float rounding
constexpr juce::int64 NEVER = std::numeric_limits<juce::int64>::max();
}

SampleVoice::SampleVoice(SampleStreamingManager* streamingManager, int slot)
    : streamer(streamingManager)
    , streamSlot(slot)
{
    // Default ADSR: fast attack, short decay, full sustain, short release
    envParams.attack = 0.001f;
    envParams.decay = 0.1f;
    envParams.sustain = 1.0f;
    envParams.release = 0.05f;
}

SampleVoice::~SampleVoice() = default;

void SampleVoice::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    juce::ignoreUnused(samplesPerBlock);
    targetSampleRate = sampleRate;
    envelope.setSampleRate(sampleRate);
    envelope.setParameters(envParams);
    reset();
}

void SampleVoice::reset()
{
    if (streaming && streamer != nullptr)
        streamer->closeStream(streamSlot);
    streaming = false;
    ringChannels = 0;

    active.store(false, std::memory_order_release);
    currentLayer = nullptr;
    preload = nullptr;
    numChannels = 0;
    preloadFrames = totalFrames = 0;
    hostPos = endHostFrame = sampleEndHostFrame = 0;
    releaseEndHostFrame = fadeEndHostFrame = NEVER;
    startDelay = 0;
    age = 0;
    velocity = 0.0f;
    envelope.reset();

    fadingOut = false;
    fadeOutSamplesRemaining = 0;
    fadeOutTotalSamples = 1;
}

void SampleVoice::finish()
{
    active.store(false, std::memory_order_release);
    if (streaming && streamer != nullptr)
        streamer->closeStream(streamSlot);
    streaming = false;
}

void SampleVoice::startNote(const SampleLayer& layer, float noteVelocity, int delay)
{
    reset();

    if (!layer.preloadBuffer || layer.preloadBuffer->getNumSamples() == 0)
        return;

    currentLayer = &layer;
    preload = layer.preloadBuffer.get();
    numChannels = preload->getNumChannels();
    totalFrames = layer.totalSampleLength > 0 ? layer.totalSampleLength
                                              : static_cast<juce::int64>(preload->getNumSamples());
    preloadFrames = juce::jmin(static_cast<juce::int64>(preload->getNumSamples()), totalFrames);

    rate = (layer.sourceSampleRate > 0.0 && targetSampleRate > 0.0)
         ? layer.sourceSampleRate / targetSampleRate : 1.0;
    unityRate = juce::exactlyEqual(rate, 1.0);

    velocity = noteVelocity;
    gain = layer.gain;
    startDelay = juce::jmax(0, delay);

    // Host frame at which the source runs out: the first h with h * rate >= frames.
    auto hostFramesFor = [this](juce::int64 sourceFrames)
    {
        if (unityRate)
            return sourceFrames;
        auto h = static_cast<juce::int64>(std::ceil(static_cast<double>(sourceFrames) / rate));
        while (h > 0 && static_cast<double>(h - 1) * rate >= static_cast<double>(sourceFrames))
            --h;
        while (static_cast<double>(h) * rate < static_cast<double>(sourceFrames))
            ++h;
        return h;
    };

    sampleEndHostFrame = hostFramesFor(totalFrames);

    if (totalFrames > preloadFrames)
    {
        ringChannels = streamer != nullptr ? juce::jmin(numChannels, streamer->getPoolChannels()) : 0;
        streaming = ringChannels > 0
                 && streamer->openStream(streamSlot, layer, preloadFrames, totalFrames, ringChannels, rate);

        if (!streaming)
            sampleEndHostFrame = hostFramesFor(preloadFrames);   // no ring: play what's in RAM
    }
    endHostFrame = sampleEndHostFrame;

    envelope.noteOn();
    active.store(true, std::memory_order_release);
}

void SampleVoice::stopNote()
{
    envelope.noteOff();
    releaseEndHostFrame = hostPos + releaseFrames(envelope.getParameters().release);
    updatePlaybackEnd();
}

void SampleVoice::forceQuickRelease()
{
    // Short release for a smooth crossfade on retrigger/choke, without pops.
    juce::ADSR::Parameters fastParams = envParams;
    fastParams.release = QUICK_RELEASE_SECONDS;
    envelope.setParameters(fastParams);
    envelope.noteOff();
    releaseEndHostFrame = hostPos + releaseFrames(QUICK_RELEASE_SECONDS);
    updatePlaybackEnd();
}

void SampleVoice::beginFadeOut(int durationSamples)
{
    // Linear ramp applied multiplicatively on top of the ADSR, so a stolen voice ramps
    // to silence instead of hard-cutting.
    const int safeLen = juce::jmax(1, durationSamples);
    fadeOutTotalSamples = safeLen;
    fadeOutSamplesRemaining = safeLen;
    fadingOut = true;
    fadeEndHostFrame = hostPos + safeLen;
    updatePlaybackEnd();
}

juce::int64 SampleVoice::releaseFrames(float seconds) const noexcept
{
    return static_cast<juce::int64>(std::ceil(static_cast<double>(seconds) * targetSampleRate))
         + RELEASE_MARGIN_FRAMES;
}

void SampleVoice::updatePlaybackEnd()
{
    endHostFrame = juce::jmin(sampleEndHostFrame, releaseEndHostFrame, fadeEndHostFrame);

    if (streaming)
        streamer->setStreamEnd(streamSlot, sourceFramesNeededBefore(endHostFrame));
}

juce::int64 SampleVoice::sourceFrameFloor(juce::int64 hostFrame) const noexcept
{
    return unityRate ? hostFrame
                     : static_cast<juce::int64>(static_cast<double>(hostFrame) * rate);
}

juce::int64 SampleVoice::sourceFramesNeededBefore(juce::int64 hostFrame) const noexcept
{
    if (unityRate)
        return juce::jmin(hostFrame, totalFrames);
    if (hostFrame <= 0)
        return 0;
    // Interpolation reads frame floor(pos) and the one after it.
    return juce::jmin(totalFrames, sourceFrameFloor(hostFrame - 1) + 2);
}

void SampleVoice::setEnvelopeParameters(float attack, float hold, float decay,
                                        float sustain, float release)
{
    juce::ignoreUnused(hold); // juce::ADSR has no hold stage

    envParams.attack = juce::jmax(0.001f, attack);
    envParams.decay = juce::jmax(0.001f, decay);
    envParams.sustain = juce::jlimit(0.0f, 1.0f, sustain);
    envParams.release = juce::jmax(0.001f, release);

    envelope.setParameters(envParams);
}

// ---- Rendering ----------------------------------------------------------------------

void SampleVoice::renderNextBlock(juce::AudioBuffer<float>& outputBuffer,
                                  int startSample, int numSamples, const RenderContext& context)
{
    if (!active.load(std::memory_order_acquire) || numSamples <= 0 || context.gainScratch == nullptr)
        return;

    // A hit triggered mid-block (direct sampleOffset) waits for its frame.
    if (startDelay > 0)
    {
        const int skip = juce::jmin(startDelay, numSamples);
        startDelay -= skip;
        startSample += skip;
        numSamples -= skip;
    }

    const int numOut = juce::jmin(outputBuffer.getNumChannels(), numChannels);

    // Keep each step's source span well inside one ring, whatever the rate.
    const int maxStep = unityRate
        ? RENDER_CHUNK
        : juce::jlimit(1, RENDER_CHUNK,
                       static_cast<int>((SampleStreamingManager::RING_FRAMES / 2) / juce::jmax(1.0, rate)));

    while (numSamples > 0)
    {
        const int step = juce::jmin(numSamples, maxStep);
        bool finished = false;
        const int frames = computeGains(context.gainScratch, step, finished);

        if (frames > 0)
        {
            if (unityRate)
                mixDirect(outputBuffer, numOut, startSample, frames, context);
            else
                mixInterpolated(outputBuffer, numOut, startSample, frames, context);

            hostPos += frames;
            age += frames;

            if (streaming)
                streamer->setReadPosition(streamSlot, juce::jmax(preloadFrames, sourceFrameFloor(hostPos)));
        }

        if (finished)
        {
            finish();
            return;
        }

        startSample += step;
        numSamples -= step;
    }
}

int SampleVoice::computeGains(float* gains, int n, bool& finished)
{
    int frames = 0;
    for (; frames < n; ++frames)
    {
        if (hostPos + frames >= endHostFrame)
        {
            finished = true;
            break;
        }

        float envelopeValue;
        bool shouldStop = false;

        if (fadingOut)
        {
            const float fadeMultiplier = static_cast<float>(fadeOutSamplesRemaining)
                                       / static_cast<float>(fadeOutTotalSamples);
            if (--fadeOutSamplesRemaining <= 0)
            {
                fadingOut = false;
                shouldStop = true;
            }

            envelopeValue = envelope.getNextSample() * fadeMultiplier;
            if (!envelope.isActive())
                shouldStop = true;
        }
        else
        {
            envelopeValue = envelope.getNextSample();
            if (!envelope.isActive())
                shouldStop = true;
        }

        gains[frames] = gain * velocity * envelopeValue;

        if (shouldStop)
        {
            ++frames;   // this frame still sounds
            finished = true;
            break;
        }
    }
    return frames;
}

juce::int64 SampleVoice::availableSourceEnd(juce::int64 frameEnd, const RenderContext& context)
{
    if (!streaming)
        return preloadFrames;

    const auto available = context.nonRealtime ? streamer->waitForFrames(streamSlot, frameEnd)
                                               : streamer->getAvailableEnd(streamSlot);
    if (available < frameEnd)
        streamer->reportUnderrun();   // the gap plays as silence; the tail stays in time
    return juce::jmax(preloadFrames, available);
}

void SampleVoice::mixDirect(juce::AudioBuffer<float>& out, int numOut, int outStart, int n,
                            const RenderContext& context)
{
    using FVO = juce::FloatVectorOperations;
    const float* gains = context.gainScratch;
    const juce::int64 first = hostPos;
    const juce::int64 end = hostPos + n;

    // RAM-resident head
    const juce::int64 preloadEnd = juce::jmin(end, preloadFrames);
    if (first < preloadEnd)
    {
        const int count = static_cast<int>(preloadEnd - first);
        for (int ch = 0; ch < numOut; ++ch)
            FVO::addWithMultiply(out.getWritePointer(ch, outStart),
                                 preload->getReadPointer(ch, static_cast<int>(first)), gains, count);
    }

    // Streamed remainder, one span per contiguous ring region
    const juce::int64 ringFirst = juce::jmax(first, preloadFrames);
    if (ringFirst >= end)
        return;

    const juce::int64 ringEnd = juce::jmin(end, availableSourceEnd(end, context));
    const int numRing = juce::jmin(numOut, ringChannels);

    for (juce::int64 frame = ringFirst; frame < ringEnd;)
    {
        const int index = SampleStreamingManager::ringIndex(frame);
        const int count = static_cast<int>(juce::jmin(ringEnd - frame,
                                                      static_cast<juce::int64>(SampleStreamingManager::RING_FRAMES - index)));
        const int offset = static_cast<int>(frame - first);

        for (int ch = 0; ch < numRing; ++ch)
            FVO::addWithMultiply(out.getWritePointer(ch, outStart + offset),
                                 streamer->getRingChannel(streamSlot, ch) + index, gains + offset, count);
        frame += count;
    }
}

void SampleVoice::mixInterpolated(juce::AudioBuffer<float>& out, int numOut, int outStart, int n,
                                  const RenderContext& context)
{
    // The only sample-rate conversion in the engine: linear interpolation at
    // pos = hostFrame * rate. Replaced when kits are resampled at load / on the disk thread.
    const float* gains = context.gainScratch;
    const juce::int64 needEnd = sourceFramesNeededBefore(hostPos + n);
    const juce::int64 available = needEnd > preloadFrames ? availableSourceEnd(needEnd, context)
                                                          : preloadFrames;
    const int numRing = juce::jmin(numOut, ringChannels);

    for (int ch = 0; ch < numOut; ++ch)
    {
        float* dest = out.getWritePointer(ch, outStart);
        const float* head = preload->getReadPointer(ch);
        const float* ring = ch < numRing ? streamer->getRingChannel(streamSlot, ch) : nullptr;

        auto frameAt = [&](juce::int64 f)
        {
            if (f < preloadFrames)
                return head[f];
            if (ring != nullptr && f < available)
                return ring[SampleStreamingManager::ringIndex(f)];
            return 0.0f;   // late or missing: silence
        };

        for (int i = 0; i < n; ++i)
        {
            const double pos = static_cast<double>(hostPos + i) * rate;
            const auto f0 = static_cast<juce::int64>(pos);
            const auto f1 = juce::jmin(f0 + 1, totalFrames - 1);
            const float frac = static_cast<float>(pos - static_cast<double>(f0));
            const float s0 = frameAt(f0);
            const float s1 = frameAt(f1);
            dest[i] += (s0 + frac * (s1 - s0)) * gains[i];
        }
    }
}

} // namespace flam
