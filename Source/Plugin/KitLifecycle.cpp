// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "KitLifecycle.h"
#include "../Formats/FlamKitLoader.h"
#include "../Repository/KitIndex.h"
#include <algorithm>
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

juce::File fileFromPath(const juce::String& path)
{
    return juce::File::isAbsolutePath(path) ? juce::File(path) : juce::File();
}

bool contains(const std::vector<int>& rates, int rate)
{
    return std::find(rates.begin(), rates.end(), rate) != rates.end();
}

// How many times one request re-picks a variant because the host rate moved while it loaded.
constexpr int maxVariantAttempts = 4;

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
    session.switchTarget = request.kind == Request::Kind::Switch ? request.targetRate : 0;
    session.status = KitStatus::Loading;
    session.file = juce::File();
    session.kit.reset();
    session.error.clear();
    session.queued = std::move(request);

    loadInFlight.store(true, std::memory_order_release);
    workerCv.notify_all();
}

void Lifecycle::clearWarningsLocked()
{
    // Stream-wait timeouts are counted by the engine; only those after this point are reported.
    session.warning.clear();
    session.streamTimeoutsBefore = processor.engine.getStreamWaitTimeoutCount();
}

bool Lifecycle::shouldSwitchLocked() const
{
    // Only a committed, loaded variant, and only to a rate that is actually installed in its
    // depth: anything else would reload the same files for nothing.
    if (session.inFlight.has_value() || session.status != KitStatus::Loaded
        || !session.reference.isVariant())
        return false;

    const int rate = kitindex::toWholeHz(session.hostRate);
    return rate > 0 && rate != session.reference.sampleRate && contains(session.siblingRates, rate);
}

void Lifecycle::startSwitchLocked()
{
    // The reference stays the committed variant while the switch runs, so a save meanwhile
    // writes a kit that exists, plus the live mixer.
    Request request;
    request.kind = Request::Kind::Switch;
    request.file = fileFromPath(session.reference.path);
    request.reference = session.reference;
    request.targetRate = kitindex::toWholeHz(session.hostRate);
    startRequestLocked(std::move(request));
}

void Lifecycle::requestLoad(const juce::File& kitFile)
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load())
            return;

        session.reference = KitReference::forFile(kitFile);
        session.pendingMixerState = juce::ValueTree();
        session.siblingRates.clear();
        clearWarningsLocked();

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
        session.siblingRates.clear();
        clearWarningsLocked();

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
        session.siblingRates.clear();
        clearWarningsLocked();

        Request request;
        request.kind = Request::Kind::Load;
        request.file = kitFile;
        startRequestLocked(std::move(request));
    }
    processor.sendChangeMessage();
}

void Lifecycle::applyMasterState(const juce::ValueTree& mixerState)
{
    if (!mixerState.isValid())
        return;
    const auto master = withoutChannels(mixerState.createCopy());

    // mixerConfigMutex first: a reconfiguration (which applies a pending state) waits for us,
    // so a restore that arrives meanwhile is applied after, and its newer settings win.
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (session.pendingMixerState.isValid())
        {
            session.pendingMixerState.copyPropertiesFrom(master, nullptr);
            return;
        }
    }
    processor.perChannelMixer->setState(master);  // master settings only: no Channel nodes
}

void Lifecycle::setHostSampleRate(double sampleRate)
{
    if (sampleRate <= 0.0)
        return;

    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load() || juce::exactlyEqual(sampleRate, session.hostRate))
            return;

        session.hostRate = sampleRate;

        // A load or restore in flight picks its variant just before the engine load and checks
        // the rate again afterwards, so it needs nothing here. A switch for an older rate is
        // replaced; an idle variant kit switches if its depth is installed at the new rate.
        if (session.inFlight == Request::Kind::Switch)
        {
            if (session.switchTarget != kitindex::toWholeHz(sampleRate))
                startSwitchLocked();
        }
        else if (shouldSwitchLocked())
        {
            startSwitchLocked();
        }
    }
    processor.sendChangeMessage();  // the editor shows the session rate and downloads for it
}

