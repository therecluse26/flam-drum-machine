// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "KitLifecycle.h"
#include "../Formats/FlamKitLoader.h"
#include <chrono>

namespace flam {

namespace {

// A user kit load resets the channel strips, so a save taken while it is in flight must not
// carry the old kit's strips over to the new kit. Master settings survive a kit change.
juce::ValueTree withoutChannels(juce::ValueTree mixerState)
{
    for (int i = mixerState.getNumChildren(); --i >= 0;)
        if (mixerState.getChild(i).hasType("Channel"))
            mixerState.removeChild(i, nullptr);
    return mixerState;
}

} // namespace

using Lifecycle = FlamAudioProcessor::KitLifecycle;

Lifecycle::KitLifecycle(FlamAudioProcessor& owner)
    : processor(owner)
    , locations(KitLocations::fromSettings())
{
    worker = std::thread([this] { workerLoop(); });
}

Lifecycle::~KitLifecycle()
{
    stop();
}

void Lifecycle::stop()
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        exitRequested.store(true);
    }
    workerCv.notify_all();
    sessionCv.notify_all();

    if (worker.joinable())
        worker.join();
}

void Lifecycle::setLocations(KitLocations newLocations)
{
    const std::lock_guard<std::mutex> lock(sessionMutex);
    locations = std::move(newLocations);
}

// ============================================================================
// Requests

void Lifecycle::startRequestLocked(Request request)
{
    if (++session.generation == 0)  // 0 means "no outcome published"
        ++session.generation;

    request.generation = session.generation;

    session.kitRequested = true;
    session.inFlight = request.kind;
    session.status = KitStatus::Loading;
    session.file = juce::File();
    session.kit.reset();
    session.error.clear();
    session.queued = std::move(request);

    loadInFlight.store(true, std::memory_order_release);
    workerCv.notify_all();
}

void Lifecycle::requestLoad(const juce::File& kitFile)
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load())
            return;

        session.reference = KitReference::forFile(kitFile);
        session.pendingMixerState = juce::ValueTree();

        Request request;
        request.kind = Request::Kind::Load;
        request.file = kitFile;
        startRequestLocked(std::move(request));
    }
    processor.sendChangeMessage();
}

void Lifecycle::requestRestore(const KitReference& reference, const juce::ValueTree& mixerState)
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load())
            return;

        session.reference = reference;
        session.pendingMixerState = mixerState.isValid() ? mixerState.createCopy() : juce::ValueTree();

        Request request;
        request.kind = Request::Kind::Restore;
        request.reference = reference;
        startRequestLocked(std::move(request));
    }
    processor.sendChangeMessage();
}

void Lifecycle::requestDefaultIfIdle()
{
    std::function<juce::File()> defaultKit;
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (session.kitRequested || exitRequested.load())
            return;
        defaultKit = locations.defaultKit;
    }

    if (!defaultKit)
        return;

    // Settings-file read; done without the lock. A restore that lands meanwhile wins below.
    const auto kitFile = defaultKit();
    if (!kitFile.existsAsFile())
        return;

    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (session.kitRequested || exitRequested.load())
            return;

        session.reference = KitReference::forFile(kitFile);
        session.pendingMixerState = juce::ValueTree();

        Request request;
        request.kind = Request::Kind::Load;
        request.file = kitFile;
        startRequestLocked(std::move(request));
    }
    processor.sendChangeMessage();
}

// ============================================================================
// Queries

KitSnapshot Lifecycle::getSnapshot() const
{
    const std::lock_guard<std::mutex> lock(sessionMutex);

    KitSnapshot snapshot;
    snapshot.status = session.status;
    snapshot.reference = session.reference;
    snapshot.file = session.file;
    snapshot.kit = session.kit;
    snapshot.error = session.error;
    snapshot.generation = session.generation;
    return snapshot;
}

bool Lifecycle::waitUntilIdle(int timeoutMs) const
{
    std::unique_lock<std::mutex> lock(sessionMutex);
    sessionCv.wait_for(lock, std::chrono::milliseconds(juce::jmax(0, timeoutMs)),
                       [this] { return exitRequested.load() || !session.inFlight.has_value(); });
    return !session.inFlight.has_value();
}

