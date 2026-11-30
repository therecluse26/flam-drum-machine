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
#include <condition_variable>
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
 * Threads: renderNextBlock and triggerNote run on the audio thread; the *FromControl
 * variants run on a control thread (UI pads). All take voiceLock, so voices and stream
 * slots only ever have one consumer at a time. Lock order: loadMutex -> streamer service
 * lock -> voiceLock. Neither the audio thread nor anything holding voiceLock takes the
 * other two. A non-realtime render may hold voiceLock while it waits for the disk, so
 * control-thread calls never wait for it long (see triggerNoteFromControl).
 *
 * Sample rates: preloads are converted to the host rate when the kit loads (the disk
 * workers convert the streamed rest), so a voice only copies. A prepareToPlay at another
 * rate rebuilds the preloads on the kit-load worker; until that publishes, triggerNote
 * starts nothing, so nothing plays at the wrong pitch. A non-realtime render waits for it
 * instead (BlockScope), so a bounce right after a rate change is complete.
 *
 * Kit readiness: every load, rebuild or clear is a request, counted from before it stops
 * the previous one until it publishes or is cancelled; isKitLoaded() is true only while
 * none is pending.
 */
class VoiceManager
{
public:
    static constexpr int MAX_VOICES          = 128;
    static constexpr int MAX_CHOKE_GROUPS    = 16;

    /** A non-realtime block waits this long for a kit load or rebuild before rendering. */
    static constexpr int KIT_WAIT_TIMEOUT_MS = 120000;
    /** A control-thread call gives up on voiceLock after this (it is normally held for
     *  one block's rendering, well under a millisecond to a few). */
    static constexpr int CONTROL_LOCK_TIMEOUT_MS = 50;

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

    /**
     * One host block, on the render thread (FlamEngine::processBlock holds one around its
     * renderNextBlock calls). Non-realtime: first waits, holding no lock, for a kit load or
     * rebuild in progress (up to setKitWaitTimeoutMs, once per set of requests; a timeout
     * is counted, see getKitWaitTimeoutCount), then sets one deadline that every disk wait
     * in the block shares. Real-time: does nothing, so notes during a rebuild are dropped
     * as before. renderNextBlock outside a BlockScope sets a deadline per call.
     */
    class BlockScope
    {
    public:
        explicit BlockScope(VoiceManager& manager);
        ~BlockScope();
        BlockScope(const BlockScope&) = delete;
        BlockScope& operator=(const BlockScope&) = delete;

    private:
        VoiceManager& owner;
    };

    /** Starts a one-shot hit. It sounds `sampleOffset` frames into the next render call
     *  (FlamEngine splits blocks at MIDI events and passes 0). Allocation-free. Waits for
     *  voiceLock: for the render thread. */
    void triggerNote(int midiNote, float velocity, int sampleOffset);

    /** triggerNote for a control thread (UI pads). Never spins for long on voiceLock: if
     *  a non-realtime render holding it is waiting for the disk, or it stays busy for
     *  CONTROL_LOCK_TIMEOUT_MS, the hit is dropped (counted, see getDroppedControlCount)
     *  and false returned. A pad hit in an offline bounce is meaningless anyway, and a
     *  deferred one would land at an arbitrary point of it. */
    bool triggerNoteFromControl(int midiNote, float velocity, int sampleOffset);

    /** Releases a note's voices through their ADSR release. Not driven by MIDI note-off
     *  (drum hits are one-shot); kept for explicit callers. */
    void releaseNote(int midiNote, int sampleOffset);
    /** releaseNote for a control thread; gives up like triggerNoteFromControl. */
    bool releaseNoteFromControl(int midiNote, int sampleOffset);

    /** Control-thread calls dropped because voiceLock was held by a waiting render. */
    uint64_t getDroppedControlCount() const noexcept { return droppedControlCalls.load(std::memory_order_relaxed); }

    /** Marks a kit load in progress until the returned request ends (it is destroyed, or
     *  moved into loadKit, which ends it when the kit is published or cancelled). Take it
     *  before slow work that precedes loadKit (parsing the kit file) so isKitLoaded()
     *  never reads true in between. */
    class KitRequest
    {
    public:
        KitRequest() = default;
        KitRequest(KitRequest&& other) noexcept;
        KitRequest& operator=(KitRequest&& other) noexcept;
        ~KitRequest() { end(); }
        void end() noexcept;

    private:
        friend class VoiceManager;
        explicit KitRequest(VoiceManager& manager) noexcept;
        VoiceManager* owner{nullptr};
    };
    KitRequest beginKitRequest();

    /** Load/replace the kit. Cancels and joins any in-flight preload first, so it is
     *  NOT real-time safe — call only from a non-audio thread. */
    void loadKit(std::unique_ptr<DrumKit> kit);
    /** loadKit, ending `request` once the kit is published (or the load is cancelled). */
    void loadKit(std::unique_ptr<DrumKit> kit, KitRequest request);
    /** Clear the kit. Cancels/joins the preload worker — non-audio thread only. */
    void clearKit();

    void setPolyphony(int maxVoices);
    int getPolyphony() const { return maxActiveVoices.load(); }

    /** Sounding voices (testing / metering). Any thread; while a waiting render holds
     *  voiceLock, the count published by the last render. */
    int getActiveVoiceCount() const;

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
    /** Non-realtime disk waits that gave up at their block's deadline (played as silence). */
    uint64_t getStreamWaitTimeoutCount() const noexcept;
    /** Bytes reserved for the per-voice stream rings (0 when the kit needs none). */
    size_t getStreamPoolBytes() const noexcept;
    int getStreamPoolChannels() const noexcept;

