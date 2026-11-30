// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include "PluginProcessor.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace flam {

/**
 * The processor's kit lifecycle: one worker thread that finds, parses and loads kits, plus the
 * session's kit state (reference, status, pending mixer state) that get/setStateInformation
 * read and write.
 *
 * Every request (user load, state restore, default kit) bumps `generation`. The newest request
 * wins: older ones stop at their next check and never touch the mixer or the reported status.
 * A request ends in three steps:
 *   1. publish     — the worker records the outcome (status, channel layout) for its generation;
 *   2. reconfigure — the mixer is rebuilt for that layout and the pending mixer state applied,
 *                    with no processBlock() running (see finish());
 *   3. commit      — status/metadata become visible, loadInFlight clears, listeners are told.
 * In non-realtime rendering processBlock() may do steps 2–3 itself: it waits for step 1 and
 * reconfigures inline, since it already holds the callback lock. Whoever reconfigures first
 * marks the outcome applied; the other skips it.
 *
 * Sample-rate variants. When the kit to load is an installed repository variant (its folder has
 * a flamkit-install.json), the worker loads the installed sibling with the same kit id and
 * depth at the session rate instead, if there is one. The session rate is the last
 * prepareToPlay() rate; before the first one, a restore uses the rate the session was saved at
 * (KitReference::sessionSampleRate), which is almost always the rate it reopens at, so the
 * usual session open loads one variant, once. The choice is made as late as possible (just
 * before the engine load) and checked again once the samples are in; when prepareToPlay()
 * brings a rate with a better-matching sibling, a Switch request reloads the same kit at that
 * rate and leaves the mixer untouched.
 *
 * Lock order (never take an earlier one while holding a later one):
 *   AudioProcessor callback lock -> mixerConfigMutex -> sessionMutex -> Mixer channel lock.
 * The real-time audio thread takes none of these.
 */
class FlamAudioProcessor::KitLifecycle
{
public:
    explicit KitLifecycle(FlamAudioProcessor& owner);
    ~KitLifecycle();

    /** Stop and join the worker. Idempotent. */
    void stop();

    void setLocations(KitLocations newLocations);

    // Requests — any non-audio thread; they return without waiting for kit I/O.

    /** User picked a kit: load it with a fresh mixer layout (master settings are kept). */
    void requestLoad(const juce::File& kitFile);

    /** Session restore: find the referenced kit, then apply mixerState to its channels. */
    void requestRestore(const KitReference& reference, const juce::ValueTree& mixerState);

    /** Start the default kit, but only if this instance has no kit choice yet (no restored
        state, no user load). Reads the default from KitLocations on the calling thread. */
    void requestDefaultIfIdle();

    /** Session restore without a kit: apply the master section of mixerState (limiter,
        saturation, ...) and leave the channel strips, which belong to whatever kit is loaded,
        alone. A restore still in flight takes these master settings with it. */
    void applyMasterState(const juce::ValueTree& mixerState);

    /** prepareToPlay's rate. When it differs from the last one and the session's kit has an
        installed sibling at the new rate, switches to it. No file I/O on the calling thread. */
    void setHostSampleRate(double sampleRate);

    /** The session kit's installed variants changed (a download finished): look again for a
        better-matching one and switch to it. No-op unless an installed variant is loaded. */
    void rescanVariants();

    KitSnapshot getSnapshot() const;
    bool waitUntilIdle(int timeoutMs) const;

    /** Appends the Kit reference (when the session has one) and the mixer state to a session
        tree. While a restore is in flight the not-yet-applied mixer state is written, so an
        early save never loses it. */
    void writeState(juce::ValueTree& sessionTree) const;

    /** prepareToPlay's share of the mixer, serialised against kit reconfiguration. Also marks a
        new engine preparation, whose preload rebuild (at a new rate) an offline block waits for. */
    void prepareMixer(double sampleRate, int blockSize);

    /** Lock-free check for processBlock. */
    bool isLoadInFlight() const noexcept { return loadInFlight.load(std::memory_order_acquire); }

    /**
     * processBlock, once per host block (audio thread; lock-free, no allocation): does this block
     * render offline? Only then may it wait for the kit (waitForOfflineRender()), and only then
     * does the engine wait for disk data. That is the host's non-realtime flag, unless the blocks
     * have been arriving at real-time pace since the host last set it. AU hosts set the flag
     * through a property that can stay set after a bounce, and a real-time callback must not sit
     * in a long wait. Call it exactly once per block: it measures the host's cadence.
     */
    bool blockRendersOffline(int numSamples) noexcept;

