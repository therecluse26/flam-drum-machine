// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>
#include <memory>
#include <vector>
#include <array>
#include <atomic>
#include <cstdint>
#include <thread>
#include <mutex>

namespace flam {

struct DrumKit;
struct SampleLayer;
struct Articulation;
class SampleVoice;
class SampleStreamingManager;
struct ConverterBank;

/**
 * Voice allocation, choke groups, round-robin and kit lifetime.
 *
 * Threads: renderNextBlock and triggerNote run on the audio thread; triggerNote also runs
 * on the message thread (UI pads). Both take voiceLock, so voices and stream slots only
 * ever have one consumer at a time. Lock order: loadMutex -> streamer service lock ->
 * voiceLock. Neither the audio thread nor anything holding voiceLock takes the other two.
 *
 * Sample rates: preloads are converted to the host rate when the kit loads (the disk
 * workers convert the streamed rest), so a voice only copies. A prepareToPlay at another
 * rate rebuilds the preloads on the kit-load worker; until that publishes, triggerNote
 * starts nothing, so nothing plays at the wrong pitch.
 */
class VoiceManager
{
public:
    static constexpr int MAX_VOICES          = 128;
    static constexpr int MAX_CHOKE_GROUPS    = 16;

    // Extra slots beyond MAX_VOICES reserved for voices that are fading out after
    // a voice steal. The stolen voice is swapped here so the main slot is
    // immediately available for the new note — no allocation on the audio thread.
    static constexpr int FADE_OVERFLOW_SLOTS = 8;
    static constexpr int TOTAL_VOICE_SLOTS   = MAX_VOICES + FADE_OVERFLOW_SLOTS;

    /** numDiskWorkers: disk threads that fill the stream rings (0 = the default). */
    explicit VoiceManager(int numDiskWorkers = 0);
    ~VoiceManager();

    /** Not real-time safe: at a new rate it cancels any kit load, silences every voice
     *  and starts rebuilding the preloads in the background. */
    void prepareToPlay(double sampleRate, int samplesPerBlock);
    void releaseResources();

    /** Adds every sounding voice into outputBuffer[startSample, startSample + numSamples). */
    void renderNextBlock(juce::AudioBuffer<float>& outputBuffer, int startSample, int numSamples);

    /** Starts a one-shot hit. It sounds `sampleOffset` frames into the next render call
     *  (FlamEngine splits blocks at MIDI events and passes 0). Allocation-free. */
    void triggerNote(int midiNote, float velocity, int sampleOffset);

    /** Releases a note's voices through their ADSR release. Not driven by MIDI note-off
     *  (drum hits are one-shot); kept for explicit callers. */
    void releaseNote(int midiNote, int sampleOffset);

    /** Load/replace the kit. Cancels and joins any in-flight preload first, so it is
     *  NOT real-time safe — call only from a non-audio thread. */
    void loadKit(std::unique_ptr<DrumKit> kit);
    /** Clear the kit. Cancels/joins the preload worker — non-audio thread only. */
    void clearKit();

    void setPolyphony(int maxVoices);
    int getPolyphony() const { return maxActiveVoices.load(); }

    int getActiveVoiceCount() const;  // For testing / metering

    void setRoundRobinEnabled(bool enabled) { useRoundRobin.store(enabled); }
    bool isRoundRobinEnabled() const { return useRoundRobin.load(); }

    /** Seed the internal RNG for deterministic/test mode.
     *  Not real-time safe — call only from the non-audio thread before playback starts. */
    void seedRNG(uint64_t seed) noexcept { rng = juce::Random(static_cast<juce::int64>(seed)); }

    /** Offline mode: the kit loader reads whole samples (up to 30 s) into RAM, and
     *  rendering is non-realtime. Set before loadKit(). */
    void setOfflineMode(bool offline);
    bool isOfflineMode() const { return offlineMode.load(); }

    /** Non-realtime rendering (offline bounce): the renderer waits for streamed data
     *  instead of playing silence, so output is complete and deterministic, and streamed
     *  tails are converted with the best tier. Real-time safe. */
    void setNonRealtime(bool shouldBeNonRealtime) noexcept;
    /** True when rendering waits for the disk: setNonRealtime(true) or offline mode. */
    bool isNonRealtime() const noexcept { return nonRealtime.load() || offlineMode.load(); }

    /** Times a voice needed streamed frames that hadn't arrived (played as silence). */
    uint64_t getStreamUnderrunCount() const noexcept;
    /** Bytes reserved for the per-voice stream rings (0 when the kit needs none). */
    size_t getStreamPoolBytes() const noexcept;
    int getStreamPoolChannels() const noexcept;

    /** Disk side: rings, disk workers, converters and the converted-sample cache
     *  (diagnostics and tests). */
    SampleStreamingManager& getStreamingManager() const noexcept { return *streamingManager; }

    /** The host rate the published preloads are at; 0 while a rebuild is pending. */
    double getPreloadRate() const;