    /** Disk side: rings, disk workers, converters and the converted-sample cache
     *  (diagnostics and tests). */
    SampleStreamingManager& getStreamingManager() const noexcept { return *streamingManager; }

    /** The host rate the published preloads are at; 0 while a rebuild is pending. Any
     *  thread, lock-free. */
    double getPreloadRate() const noexcept { return preloadRate.load(std::memory_order_acquire); }

    /** False from the start of a kit load, rebuild (rate change) or clear until it has
     *  published or been cancelled; never true in between. Lock-free. */
    bool isKitLoaded() const noexcept { return pendingKitRequests.load(std::memory_order_acquire) == 0; }
    /** Blocks the calling thread until no kit request is pending. CLI/test use only. */
    void waitForKitLoaded() const { waitForKitReady(-1); }
    /** Waits up to timeoutMs (< 0: forever) for no kit request to be pending; false on
     *  timeout. Not real-time safe. */
    bool waitForKitReady(int timeoutMs) const;
    /** Counts the moments the engine became ready (the last pending request ended), from
     *  0. Read it before a request and wait for it to grow: unlike polling isKitLoaded(),
     *  that can't miss a whole load. */
    uint64_t getKitReadyGeneration() const noexcept { return kitReadyGeneration.load(std::memory_order_acquire); }
    /** Times a non-realtime block gave up waiting for a kit load or rebuild and rendered
     *  without it. At most once per set of pending requests: the blocks after a give-up
     *  don't wait again until another load, clear or rebuild starts. */
    uint64_t getKitWaitTimeoutCount() const noexcept { return kitWaitTimeouts.load(std::memory_order_relaxed); }
    /** How long a non-realtime block waits for a kit load or rebuild in progress
     *  (default KIT_WAIT_TIMEOUT_MS). 0 (or less): never; a caller that does its own
     *  waiting, like the plugin, sets this. Real-time blocks never wait. */
    void setKitWaitTimeoutMs(int ms) noexcept { kitWaitTimeoutMs.store(juce::jmax(0, ms), std::memory_order_relaxed); }
    int getKitWaitTimeoutMs() const noexcept { return kitWaitTimeoutMs.load(std::memory_order_relaxed); }

    /**
     * Get the number of output channels required for the currently loaded kit.
     * Returns the maximum channel count across all samples in the kit.
     * Defaults to 2 (stereo) if no kit is loaded. Any thread, lock-free.
     */
    int getRequiredChannelCount() const noexcept { return requiredChannels.load(std::memory_order_acquire); }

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

    // Kit requests: changed under readyMutex (so waiters can't miss the end), read lock-free.
    mutable std::mutex readyMutex;
    mutable std::condition_variable readyChanged;
    std::atomic<int> pendingKitRequests{0};
    std::atomic<uint64_t> kitRequestSerial{0};      // requests begun
    std::atomic<uint64_t> kitReadyGeneration{0};
    std::atomic<uint64_t> kitWaitTimeouts{0};
    std::atomic<uint64_t> kitWaitGaveUpSerial{~uint64_t{0}};   // render thread: serial of the last give-up
    std::atomic<int> kitWaitTimeoutMs{KIT_WAIT_TIMEOUT_MS};
    void endKitRequest() noexcept;
    void waitForKitInBlock();   // BlockScope, non-realtime

    std::atomic<uint64_t> droppedControlCalls{0};
    mutable std::atomic<int> activeVoiceCount{0};   // published by the render and by triggerNote
    std::atomic<int> requiredChannels{2};           // written under voiceLock as layers publish

    // Render thread only: the deadline of the current BlockScope's disk waits.
    std::atomic<bool> blockDeadlineSet{false};
    std::atomic<juce::uint32> blockDeadlineMs{0};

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
    std::atomic<double> preloadRate{0.0};   // written under voiceLock: the rate the published preloads are at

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
     *  stream pool and converters, publish the layers, then end `request`. A first load
     *  stages every layer, then publishes them once the pool and converters are in. A
     *  rebuild (rate change) replaces each layer's preload as soon as it is converted (the
     *  kit is silent: preloadRate is 0), so only one layer is ever held twice, and makes
     *  the kit playable once every layer is at the new rate. A layer it can't read is
     *  dropped. */
    void loadSamples(bool offline, double targetRate, bool rebuild, KitRequest request);
    /** Installs a stream pool for `numChannels` ring channels and the converters (kit-load
     *  thread). `playableRate` becomes the preload rate (0: not playable yet). */
    void installStreaming(int numChannels, std::unique_ptr<const ConverterBank> converters,
                          double playableRate);
    /** Swaps in `kit` (null: none) with the disk workers idle: silences every voice,
     *  empties the converted cache and the open files, and returns the old kit, which
     *  nothing references any more. */
    std::unique_ptr<DrumKit> swapKit(std::unique_ptr<DrumKit> kit);

    /** voiceLock for a control thread: false (nothing locked) when a non-realtime render
     *  holding it waits for the disk, or after CONTROL_LOCK_TIMEOUT_MS. */
    bool lockForControl() const noexcept;
    /** The disk-wait deadline for a render call: the BlockScope's, or now + the timeout. */
    juce::uint32 renderDeadline() const noexcept;

    // voiceLock held:
    void triggerNoteLocked(int midiNote, float velocity, int sampleOffset);
    void releaseNoteLocked(int midiNote);
    int countActiveVoices() const noexcept;
    int scanRequiredChannels() const noexcept;
    void silenceVoice(Voice& voice);
    void silenceAllVoices(bool onlyStreaming = false);
    int findFreeVoice() const;
    int findFadeSlot() const;
    void handleChokeGroup(int chokeGroup, int excludeVoice);
    const SampleLayer* findBestLayer(const Articulation& articulation, float velocity, int midiNote);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VoiceManager)
};

} // namespace flam
