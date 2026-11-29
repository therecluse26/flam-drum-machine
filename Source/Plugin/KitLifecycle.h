// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include "PluginProcessor.h"
#include <atomic>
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

    KitSnapshot getSnapshot() const;
    bool waitUntilIdle(int timeoutMs) const;

    /** Appends the Kit reference (when the session has one) and the mixer state to a session
        tree. While a restore is in flight the not-yet-applied mixer state is written, so an
        early save never loses it. */
    void writeState(juce::ValueTree& sessionTree) const;

    /** prepareToPlay's share of the mixer, serialised against kit reconfiguration. */
    void prepareMixer(double sampleRate, int blockSize);

    /** Lock-free check for processBlock. */
    bool isLoadInFlight() const noexcept { return loadInFlight.load(std::memory_order_acquire); }

    /** Non-realtime processBlock only (caller holds the callback lock): wait for the in-flight
        request's outcome and apply it inline, so the block renders with the restored kit and
        mixer instead of silence. */
    void finishLoadForOfflineRender();

    /** Upper bound for finishLoadForOfflineRender(); after it the block renders as-is. */
    static constexpr int offlineWaitTimeoutMs = 120 * 1000;

private:
    struct Request
    {
        enum class Kind { Load, Restore };
        Kind kind = Kind::Load;
        juce::uint32 generation = 0;
        juce::File file;          // Load
        KitReference reference;   // Restore
    };

    struct Outcome
    {
        enum class Layout
        {
            Keep,      // leave the mixer's channel layout as it is
            Kit,       // rebuild for channelNames (the loaded kit's channels)
            Saved      // rebuild the layout recorded in the pending mixer state (kit missing)
        };

        KitStatus status = KitStatus::None;
        KitReference reference;
        juce::File file;
        std::shared_ptr<const DrumKit> kit;
        juce::String error;
        Layout layout = Layout::Keep;
        std::vector<juce::String> channelNames;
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

        juce::ValueTree pendingMixerState;  // restored mixer state not yet applied to the mixer

        std::optional<Request> queued;      // next request for the worker (latest wins)

        juce::uint32 publishedGeneration = 0;  // generation `published` belongs to; 0 = none
        bool publishedApplied = false;
        Outcome published;

        juce::uint32 offlineGaveUpGeneration = 0;  // don't re-wait every block after a timeout
    };

    void startRequestLocked(Request request);  // sessionMutex held
    bool isSuperseded(juce::uint32 generation) const;

    void workerLoop();
    void run(const Request& request);
    std::optional<Outcome> loadResolved(juce::uint32 generation, const juce::File& kitFile,
                                        bool reuseLoadedKit);
    bool waitForEnginePreload(juce::uint32 generation);
    void clearEngineKit();
    std::vector<juce::String> channelNamesFor(const DrumKit& kit) const;

    void finish(juce::uint32 generation, Outcome outcome);  // publish -> reconfigure -> commit
    bool reconfigure(juce::uint32 generation);              // true if this call applied it
    void commit(juce::uint32 generation);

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

    // Worker-thread only: the kit the engine currently holds, so restoring a session that uses
    // the already-loaded kit re-applies the mixer without reloading samples.
    juce::File engineFile;
    std::shared_ptr<const DrumKit> engineKit;

    std::thread worker;

    JUCE_DECLARE_NON_COPYABLE(KitLifecycle)
};

} // namespace flam