    /** Returns false while the background preload thread is still running. */
    bool isKitLoaded() const { return !isKitLoading.load(); }
    /** Blocks the calling thread until kit preloading is complete. CLI/test use only. */
    void waitForKitLoaded() const { while (isKitLoading.load()) juce::Thread::sleep(10); }

    /**
     * Get the number of output channels required for the currently loaded kit.
     * Returns the maximum channel count across all samples in the kit.
     * Defaults to 2 (stereo) if no kit is loaded.
     */
    int getRequiredChannelCount() const;

private:
    struct Voice
    {
        std::unique_ptr<SampleVoice> sampleVoice;
        int midiNote{-1};
        int chokeGroup{-1};
        bool isActive{false};
    };

    std::vector<Voice> voices;

    // Background preload worker. Owned + joinable (not detached) so it can be cancelled
    // and joined before currentKit / this are destroyed — a detached worker would
    // dereference freed SampleLayers or a dangling this (use-after-free). abortLoad makes
    // a join return promptly; loadMutex serializes concurrent loadKit/clearKit calls.
    std::thread loaderThread;
    std::atomic<bool> abortLoad{false};
    std::mutex loadMutex;

    // Declared before streamingManager: its cache and disk workers use it until they stop.
    juce::SpinLock voiceLock;

    std::unique_ptr<DrumKit> currentKit;
    // Declared after currentKit so it is destroyed first: the disk workers stop before the
    // kit whose files they read goes away.
    std::unique_ptr<SampleStreamingManager> streamingManager;

    std::atomic<int> maxActiveVoices{64};
    std::atomic<bool> useRoundRobin{true};
    std::atomic<bool> offlineMode{false};
    std::atomic<bool> nonRealtime{false};
    std::atomic<bool> isKitLoading{false};

    std::array<int, MAX_CHOKE_GROUPS> chokeGroupLastVoice;

    // Track recently played samples per MIDI note to avoid immediate repetition
    struct RecentSampleHistory
    {
        static constexpr int MAX_HISTORY = 10;
        std::array<const SampleLayer*, MAX_HISTORY> samples{nullptr};
        int writePos{0};
        int count{0};

        void addSample(const SampleLayer* layer)
        {
            samples[writePos] = layer;
            writePos = (writePos + 1) % MAX_HISTORY;
            if (count < MAX_HISTORY)
                ++count;
        }

        bool wasRecentlyPlayed(const SampleLayer* layer, int historySize) const
        {
            if (!layer || historySize <= 0)
                return false;

            const int checkCount = juce::jmin(count, historySize);
            for (int i = 0; i < checkCount; ++i)
            {
                const int idx = (writePos - 1 - i + MAX_HISTORY) % MAX_HISTORY;
                if (samples[idx] == layer)
                    return true;
            }
            return false;
        }

        void clear()
        {
            samples.fill(nullptr);
            writePos = 0;
            count = 0;
        }
    };

    std::array<RecentSampleHistory, 128> recentSamples;  // One per MIDI note

    double sampleRate{44100.0};   // written under loadMutex and voiceLock
    int blockSize{512};
    double preloadRate{0.0};      // voiceLock: the rate the published preloads are at

    // Gain scratch for SampleVoice rendering (SampleVoice::RENDER_CHUNK floats). One is
    // enough: rendering is serialised by voiceLock.
    juce::HeapBlock<float> gainScratch;

    // Per-instance RNG — replaces juce::Random::getSystemRandom() for seedability.
    // Used under voiceLock; seed via seedRNG() before playback.
    juce::Random rng;

    // Cancel + join the preload worker. Caller must hold loadMutex and must NOT hold
    // voiceLock (the worker takes voiceLock to publish → would deadlock).
    void stopBackgroundLoad();

    /** Loader thread body: read and convert the preloads to targetRate, install the
     *  stream pool and converters, publish the layers. A rebuild (rate change) keeps the
     *  kit silent until every layer is published, and drops a layer it can't convert. */
    void loadSamples(bool offline, double targetRate, bool rebuild);
    /** Installs a stream pool for `numChannels` ring channels and the converters (kit-load
     *  thread). `playableRate` becomes the preload rate (0: not playable yet). */
    void installStreaming(int numChannels, std::unique_ptr<const ConverterBank> converters,
                          double playableRate);
    /** Waits until the disk workers can no longer touch `kit` or the converted cache, then
     *  destroys the kit and empties the cache. Caller has unpublished the cache. */
    void retireKit(std::unique_ptr<DrumKit> kit);

    // voiceLock held:
    void silenceVoice(Voice& voice);
    void silenceAllVoices(bool onlyStreaming = false);
    int findFreeVoice() const;
    int findFadeSlot() const;
    void handleChokeGroup(int chokeGroup, int excludeVoice);
    const SampleLayer* findBestLayer(const Articulation& articulation, float velocity, int midiNote);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VoiceManager)
};

} // namespace flam
