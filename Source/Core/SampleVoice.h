// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include "ConvertedSampleCache.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>
#include <atomic>

namespace flam {

struct SampleLayer;
class SampleStreamingManager;

/**
 * One playing hit: preload + streamed ring playback, ADSR and a steal fade.
 *
 * Every method is called with VoiceManager's voiceLock held. Nothing here allocates,
 * frees, locks (apart from the non-realtime wait) or does I/O. The voice is bound for
 * life to one stream slot of the SampleStreamingManager, so its ring travels with it when
 * VoiceManager moves it to a fade slot.
 *
 * Everything the voice reads is already at the host rate: the preload is converted at
 * kit load, the ring by the disk workers, and a converted-cache entry by worker 0. So
 * rendering is a straight copy-with-gain, and every position (hostPos, the stream's frames,
 * the ends) counts host-rate frames.
 */
class SampleVoice
{
public:
    /** Frames rendered per inner step; size of the caller's gain scratch. */
    static constexpr int RENDER_CHUNK = 2048;

    struct RenderContext
    {
        float* gainScratch{nullptr};   // RENDER_CHUNK floats, owned by the caller
        bool nonRealtime{false};       // wait for late disk data instead of playing silence
        juce::uint32 deadlineMs{0};    // non-realtime: every wait gives up at this millisecond counter
    };

    explicit SampleVoice(SampleStreamingManager* streamer = nullptr, int streamSlot = -1);
    ~SampleVoice();

    void prepareToPlay(double sampleRate, int samplesPerBlock);

    /** Silences the voice now and closes its stream. Frees nothing. */
    void reset();

    /**
     * Starts `layer` (its preloadBuffer must be published at this voice's rate) after
     * `startDelay` frames of the next render. When the sample outlasts its preload it plays
     * from the converted cache if the layer is cached there, else it opens the voice's
     * stream.
     */
    void startNote(const SampleLayer& layer, float velocity, int startDelay);

    /** Enters the ADSR release. Only the explicit releaseNote API uses this; MIDI note-off
     *  doesn't stop a one-shot drum hit. */
    void stopNote();

    /** 40 ms ADSR release: choke groups and same-note retrigger. */
    void forceQuickRelease();

    /** Linear fade to silence over durationSamples, on top of the ADSR (voice steal). */
    void beginFadeOut(int durationSamples);

    bool isFadingOut() const noexcept { return fadingOut; }

    /** Adds this voice into outputBuffer[startSample, startSample + numSamples). */
    void renderNextBlock(juce::AudioBuffer<float>& outputBuffer, int startSample, int numSamples,
                         const RenderContext& context);

    bool isActive() const { return active.load(std::memory_order_acquire); }

    /** Frames played since the hit sounded (voice-steal ordering). */
    juce::int64 getAge() const noexcept { return age; }

    void setEnvelopeParameters(float attack, float hold, float decay, float sustain, float release);

    const SampleLayer* getCurrentLayer() const noexcept { return currentLayer; }
    int getStreamSlot() const noexcept { return streamSlot; }
    bool isStreaming() const noexcept { return streaming; }

private:
    /** Envelope and fade gains for up to n frames; returns frames to play. Sets
     *  `finished` when the voice ends inside them. */
    int computeGains(float* gains, int n, bool& finished);

    /** Contiguous spans of preload and ring, mixed with the gains. */
    void mix(juce::AudioBuffer<float>& out, int numOut, int outStart, int n,
             const RenderContext& context);

    /** Frames below the return value are readable; waits for frameEnd when rendering
     *  non-realtime. Counts an underrun when frameEnd isn't reached. */
    juce::int64 availableEnd(juce::int64 frameEnd, const RenderContext& context);

    /** endHostFrame = the earliest of sample end, release end and fade end; the stream
     *  fetches nothing past it. */
    void updatePlaybackEnd();
    juce::int64 releaseFrames(float seconds) const noexcept;

    void finish();
    void releaseCacheEntry() noexcept;

    SampleStreamingManager* const streamer;
    const int streamSlot;
    bool streaming{false};
    int ringChannels{0};

    std::atomic<bool> active{false};

    const SampleLayer* currentLayer{nullptr};
    // The kit's preload, or a cache entry's whole sample; either outlives the voice's use
    // (the kit is retired only with every voice silenced, the entry is held until finish).
    const juce::AudioBuffer<float>* preload{nullptr};
    const ConvertedSampleCache::Entry* cacheEntry{nullptr};   // held while it plays
    int numChannels{0};
    juce::int64 preloadFrames{0};
    juce::int64 totalFrames{0};        // the whole sample, host frames

    double targetSampleRate{44100.0};

    juce::int64 hostPos{0};             // host frames played
    juce::int64 endHostFrame{0};        // playback stops here: min of the three below
    juce::int64 sampleEndHostFrame{0};  // source runs out (or the preload, with no stream)
    juce::int64 releaseEndHostFrame{0}; // ADSR release finishes (restarts on each release)
    juce::int64 fadeEndHostFrame{0};    // steal fade finishes
    int startDelay{0};

    float velocity{0.0f};
    float gain{1.0f};
    juce::int64 age{0};

    juce::ADSR envelope;
    juce::ADSR::Parameters envParams;

    // Steal fade, applied multiplicatively with the ADSR
    bool fadingOut{false};
    int  fadeOutSamplesRemaining{0};
    int  fadeOutTotalSamples{1};  // never zero

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SampleVoice)
};

} // namespace flam