    /** The host is about to (re)declare its render mode (AudioProcessor::setNonRealtime()):
        forget the block cadence, so the new flag is trusted until blocks show otherwise. Any
        thread. */
    void forgetRenderCadence() noexcept;

    /**
     * Offline processBlock only (caller holds the callback lock), before it renders: wait for
     * what the block needs to play the session's kit, all under one deadline:
     *   - a kit request in flight: its outcome is applied inline, so the block renders with the
     *     restored kit and mixer instead of silence;
     *   - the engine's preloads: after prepareToPlay() at a new rate the engine rebuilds them in
     *     the background and starts no note until they are all published (FlamEngine::
     *     isKitLoaded() is false for exactly that time; FlamEngine::waitForKitReady() wakes
     *     the wait when they are).
     * The engine's own non-realtime wait is off (the processor turns it off), so this is the
     * only one.
     * Past the deadline the block renders as-is and the snapshot carries a warning; later blocks
     * do not wait again for the same request, or for the rebuild of the same prepareToPlay().
     */
    void waitForOfflineRender();

    /** Default bound for waitForOfflineRender(); after it the block renders as-is and the
        snapshot carries a warning. Generous on purpose: an offline bounce has no deadline, a
        bounce without its kit is useless, and kits normally load in well under a few seconds,
        so this only ends a load that is stuck (a hung network drive, say). */
    static constexpr int offlineWaitTimeoutMs = 120 * 1000;
    void setOfflineWaitTimeout(int milliseconds) noexcept { offlineWaitMs.store(juce::jmax(0, milliseconds)); }

private:
    struct Request
    {
        enum class Kind
        {
            Load,     // a kit file picked by the user (or the default kit)
            Restore,  // a saved KitReference
            Switch    // the loaded variant again, re-chosen for the current host rate
        };
        Kind kind = Kind::Load;
        juce::uint32 generation = 0;
        juce::File file;          // Load, Switch
        KitReference reference;   // Restore
        int targetRate = 0;       // Switch: host rate it was started for (whole Hz)
    };

    struct Outcome
    {
        enum class Layout
        {
            Keep,      // leave the mixer's channel layout as it is
            Kit,       // rebuild for channelNames (the loaded kit's channels)
            Saved,     // rebuild the layout recorded in the pending mixer state (kit missing)
            Variant    // same kit at another rate: keep the strips untouched if the channels
                       // match (they do for real variants), else rebuild and carry them over
        };

        KitStatus status = KitStatus::None;
        KitReference reference;
        juce::File file;
        std::shared_ptr<const DrumKit> kit;
        juce::String error;
        Layout layout = Layout::Keep;
        std::vector<juce::String> channelNames;
        std::vector<int> siblingRates;  // rates installed for this kit and depth (variants only)
    };

    // Session state — guarded by sessionMutex.
    struct Session
    {
        juce::uint32 generation = 0;
        bool kitRequested = false;          // a kit choice exists (default, user or restored)
        std::optional<Request::Kind> inFlight;  // kind of the request not yet committed

        KitStatus status = KitStatus::None;
        KitReference reference;
        juce::File file;
        std::shared_ptr<const DrumKit> kit;
        juce::String error;
        juce::String warning;               // see KitSnapshot::warning
        uint64_t streamTimeoutsBefore = 0;  // engine stream-wait timeouts when warning was cleared

        juce::ValueTree pendingMixerState;  // restored mixer state not yet applied to the mixer

        double hostRate = 0.0;              // last prepareToPlay() rate; 0 = not prepared yet
        std::vector<int> siblingRates;      // committed variant: rates installed in its depth
        int switchTarget = 0;               // in-flight Switch: the rate it is for

        std::optional<Request> queued;      // next request for the worker (latest wins)

        juce::uint32 publishedGeneration = 0;  // generation `published` belongs to; 0 = none
        bool publishedApplied = false;
        Outcome published;

        // Don't re-wait every block after a timeout: the request, and the prepareEpoch whose
        // engine rebuild, an offline block gave up on (0 = none).
        juce::uint32 offlineGaveUpGeneration = 0;
        juce::uint32 offlineGaveUpPrepare = 0;
    };