void Lifecycle::rescanVariants()
{
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load() || !session.reference.isVariant() || session.hostRate <= 0.0)
            return;

        // A load or restore in flight scans the installs itself, and a kit already at the
        // session rate has nothing better to switch to.
        if (session.inFlight == Request::Kind::Load || session.inFlight == Request::Kind::Restore)
            return;
        if (!session.inFlight.has_value()
            && (session.status != KitStatus::Loaded
                || session.reference.sampleRate == kitindex::toWholeHz(session.hostRate)))
            return;

        startSwitchLocked();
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
    snapshot.warning = session.warning;

    // An offline render whose disk reads timed out has gaps. The engine counts them (the render
    // thread does nothing more), and the text is made here, off the audio thread.
    const auto timeouts = processor.engine.getStreamWaitTimeoutCount();
    if (const auto gaps = timeouts > session.streamTimeoutsBefore ? timeouts - session.streamTimeoutsBefore : 0; gaps > 0)
    {
        if (snapshot.warning.isNotEmpty())
            snapshot.warning << "\n";
        snapshot.warning << "An offline render has gaps: " << juce::String(static_cast<juce::int64>(gaps))
                         << (gaps == 1 ? " streamed sample" : " streamed samples")
                         << " did not arrive from disk in time and played as silence";
    }

    snapshot.generation = session.generation;
    snapshot.hostSampleRate = session.hostRate;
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
    {
        // During a variant switch this is still the committed variant, which exists; the kit
        // id and depth are what a later load goes by anyway.
        auto reference = session.reference;
        if (reference.isVariant() && session.hostRate > 0.0)
            reference.sessionSampleRate = kitindex::toWholeHz(session.hostRate);
        sessionTree.appendChild(reference.toValueTree(), nullptr);
    }

    juce::ValueTree mixerState;
    if (session.pendingMixerState.isValid())
    {
        // Restore still in flight: the mixer does not hold this state yet.
        mixerState = session.pendingMixerState.createCopy();
    }
    else
    {
        // A variant switch keeps every strip, so the live mixer is the session's mixer. A load,
        // or a restore of a session saved without mixer state, gives the new kit fresh strips:
        // the live ones belong to the previous kit and must not be saved with the new one.
        mixerState = processor.perChannelMixer->getState();
        if (session.inFlight == Request::Kind::Load || session.inFlight == Request::Kind::Restore)
            mixerState = withoutChannels(mixerState);
    }

    sessionTree.appendChild(mixerState, nullptr);
}

void Lifecycle::prepareMixer(double sampleRate, int blockSize)
{
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);
    preparedSampleRate = sampleRate;
    preparedBlockSize = blockSize;
    blockSampleRate.store(sampleRate, std::memory_order_relaxed);
    processor.perChannelMixer->prepareToPlay(sampleRate, blockSize);
    prepareEpoch.fetch_add(1, std::memory_order_acq_rel);
}

// ============================================================================
// Render cadence

void Lifecycle::forgetRenderCadence() noexcept
{
    if (cadenceEpoch.fetch_add(1, std::memory_order_acq_rel) + 1 == 0)
        cadenceEpoch.fetch_add(1, std::memory_order_acq_rel);  // 0 means "no epoch"
}

bool Lifecycle::isRealtimePaced() const noexcept
{
    const auto paced = realtimePacedEpoch.load(std::memory_order_acquire);
    return paced != 0 && paced == cadenceEpoch.load(std::memory_order_acquire);
}

bool Lifecycle::blockRendersOffline(int numSamples) noexcept
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    const auto epoch = cadenceEpoch.load(std::memory_order_acquire);

    if (epoch != windowEpoch || now - lastBlockMs > cadencePauseMs)
    {
        // A new render mode, the first block, or processing resumed after a pause: measure
        // afresh. A verdict outlives a pause, so a stale flag stays recognised on resume.
        windowEpoch = epoch;
        windowStartMs = now;
        windowAudioMs = 0.0;
    }
    else if (windowAudioMs >= cadenceWindowMs)
    {
        const bool realtimePace = now - windowStartMs >= realtimePaceRatio * windowAudioMs;
        realtimePacedEpoch.store(realtimePace ? epoch : 0u, std::memory_order_release);
        windowStartMs = now;
        windowAudioMs = 0.0;
    }
    lastBlockMs = now;

    const double rate = blockSampleRate.load(std::memory_order_relaxed);
    windowAudioMs += 1000.0 * numSamples / (rate > 0.0 ? rate : 44100.0);

    return rendersOffline();
}

void Lifecycle::waitForOfflineRender()
{
    // One deadline covers everything this block waits for.
    const int timeoutMs = offlineWaitMs.load();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    for (;;)
    {
        // A kit request first: loading a kit replaces whatever the engine was rebuilding.
        if (isLoadInFlight())
        {
            if (!finishRequestsForOfflineRender(deadline, timeoutMs))
                return;
            continue;
        }

        if (processor.engine.isKitLoaded())
            return;

        // Returns when the engine is ready, or early when a kit request starts meanwhile.
        if (!waitForEngineForOfflineRender(deadline, timeoutMs))
            return;
    }
}