void Lifecycle::writeState(juce::ValueTree& sessionTree) const
{
    // mixerConfigMutex first: never read the mixer halfway through a reconfiguration.
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);
    const std::lock_guard<std::mutex> lock(sessionMutex);

    if (session.kitRequested && !session.reference.isEmpty())
        sessionTree.appendChild(session.reference.toValueTree(), nullptr);

    juce::ValueTree mixerState;
    if (session.pendingMixerState.isValid())
    {
        // Restore still in flight: the mixer does not hold this state yet.
        mixerState = session.pendingMixerState.createCopy();
    }
    else
    {
        mixerState = processor.perChannelMixer->getState();
        if (session.inFlight == Request::Kind::Load)
            mixerState = withoutChannels(mixerState);
    }

    sessionTree.appendChild(mixerState, nullptr);
}

void Lifecycle::prepareMixer(double sampleRate, int blockSize)
{
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);
    preparedSampleRate = sampleRate;
    preparedBlockSize = blockSize;
    processor.perChannelMixer->prepareToPlay(sampleRate, blockSize);
}

void Lifecycle::finishLoadForOfflineRender()
{
    juce::uint32 target = 0;
    {
        std::unique_lock<std::mutex> lock(sessionMutex);
        if (!session.inFlight.has_value() || session.offlineGaveUpGeneration == session.generation)
            return;

        const bool ready = sessionCv.wait_for(
            lock, std::chrono::milliseconds(offlineWaitTimeoutMs), [this] {
                return exitRequested.load() || !session.inFlight.has_value()
                    || session.publishedGeneration == session.generation;
            });

        if (!ready)
        {
            // Render with whatever is loaded rather than stalling every block.
            session.offlineGaveUpGeneration = session.generation;
            DBG("FLAM: kit load did not finish within the offline wait; rendering without it");
            return;
        }

        if (exitRequested.load() || !session.inFlight.has_value())
            return;

        target = session.generation;
    }

    // The caller (processBlock) holds the callback lock, so no other block can run while the
    // mixer is rebuilt. The worker will find the outcome applied and skip it.
    reconfigure(target);
    commit(target);
}

// ============================================================================
// Worker

bool Lifecycle::isSuperseded(juce::uint32 generation) const
{
    const std::lock_guard<std::mutex> lock(sessionMutex);
    return exitRequested.load() || session.generation != generation;
}

void Lifecycle::workerLoop()
{
    for (;;)
    {
        Request request;
        {
            std::unique_lock<std::mutex> lock(sessionMutex);
            workerCv.wait(lock, [this] { return exitRequested.load() || session.queued.has_value(); });

            if (exitRequested.load())
                return;

            request = std::move(*session.queued);
            session.queued.reset();
        }

        run(request);
    }
}

void Lifecycle::run(const Request& request)
{
    const auto generation = request.generation;
    std::optional<Outcome> outcome;

    if (request.kind == Request::Kind::Load)
    {
        outcome = loadResolved(generation, request.file, false);
    }
    else
    {
        std::function<juce::Array<juce::File>()> searchRoots;
        {
            const std::lock_guard<std::mutex> lock(sessionMutex);
            searchRoots = locations.searchRoots;
        }

        const auto roots = searchRoots ? searchRoots() : juce::Array<juce::File>();
        if (isSuperseded(generation))
            return;

        const auto kitFile = findKit(request.reference, roots);
        if (isSuperseded(generation))
            return;

        if (kitFile == juce::File())
        {
            // Never substitute another kit. Keep the reference (and, via the Saved layout, the
            // mixer state) so saving the session again does not lose them.
            clearEngineKit();

            Outcome missing;
            missing.status = KitStatus::Missing;
            missing.reference = request.reference;
            missing.layout = Outcome::Layout::Saved;
            missing.error = "Kit not found: " + request.reference.getDisplayName();
            if (request.reference.path.isNotEmpty() && request.reference.path != request.reference.getDisplayName())
                missing.error << " (" << request.reference.path << ")";
            outcome = std::move(missing);
        }
        else
        {
            outcome = loadResolved(generation, kitFile, true);
            if (outcome && outcome->status == KitStatus::Failed)
            {
                outcome->reference = request.reference;
                outcome->layout = Outcome::Layout::Saved;
            }
        }
    }

    if (outcome)
        finish(generation, std::move(*outcome));
}