    void startRequestLocked(Request request);  // sessionMutex held
    void clearWarningsLocked();                // sessionMutex held: a new load or restore
    bool shouldSwitchLocked() const;           // sessionMutex held
    void startSwitchLocked();                  // sessionMutex held
    bool isSuperseded(juce::uint32 generation) const;

    void workerLoop();
    void run(const Request& request);
    juce::File resolveReference(const KitReference& reference, const juce::Array<juce::File>& roots,
                                int predictedRate, juce::String& note) const;
    std::optional<Outcome> loadSelected(juce::uint32 generation, const juce::File& requested,
                                        int predictedRate, bool reuseLoadedKit);
    std::optional<Outcome> loadResolved(juce::uint32 generation, const juce::File& kitFile,
                                        bool reuseLoadedKit, bool clearEngineOnFailure = true);
    int sessionRateFor(int predictedRate) const;  // host rate if known, else the prediction
    // Waits for the engine to publish what this request loaded; false once superseded.
    bool waitForEnginePreload(juce::uint32 generation);
    static constexpr int supersededCheckMs = 5;
    void clearEngineKit();
    std::vector<juce::String> channelNamesFor(const DrumKit& kit) const;

    void finish(juce::uint32 generation, Outcome outcome);  // publish -> reconfigure -> commit
    bool touchesMixer(juce::uint32 generation) const;       // must processing pause for it?
    bool reconfigure(juce::uint32 generation);              // true if this call applied it
    void commit(juce::uint32 generation);

    // waitForOfflineRender()'s two waits. Each returns false when the block should stop waiting
    // and render as-is (gave up now or earlier, or the processor is closing).
    bool finishRequestsForOfflineRender(std::chrono::steady_clock::time_point deadline, int timeoutMs);
    bool waitForEngineForOfflineRender(std::chrono::steady_clock::time_point deadline, int timeoutMs);

    FlamAudioProcessor& processor;

    mutable std::mutex sessionMutex;
    mutable std::condition_variable workerCv;   // wakes the worker: new request / exit
    mutable std::condition_variable sessionCv;  // wakes waiters: outcome published / committed
    Session session;
    KitLocations locations;

    mutable std::mutex mixerConfigMutex;

    // Last prepareMixer() values — guarded by mixerConfigMutex. The worker uses these rather
    // than AudioProcessor::getSampleRate()/getBlockSize(), which are plain fields the host
    // writes from its own thread (setRateAndBufferSizeDetails) while a restore may be applying.
    double preparedSampleRate = 0.0;
    int preparedBlockSize = 0;

    std::atomic<bool> loadInFlight{false};
    std::atomic<bool> exitRequested{false};
    std::atomic<int> offlineWaitMs{offlineWaitTimeoutMs};
    std::atomic<juce::uint32> prepareEpoch{0};  // prepareMixer() calls so far

    // Render cadence (blockRendersOffline()). A window of cadenceWindowMs of audio is compared
    // with the wall time its blocks took; real time takes as long as the audio lasts (bursts
    // of a host that renders ahead average out over the window), an offline render runs as fast
    // as it can. The verdict holds for the epoch it was measured in; forgetRenderCadence()
    // starts a new epoch. The window fields are audio-thread only (blocks never overlap).
    static constexpr double cadenceWindowMs = 1000.0;
    static constexpr double cadencePauseMs = 1000.0;     // a longer gap restarts the window
    static constexpr double realtimePaceRatio = 0.8;     // wall time / audio time
    std::atomic<juce::uint32> cadenceEpoch{1};
    std::atomic<juce::uint32> realtimePacedEpoch{0};     // epoch shown to run at real-time pace
    std::atomic<double> blockSampleRate{0.0};            // prepareMixer()'s rate
    juce::uint32 windowEpoch = 0;
    double windowStartMs = 0.0;
    double windowAudioMs = 0.0;
    double lastBlockMs = 0.0;

    bool isRealtimePaced() const noexcept;
    // Offline for the worker's purposes: may the mixer be rebuilt under the callback lock (the
    // render thread just waits), or must processing be suspended (real time)?
    bool rendersOffline() const noexcept { return processor.isNonRealtime() && !isRealtimePaced(); }

    // Worker-thread only: the kit the engine currently holds, so restoring a session that uses
    // the already-loaded kit re-applies the mixer without reloading samples.
    juce::File engineFile;
    std::shared_ptr<const DrumKit> engineKit;

    std::thread worker;

    JUCE_DECLARE_NON_COPYABLE(KitLifecycle)
};

} // namespace flam