bool Lifecycle::finishRequestsForOfflineRender(std::chrono::steady_clock::time_point deadline, int timeoutMs)
{
    // Loops because committing an outcome can start a follow-up variant switch (the host rate
    // changed while the kit loaded); the block must render with that one, too.
    for (;;)
    {
        juce::uint32 target = 0;
        {
            std::unique_lock<std::mutex> lock(sessionMutex);
            if (exitRequested.load() || session.offlineGaveUpGeneration == session.generation)
                return false;
            if (!session.inFlight.has_value())
                return true;

            const bool ready = sessionCv.wait_until(lock, deadline, [this] {
                return exitRequested.load() || !session.inFlight.has_value()
                    || session.publishedGeneration == session.generation;
            });

            if (!ready)
            {
                // Render with whatever is loaded rather than stalling every block, and say so:
                // the status stays Loading (it is), and the warning outlives the load.
                session.offlineGaveUpGeneration = session.generation;
                session.warning = "An offline render went ahead without the kit: it was still loading after "
                                + juce::String(timeoutMs / 1000.0, 1) + " s";
                lock.unlock();
                processor.sendChangeMessage();
                return false;
            }

            if (exitRequested.load())
                return false;
            if (!session.inFlight.has_value())
                return true;

            target = session.generation;
        }

        // The caller (processBlock) holds the callback lock, so no other block can run while the
        // mixer is rebuilt. The worker will find the outcome applied and skip it.
        reconfigure(target);
        commit(target);
    }
}