std::optional<Lifecycle::Outcome> Lifecycle::loadResolved(juce::uint32 generation,
                                                          const juce::File& kitFile,
                                                          bool reuseLoadedKit)
{
    std::shared_ptr<const DrumKit> kit;

    if (reuseLoadedKit && engineKit != nullptr && kitFile == engineFile)
    {
        // Same kit already in the engine (e.g. the host re-sends the session it just saved):
        // only the mixer needs re-applying.
        kit = engineKit;
    }
    else
    {
        // Parse here so the editor gets metadata without parsing again. FlamEngine::loadKit()
        // parses once more internally — its only entry point takes a File.
        FlamKitLoader loader;
        std::shared_ptr<const DrumKit> parsed = loader.loadKit(kitFile);

        if (isSuperseded(generation))
            return std::nullopt;

        if (parsed == nullptr)
        {
            clearEngineKit();

            Outcome failed;
            failed.status = KitStatus::Failed;
            failed.reference = KitReference::forFile(kitFile);
            failed.layout = Outcome::Layout::Keep;
            failed.error = "Could not load " + kitFile.getFullPathName();
            if (loader.getLastError().isNotEmpty())
                failed.error << ": " << loader.getLastError();
            return failed;
        }

        processor.engine.loadKit(kitFile);
        engineFile = kitFile;
        engineKit = parsed;
        kit = parsed;
    }

    if (!waitForEnginePreload(generation))
        return std::nullopt;

    Outcome loaded;
    loaded.status = KitStatus::Loaded;
    loaded.reference = KitReference::forFile(kitFile, kit->name);
    loaded.file = kitFile;
    loaded.kit = kit;
    loaded.layout = Outcome::Layout::Kit;
    loaded.channelNames = channelNamesFor(*kit);
    return loaded;
}

bool Lifecycle::waitForEnginePreload(juce::uint32 generation)
{
    // The engine's preload thread cannot be interrupted from here, but a newer request's
    // engine.loadKit()/clearKit() cancels it, so just stop waiting when superseded.
    std::unique_lock<std::mutex> lock(sessionMutex);

    while (!processor.engine.isKitLoaded())
    {
        if (exitRequested.load() || session.generation != generation)
            return false;

        workerCv.wait_for(lock, std::chrono::milliseconds(5));
    }

    return !exitRequested.load() && session.generation == generation;
}

void Lifecycle::clearEngineKit()
{
    processor.engine.clearKit();
    engineFile = juce::File();
    engineKit.reset();
}

std::vector<juce::String> Lifecycle::channelNamesFor(const DrumKit& kit) const
{
    // The kit's declared channels name the strips. getRequiredChannelCount() comes from the
    // loaded samples (never below 2, even for mono kits), so it only widens the layout when the
    // samples carry more channels than the kit declares.
    auto names = kit.channelNames;
    const int required = processor.engine.getRequiredChannelCount();

    int count = names.empty() ? required : static_cast<int>(names.size());
    if (required > 2 && required > count)
        count = required;

    count = juce::jlimit(1, Mixer::maxChannels, count);
    names.resize(static_cast<size_t>(count));

    for (size_t i = 0; i < names.size(); ++i)
        if (names[i].isEmpty())
            names[i] = "Channel " + juce::String(static_cast<int>(i) + 1);

    return names;
}

// ============================================================================
// Publish / reconfigure / commit

