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
    releaseCacheEntry();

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
    releaseCacheEntry();
    preload = nullptr;   // may have been the cache entry, which can be freed from now on
}

void SampleVoice::releaseCacheEntry() noexcept
{
    if (cacheEntry != nullptr && streamer != nullptr)
        streamer->getCache().release(cacheEntry);
    cacheEntry = nullptr;
}

void SampleVoice::startNote(const SampleLayer& layer, float noteVelocity, int delay)
{
    reset();

    if (!layer.preloadBuffer || layer.preloadBuffer->getNumSamples() == 0)
        return;

    currentLayer = &layer;
    preload = layer.preloadBuffer.get();
    numChannels = preload->getNumChannels();

    // The file's length in host frames: every frame whose time falls inside it. The voice
    // ends there; the converter's ring-out past the file's last frame is not played.
    const auto ratio = RateRatio::between(layer.sourceSampleRate, targetSampleRate);
    totalFrames = layer.totalSampleLength > 0 ? ratio.targetLengthOf(layer.totalSampleLength)
                                              : static_cast<juce::int64>(preload->getNumSamples());
    preloadFrames = juce::jmin(static_cast<juce::int64>(preload->getNumSamples()), totalFrames);

    velocity = noteVelocity;
    gain = layer.gain;
    startDelay = juce::jmax(0, delay);

    sampleEndHostFrame = totalFrames;

    if (totalFrames > preloadFrames)
    {
        // A converted sample may be cached whole: play it from RAM, no stream. (Every hit
        // counts towards caching it.)
        if (!ratio.isUnity() && streamer != nullptr)
        {
            cacheEntry = streamer->getCache().acquire(layer, layer.sourceSampleRate, totalFrames, numChannels);
            if (cacheEntry != nullptr)
            {
                preload = &cacheEntry->audio;
                preloadFrames = totalFrames;
            }
        }

        if (cacheEntry == nullptr)
        {
            ringChannels = streamer != nullptr ? juce::jmin(numChannels, streamer->getPoolChannels()) : 0;
            streaming = ringChannels > 0
                     && streamer->openStream(streamSlot, layer, preloadFrames, totalFrames, ringChannels);

            if (!streaming)
                sampleEndHostFrame = preloadFrames;   // no ring: play what's in RAM
        }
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
        streamer->setStreamEnd(streamSlot, endHostFrame);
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
    static_assert(RENDER_CHUNK <= SampleStreamingManager::RING_FRAMES / 2, "a step must fit in a ring");

    while (numSamples > 0)
    {
        const int step = juce::jmin(numSamples, RENDER_CHUNK);
        bool finished = false;
        const int frames = computeGains(context.gainScratch, step, finished);

        if (frames > 0)
        {
            mix(outputBuffer, numOut, startSample, frames, context);

            hostPos += frames;
            age += frames;

            if (streaming)
                streamer->setReadPosition(streamSlot, juce::jmax(preloadFrames, hostPos));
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

juce::int64 SampleVoice::availableEnd(juce::int64 frameEnd, const RenderContext& context)
{
    if (!streaming)
        return preloadFrames;

    const auto available = context.nonRealtime ? streamer->waitForFrames(streamSlot, frameEnd, context.deadlineMs)
                                               : streamer->getAvailableEnd(streamSlot);
    if (available < frameEnd)
        streamer->reportUnderrun();   // the gap plays as silence; the tail stays in time
    return juce::jmax(preloadFrames, available);
}

namespace {

/** dest[i] += src[i] * gains[i], with the product and the sum each rounded on their own.

    Not juce::FloatVectorOperations::addWithMultiply: its vector body, its scalar tail and
    (on macOS) vDSP need not round alike, so a sample's value would depend on where a host
    block boundary happened to fall. This file is built with floating-point contraction
    off (see CMakeLists.txt), which keeps every element's result the same however the
    compiler vectorises the loop. The buffers never overlap. */
inline void addScaled(float* __restrict dest, const float* __restrict src,
                      const float* __restrict gains, int count) noexcept
{
    for (int i = 0; i < count; ++i)
        dest[i] += src[i] * gains[i];
}

} // namespace

void SampleVoice::mix(juce::AudioBuffer<float>& out, int numOut, int outStart, int n,
                      const RenderContext& context)
{
    const float* gains = context.gainScratch;
    const juce::int64 first = hostPos;
    const juce::int64 end = hostPos + n;

    // RAM-resident head
    const juce::int64 preloadEnd = juce::jmin(end, preloadFrames);
    if (first < preloadEnd)
    {
        const int count = static_cast<int>(preloadEnd - first);
        for (int ch = 0; ch < numOut; ++ch)
            addScaled(out.getWritePointer(ch, outStart),
                      preload->getReadPointer(ch, static_cast<int>(first)), gains, count);
    }

    // Streamed remainder, one span per contiguous ring region
    const juce::int64 ringFirst = juce::jmax(first, preloadFrames);
    if (ringFirst >= end)
        return;

    const juce::int64 ringEnd = juce::jmin(end, availableEnd(end, context));
    const int numRing = juce::jmin(numOut, ringChannels);

    for (juce::int64 frame = ringFirst; frame < ringEnd;)
    {
        const int index = SampleStreamingManager::ringIndex(frame);
        const int count = static_cast<int>(juce::jmin(ringEnd - frame,
                                                      static_cast<juce::int64>(SampleStreamingManager::RING_FRAMES - index)));
        const int offset = static_cast<int>(frame - first);

        for (int ch = 0; ch < numRing; ++ch)
            addScaled(out.getWritePointer(ch, outStart + offset),
                      streamer->getRingChannel(streamSlot, ch) + index, gains + offset, count);
        frame += count;
    }
}

} // namespace flam