bool Lifecycle::waitForEngineForOfflineRender(std::chrono::steady_clock::time_point deadline, int timeoutMs)
{
    // The engine rebuilds its preloads after prepareToPlay() at a new rate. Each prepareToPlay()
    // is waited for once: after a timeout, later blocks render without waiting until the next one.
    // Only this (render) thread gives up, so the check holds for the whole wait.
    const auto prepare = prepareEpoch.load(std::memory_order_acquire);
    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        if (exitRequested.load() || session.offlineGaveUpPrepare == prepare)
            return false;
    }

    // The engine's readiness wakes the wait at once. A kit request starting meanwhile, or the
    // processor closing, signals nothing the engine waits on, so it is checked every millisecond.
    for (;;)
    {
        const bool beforeDeadline = std::chrono::steady_clock::now() < deadline;
        if (processor.engine.waitForKitReady(beforeDeadline ? 1 : 0))
            return true;
        if (exitRequested.load())
            return false;
        if (loadInFlight.load(std::memory_order_acquire))
            return true;  // a kit request: waitForOfflineRender() waits for it first
        if (!beforeDeadline)
            break;
    }

    {
        const std::lock_guard<std::mutex> lock(sessionMutex);
        session.offlineGaveUpPrepare = prepare;
        session.warning = "An offline render went ahead without the kit: its samples were still being "
                          "prepared for " + kitindex::formatSampleRate(kitindex::toWholeHz(session.hostRate))
                        + " after " + juce::String(timeoutMs / 1000.0, 1) + " s";
    }
    processor.sendChangeMessage();
    return false;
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
        // A user's pick is loaded as asked unless it is an installed variant and the host rate
        // is known: then the sibling at that rate, if installed.
        outcome = loadSelected(generation, request.file, 0, false);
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

        // Before the first prepareToPlay(), predict the host rate with the one the session was
        // saved at; a Switch only runs once the rate is known.
        const int predictedRate = request.kind == Request::Kind::Restore
                                    ? request.reference.sessionSampleRate : 0;

        juce::String note;
        auto kitFile = request.kind == Request::Kind::Switch && request.file.existsAsFile()
                         ? request.file
                         : resolveReference(request.reference, roots, predictedRate, note);
        if (isSuperseded(generation))
            return;

        if (request.kind == Request::Kind::Switch)
        {
            if (kitFile == juce::File())
            {
                // Its files are gone and no sibling is left: keep what the engine holds.
                Outcome keep;
                keep.status = engineKit != nullptr ? KitStatus::Loaded : KitStatus::Missing;
                keep.reference = request.reference;
                keep.file = engineFile;
                keep.kit = engineKit;
                keep.layout = Outcome::Layout::Keep;
                if (engineKit == nullptr)
                    keep.error = "Kit not found: " + request.reference.getDisplayName();
                outcome = std::move(keep);
            }
            else
            {
                outcome = loadSelected(generation, kitFile, 0, true);
                if (outcome && outcome->status == KitStatus::Loaded)
                    outcome->layout = Outcome::Layout::Variant;
            }
        }
        else if (kitFile == juce::File())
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
            if (note.isNotEmpty())
                missing.error << " - " << note;
            outcome = std::move(missing);
        }
        else
        {
            outcome = loadSelected(generation, kitFile, predictedRate, true);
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

int Lifecycle::sessionRateFor(int predictedRate) const
{
    const std::lock_guard<std::mutex> lock(sessionMutex);
    const int host = kitindex::toWholeHz(session.hostRate);
    return host > 0 ? host : juce::jmax(0, predictedRate);
}

juce::File Lifecycle::resolveReference(const KitReference& reference, const juce::Array<juce::File>& roots,
                                       int predictedRate, juce::String& note) const
{
    if (reference.isEmpty())
        return {};

    const auto saved = fileFromPath(reference.path);
    if (saved.existsAsFile())
        return saved;  // loadSelected() still picks the right sibling if it is a variant

    // An installed variant is found by identity (kit id + depth), at any rate: a session saved
    // at 48 kHz opens with the 44.1 kHz copy when that is the one installed here.
    auto kitId = reference.kitId;
    auto depth = reference.depth;
    if (kitId.isEmpty() && !kitindex::variantIdentityFromPath(reference.path, kitId, depth))
        return findKit(reference, roots);

    // The saved variant's own kits root, if it still exists, holds its siblings.
    auto searchRoots = roots;
    if (saved != juce::File())
        for (auto dir = saved.getParentDirectory(); dir.getParentDirectory() != dir; dir = dir.getParentDirectory())
        {
            juce::String id, dep;
            int rate = 0;
            if (kitindex::parseInstallDirName(dir.getFileName(), id, rate, dep))
            {
                searchRoots.addIfNotAlreadyThere(dir.getParentDirectory());
                break;
            }
        }

    const auto candidates = kitindex::findInstalledVariants(searchRoots, kitId, depth);
    if (!candidates.empty())
    {
        const int index = kitindex::chooseInstalledVariant(candidates, sessionRateFor(predictedRate),
                                                           reference.sampleRate);
        return candidates[(size_t)index].kitYaml;
    }

    // Not installed in this depth. A copy without install metadata may still be around (the
    // name search), but never another depth of the same kit: lite and full are different kits
    // to a mix.
    if (auto found = findKit(reference, searchRoots); found != juce::File())
    {
        const auto install = kitindex::findInstallOf(found);
        if (!install || (install->kitId == kitId && install->depth == depth))
            return found;
    }

    juce::StringArray otherDepths;
    for (const auto& v : kitindex::findInstalledVariants(searchRoots, kitId))
        otherDepths.addIfNotAlreadyThere(v.depth.isEmpty() ? juce::String("default") : v.depth);
    if (!otherDepths.isEmpty())
        note = "installed only as " + otherDepths.joinIntoString(", ")
             + (otherDepths.size() == 1 ? " depth" : " depths");
    return {};
}

std::optional<Lifecycle::Outcome> Lifecycle::loadSelected(juce::uint32 generation, const juce::File& requested,
                                                          int predictedRate, bool reuseLoadedKit)
{
    const auto install = kitindex::findInstallOf(requested);
    if (!install)
        return loadResolved(generation, requested, reuseLoadedKit);  // no install metadata: as asked

    // Siblings live next to it in the same kits root; their depth must match exactly.
    const juce::Array<juce::File> kitsRoot { install->dir.getParentDirectory() };

    for (int attempt = 0;; ++attempt)
    {
        auto siblings = kitindex::findInstalledVariants(kitsRoot, install->kitId, install->depth);
        if (std::none_of(siblings.begin(), siblings.end(),
                         [&](const kitindex::InstalledVariant& v) { return v.dir == install->dir; }))
            siblings.push_back(*install);

        const int rate = sessionRateFor(predictedRate);
        const auto& pick = siblings[(size_t)kitindex::chooseInstalledVariant(siblings, rate, install->sampleRate)];
        if (isSuperseded(generation))
            return std::nullopt;

        const bool isRequested = pick.kitYaml == requested;
        auto outcome = loadResolved(generation, pick.kitYaml, reuseLoadedKit, isRequested);
        if (outcome && outcome->status == KitStatus::Failed && !isRequested)
            outcome = loadResolved(generation, requested, true);  // the asked-for copy still works
        if (!outcome)
            return std::nullopt;

        // The host rate moved while the samples loaded: if another sibling is now the right
        // one, load that instead of publishing a copy for a stale rate.
        const int now = sessionRateFor(predictedRate);
        if (now != rate && attempt + 1 < maxVariantAttempts
            && siblings[(size_t)kitindex::chooseInstalledVariant(siblings, now, install->sampleRate)].dir != pick.dir)
            continue;

        if (outcome->status == KitStatus::Loaded)
        {
            const auto loadedInstall = outcome->file == pick.kitYaml ? pick : *install;
            outcome->reference.kitId = loadedInstall.kitId;
            outcome->reference.depth = loadedInstall.depth;
            outcome->reference.sampleRate = loadedInstall.sampleRate;
            outcome->reference.sessionSampleRate = rate;

            for (const auto& v : siblings)
                if (!contains(outcome->siblingRates, v.sampleRate))
                    outcome->siblingRates.push_back(v.sampleRate);
            std::sort(outcome->siblingRates.begin(), outcome->siblingRates.end());
        }
        return outcome;
    }
}

std::optional<Lifecycle::Outcome> Lifecycle::loadResolved(juce::uint32 generation,
                                                          const juce::File& kitFile,
                                                          bool reuseLoadedKit,
                                                          bool clearEngineOnFailure)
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
            if (clearEngineOnFailure)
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
    // Wakes the moment the engine has published (no kit request pending, which includes a rate
    // rebuild that started meanwhile). The preload thread cannot be interrupted from here, but a
    // newer request's engine.loadKit()/clearKit() cancels it, so stop waiting when superseded;
    // nothing signals the engine's wait for that, so it is checked every few milliseconds.
    while (!processor.engine.waitForKitReady(supersededCheckMs))
        if (isSuperseded(generation))
            return false;

    return !isSuperseded(generation);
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

    // A variant switch whose channels match changes nothing in the mixer: no pause, no lock.
    if (!touchesMixer(generation))
    {
        reconfigure(generation);
        commit(generation);
        processor.sendChangeMessage();
        return;
    }

    // The mixer must not be rebuilt while processBlock runs. In real-time mode suspend
    // processing (the host renders silence for the few blocks this takes) rather than hold the
    // callback lock and stall the audio thread. In offline mode hold the lock instead: the
    // render thread just waits, and no block is silenced. A non-realtime flag whose blocks
    // arrive at real-time pace counts as real time (rendersOffline()).
    //
    // Never block on the callback lock, though: an offline processBlock holds it while it
    // waits for the newest request (a newer load, or the variant switch a commit started),
    // which only this thread can produce. If that block applies this outcome itself, or a newer
    // request supersedes it, there is nothing left to lock for.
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
        if (rendersOffline())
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

bool Lifecycle::touchesMixer(juce::uint32 generation) const
{
    // Same lock order as reconfigure(). Only reconfigure() changes the strip layout, and only
    // for the current generation (ours), so the answer holds until it runs.
    const std::lock_guard<std::mutex> configLock(mixerConfigMutex);
    const std::lock_guard<std::mutex> lock(sessionMutex);

    if (session.publishedGeneration != generation || session.publishedApplied
        || session.generation != generation)
        return false;  // nothing to apply here

    const auto& outcome = session.published;
    if (session.pendingMixerState.isValid())
        return true;

    switch (outcome.layout)
    {
        case Outcome::Layout::Keep:
            return false;
        case Outcome::Layout::Variant:
            return Mixer::getChannelNamesFromState(processor.perChannelMixer->getState()) != outcome.channelNames;
        case Outcome::Layout::Kit:
        case Outcome::Layout::Saved:
            break;
    }
    return true;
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

        case Outcome::Layout::Variant:
            // Variants of a kit share their microphones, so normally nothing changes. Should a
            // variant declare other channels, rebuild for them and carry the settings over
            // (by microphone name where possible) rather than reset the strips.
            if (const auto live = mixer.getState(); Mixer::getChannelNamesFromState(live) != outcome.channelNames)
            {
                names = outcome.channelNames;
                rebuild = true;
                if (!pending.isValid())
                    pending = live;
            }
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

    // Applied only after the layout exists. The mixer matches channel settings by position, so
    // line them up with the layout by microphone name first where that is unambiguous.
    if (pending.isValid())
        mixer.setState(matchChannelsToLayout(pending, rebuild ? names
                                                             : Mixer::getChannelNamesFromState(mixer.getState())));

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
        session.siblingRates = outcome.siblingRates;
        session.inFlight.reset();
        session.switchTarget = 0;

        // The host rate changed after the variant was picked (prepareToPlay() during the
        // load): go straight on to the right one. Started under the same lock, so no waiter
        // ever sees the session idle with a variant for a stale rate.
        if (shouldSwitchLocked())
            startSwitchLocked();
        else
            loadInFlight.store(false, std::memory_order_release);
    }
    sessionCv.notify_all();
}

} // namespace flam