void Lifecycle::finish(juce::uint32 generation, Outcome outcome)
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load() || session.generation != generation)
            return;

        session.published = std::move(outcome);
        session.publishedGeneration = generation;
        session.publishedApplied = false;
    }
    sessionCv.notify_all();  // an offline processBlock may be waiting for this

    // The mixer must not be rebuilt while processBlock runs. In real-time mode suspend
    // processing (the host renders silence for the few blocks this takes) rather than hold the
    // callback lock and stall the audio thread. In offline mode hold the lock instead: the
    // render thread just waits, and no block is silenced.
    //
    // Never block on the callback lock, though: an offline processBlock holds it while it
    // waits for the newest request, which only this thread can produce. If that block applies
    // this outcome itself, or a newer request supersedes it, there is nothing left to lock for.
    std::optional<juce::ScopedTryLock> callbackLock;
    for (;;)
    {
        callbackLock.emplace(processor.getCallbackLock());
        if (callbackLock->isLocked())
            break;
        callbackLock.reset();

        std::unique_lock<std::mutex> lock(sessionMutex);
        if (exitRequested.load() || session.generation != generation
            || (session.publishedGeneration == generation && session.publishedApplied))
            break;
        sessionCv.wait_for(lock, std::chrono::milliseconds(1));
    }

    bool suspendedHere = false;
    bool wasSuspended = false;
    if (callbackLock.has_value())
    {
        if (processor.isNonRealtime())
        {
            reconfigure(generation);
        }
        else
        {
            wasSuspended = processor.isSuspended();
            processor.suspendProcessing(true);  // re-enters the (recursive) callback lock
            suspendedHere = true;
        }
        callbackLock.reset();  // a suspended processor renders silence without waiting on us
    }

    if (suspendedHere)
    {
        reconfigure(generation);
        if (!wasSuspended)
            processor.suspendProcessing(false);
    }

    commit(generation);
    processor.sendChangeMessage();
}

bool Lifecycle::reconfigure(juce::uint32 generation)
{
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);

    Outcome outcome;
    juce::ValueTree pending;
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (session.publishedGeneration != generation || session.publishedApplied)
            return false;

        // Superseded: the newer request rebuilds the mixer itself, and pendingMixerState now
        // belongs to it, so applying it to this outcome's layout would be wrong.
        if (session.generation != generation)
            return false;

        outcome = session.published;
        pending = session.pendingMixerState;
    }

    auto& mixer = *processor.perChannelMixer;

    std::vector<juce::String> names;
    bool rebuild = false;

    switch (outcome.layout)
    {
        case Outcome::Layout::Kit:
            names = outcome.channelNames;
            rebuild = true;
            break;

        case Outcome::Layout::Saved:
            names = Mixer::getChannelNamesFromState(pending);
            rebuild = !names.empty();
            break;

        case Outcome::Layout::Keep:
            break;
    }

    if (rebuild)
    {
        mixer.setNumChannels(static_cast<int>(names.size()), names);

        // Before the host's first prepareToPlay there is no rate/size yet; prepare with
        // placeholders so the strips are usable — prepareMixer() re-prepares with the real ones.
        mixer.prepareToPlay(preparedSampleRate > 0.0 ? preparedSampleRate : 44100.0,
                            preparedBlockSize > 0 ? preparedBlockSize : 512);
    }

    // Applied only after the layout exists: channel settings are matched by index.
    if (pending.isValid())
        mixer.setState(pending);

    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        session.publishedApplied = true;
        if (session.generation == generation)
            session.pendingMixerState = juce::ValueTree();  // the live mixer holds it now
    }
    return true;
}

void Lifecycle::commit(juce::uint32 generation)
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (session.generation != generation || session.publishedGeneration != generation
            || !session.publishedApplied || !session.inFlight.has_value())
            return;

        const auto& outcome = session.published;
        session.status = outcome.status;
        session.reference = outcome.reference;
        session.file = outcome.file;
        session.kit = outcome.kit;
        session.error = outcome.error;
        session.inFlight.reset();
        loadInFlight.store(false, std::memory_order_release);
    }
    sessionCv.notify_all();
}

} // namespace flam
