// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "VoiceManager.h"
#include <limits>
#include <optional>
#include "SampleVoice.h"
#include "SampleStreamingManager.h"
#include "SampleRateConverter.h"
#include "../Formats/FlamKitLoader.h"
#include <juce_audio_formats/juce_audio_formats.h>

namespace flam {

namespace {

constexpr int PRELOAD_CONVERT_CHUNK = 16384;   // host frames per conversion step at load
constexpr double OFFLINE_PRELOAD_SECONDS = 30.0;

/** Host frames [0, dest length) of the reader's file, converted. The filter's history
 *  before frame 0 and its ring-out after the last frame read as silence. */
bool readConverted(juce::AudioFormatReader& reader, const SampleRateConverter& converter,
                   juce::AudioBuffer<float>& dest, std::vector<float>& scratch)
{
    const int numChannels = dest.getNumChannels();
    std::vector<float*> source(static_cast<size_t>(numChannels)), out(static_cast<size_t>(numChannels));

    for (int start = 0; start < dest.getNumSamples(); start += PRELOAD_CONVERT_CHUNK)
    {
        const int count = juce::jmin(PRELOAD_CONVERT_CHUNK, dest.getNumSamples() - start);
        const auto range = converter.getSourceRange(start, count);
        const auto length = static_cast<size_t>(range.getLength());

        scratch.resize(static_cast<size_t>(numChannels) * length);
        for (int ch = 0; ch < numChannels; ++ch)
        {
            source[static_cast<size_t>(ch)] = scratch.data() + static_cast<size_t>(ch) * length;
            out[static_cast<size_t>(ch)] = dest.getWritePointer(ch, start);
        }

        if (!reader.read(source.data(), numChannels, range.getStart(), static_cast<int>(length)))
            return false;
        converter.process(source.data(), range.getStart(), numChannels, start, count, out.data());
    }
    return true;
}

} // namespace

VoiceManager::VoiceManager(int numDiskWorkers)
{
    // One stream slot per SampleVoice, bound for life: a stolen voice keeps its ring
    // when it moves to a fade-overflow slot. voiceLock is the cache's consumer lock.
    streamingManager = std::make_unique<SampleStreamingManager>(
        TOTAL_VOICE_SLOTS, voiceLock,
        numDiskWorkers > 0 ? numDiskWorkers : SampleStreamingManager::DEFAULT_DISK_WORKERS);

    // TOTAL_VOICE_SLOTS = MAX_VOICES + FADE_OVERFLOW_SLOTS.
    // Slots [0, maxActiveVoices) serve new notes; slots [maxActiveVoices, TOTAL)
    // hold voices that are fading after a steal so the main slot is freed immediately.
    voices.resize(TOTAL_VOICE_SLOTS);
    for (int i = 0; i < TOTAL_VOICE_SLOTS; ++i)
        voices[static_cast<size_t>(i)].sampleVoice = std::make_unique<SampleVoice>(streamingManager.get(), i);

    gainScratch.malloc(SampleVoice::RENDER_CHUNK);

    std::fill(chokeGroupLastVoice.begin(), chokeGroupLastVoice.end(), -1);
}

VoiceManager::~VoiceManager()
{
    // Cancel + join the preload worker before any member it touches (currentKit,
    // voiceLock, streamingManager) begins destructing. A still-joinable std::thread
    // would call std::terminate, and a running loader would dereference freed memory.
    const std::lock_guard<std::mutex> loadGuard(loadMutex);
    stopBackgroundLoad();
}

void VoiceManager::prepareToPlay(double newSampleRate, int samplesPerBlock)
{
    const std::lock_guard<std::mutex> loadGuard(loadMutex);

    // The preloads (and cached conversions) are at the old rate: cancel any load that
    // targets it, and rebuild below. Same rate: nothing to redo.
    const bool rateChanged = RateRatio::rateKey(newSampleRate) != RateRatio::rateKey(sampleRate);
    if (rateChanged)
        stopBackgroundLoad();

    {
        std::optional<SampleStreamingManager::ServiceLock> service;   // workers idle
        if (rateChanged)
            service.emplace(*streamingManager);

        {
            const juce::SpinLock::ScopedLockType lock(voiceLock);
            sampleRate = newSampleRate;
            blockSize = samplesPerBlock;
            for (auto& voice : voices)
            {
                voice.sampleVoice->prepareToPlay(newSampleRate, samplesPerBlock);   // closes its stream
                voice.isActive = false;
                voice.midiNote = -1;
                voice.chokeGroup = -1;
            }

            if (rateChanged)
            {
                preloadRate = 0.0;   // triggerNote starts nothing until the rebuild publishes
                streamingManager->getCache().unpublishAll();
            }
        }

        if (rateChanged)
            streamingManager->getCache().reset();   // nothing can acquire an entry any more
    }

    streamingManager->prepareToPlay(newSampleRate, samplesPerBlock);

    if (rateChanged && currentKit)
    {
        isKitLoading.store(true);
        const bool offline = offlineMode.load();
        loaderThread = std::thread([this, offline, newSampleRate] { loadSamples(offline, newSampleRate, true); });
    }
}

void VoiceManager::releaseResources()
{
    // Do NOT clear the loaded kit here. releaseResources() runs on every audio device
    // stop/reconfigure — e.g. changing the buffer size or sample rate in the standalone's
    // audio settings — and the host calls prepareToPlay() again immediately afterward,
    // expecting the plugin to keep working. Discarding currentKit silenced all playback
    // until an app restart (which reloaded the last kit). Kit teardown belongs in
    // clearKit()/loadKit()/the destructor, not in the device lifecycle. The preloadBuffers
    // stay at the rate they were converted to: a prepareToPlay at the same rate reuses them,
    // one at another rate rebuilds them.
    {
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        silenceAllVoices();
    }

    streamingManager->releaseResources();
}

void VoiceManager::renderNextBlock(juce::AudioBuffer<float>& outputBuffer,
                                   int startSample, int numSamples)
{
    const juce::SpinLock::ScopedLockType lock(voiceLock);

    const SampleVoice::RenderContext context{ gainScratch.get(), isNonRealtime() };

    for (auto& voice : voices)
    {
        if (!voice.isActive)
            continue;

        voice.sampleVoice->renderNextBlock(outputBuffer, startSample, numSamples, context);

        if (!voice.sampleVoice->isActive())
            silenceVoice(voice);   // closes its stream; frees nothing
    }
}

void VoiceManager::silenceVoice(Voice& voice)
{
    voice.sampleVoice->reset();
    voice.isActive = false;
    voice.midiNote = -1;
    voice.chokeGroup = -1;
}

void VoiceManager::silenceAllVoices(bool onlyStreaming)
{
    for (auto& voice : voices)
        if (!onlyStreaming || voice.sampleVoice->isStreaming())
            silenceVoice(voice);
}

void VoiceManager::triggerNote(int midiNote, float velocity, int sampleOffset)
{
    const juce::SpinLock::ScopedLockType lock(voiceLock);

    // Preloads at another rate (a rebuild is pending) would play at the wrong pitch.
    if (!currentKit || RateRatio::rateKey(preloadRate) != RateRatio::rateKey(sampleRate))
        return;

    // Find the drum piece for this MIDI note
    const DrumPiece* targetPiece = nullptr;
    for (const auto& piece : currentKit->pieces)
    {
        if (piece.midiNote == midiNote)
        {
            targetPiece = &piece;
            break;
        }
    }

    if (!targetPiece || targetPiece->articulations.empty())
        return;

    // For now, use the first articulation (later could support articulation switching)
    const auto& articulation = targetPiece->articulations[0];

    // Find best velocity layer (uses smart round-robin internally)
    const SampleLayer* bestLayer = findBestLayer(articulation, velocity, midiNote);

    // A layer whose preload hasn't been published yet (kit still loading) can't play.
    if (!bestLayer || !bestLayer->preloadBuffer)
        return;

    // Track this sample to avoid immediate repetition in future round-robin selections
    if (midiNote >= 0 && midiNote < 128)
        recentSamples[static_cast<size_t>(midiNote)].addSample(bestLayer);

    // Find free voice
    const int voiceIndex = findFreeVoice();
    if (voiceIndex < 0)
        return;

    auto& voice = voices[static_cast<size_t>(voiceIndex)];

    // Voice stealing: if the selected slot is still active, fade it out instead
    // of hard-cutting to avoid a click from a step discontinuity.
    if (voice.isActive)
    {
        const int fadeSlot = voice.sampleVoice->isFadingOut() ? -1 : findFadeSlot();
        if (fadeSlot >= 0)
        {
            // Swap it to a fade-overflow slot so it can ramp to silence while the new
            // note starts immediately here. Its ring and stream move with it.
            auto& fadeVoice = voices[static_cast<size_t>(fadeSlot)];
            std::swap(voice.sampleVoice, fadeVoice.sampleVoice);

            const int fadeSamples = static_cast<int>(sampleRate * 0.010); // 10 ms
            fadeVoice.sampleVoice->beginFadeOut(fadeSamples);
            fadeVoice.isActive   = true;
            fadeVoice.midiNote   = -1;   // prevent choke-group interactions
            fadeVoice.chokeGroup = -1;
        }

        // Already fading (near-silent) or no fade slot free: stop it here. Otherwise this
        // resets the idle voice that was swapped in from the fade slot.
        silenceVoice(voice);
    }

    // Stop any currently playing instances of the same MIDI note: a short release gives a
    // smooth crossfade and stops "machine gun" buildup when retriggering the same drum.
    for (int i = 0; i < static_cast<int>(voices.size()); ++i)
    {
        auto& other = voices[static_cast<size_t>(i)];
        if (i != voiceIndex && other.isActive && other.midiNote == midiNote)
            other.sampleVoice->forceQuickRelease();
    }

    // Handle choke groups (e.g., hi-hat open/closed)
    if (articulation.chokeGroup >= 0)
    {
        handleChokeGroup(articulation.chokeGroup, voiceIndex);
        voice.chokeGroup = articulation.chokeGroup;
    }

    // Set envelope parameters from articulation
    voice.sampleVoice->setEnvelopeParameters(
        articulation.attackTime,
        articulation.holdTime,
        articulation.decayTime,
        articulation.sustainLevel,
        articulation.releaseTime
    );

    // Starts streaming the remainder into this voice's ring if the sample needs it.
    voice.sampleVoice->startNote(*bestLayer, velocity, sampleOffset);

    if (!voice.sampleVoice->isActive())
    {
        voice.chokeGroup = -1;
        return;
    }

    voice.midiNote = midiNote;
    voice.isActive = true;
}

void VoiceManager::releaseNote(int midiNote, int sampleOffset)
{
    juce::ignoreUnused(sampleOffset);
    const juce::SpinLock::ScopedLockType lock(voiceLock);

    for (auto& voice : voices)
        if (voice.isActive && voice.midiNote == midiNote)
            voice.sampleVoice->stopNote();
}

void VoiceManager::loadKit(std::unique_ptr<DrumKit> kit)
{
    if (!kit)
        return;

    // Serialize against concurrent loadKit()/clearKit() — the editor fires one detached
    // thread per kit click (PluginEditor::loadKitFromPath), so two rapid switches can race
    // here. Not real-time safe: call only from a non-audio thread.
    const std::lock_guard<std::mutex> loadGuard(loadMutex);

    // Cancel + join any in-flight preload before we swap the kit it holds raw pointers
    // into — otherwise the old worker would write into freed SampleLayers (use-after-free).
    stopBackgroundLoad();

    std::unique_ptr<DrumKit> oldKit;
    {
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        silenceAllVoices();               // no voice may point into the old kit
        oldKit = std::move(currentKit);
        currentKit = std::move(kit);
        preloadRate = 0.0;                // playable once the loader installs the converters
        streamingManager->getCache().unpublishAll();
        for (auto& history : recentSamples)
            history.clear();

        // Apply kit settings
        setPolyphony(currentKit->settings.maxPolyphony);
        setRoundRobinEnabled(currentKit->settings.useRoundRobin);
    }
    retireKit(std::move(oldKit));         // freed outside the spin lock

    // Set BEFORE launching so isKitLoaded()/waitForKitLoaded() never observe a false
    // "loaded" in the gap between launch and the worker's first store.
    isKitLoading.store(true);

    // Owned + joinable (see stopBackgroundLoad) — replaces the old detached juce::Thread::launch.
    const bool offline = offlineMode.load();
    const double targetRate = sampleRate;   // loadMutex held: prepareToPlay can't change it
    loaderThread = std::thread([this, offline, targetRate] { loadSamples(offline, targetRate, false); });
}

void VoiceManager::loadSamples(bool offline, double targetRate, bool rebuild)
{
    juce::AudioFormatManager formatManager;
    formatManager.registerBasicFormats();

    // Collect the layers to load under the lock, then do the slow I/O without it.
    std::vector<SampleLayer*> layersToLoad;
    {
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        if (!currentKit)
        {
            isKitLoading.store(false);
            return;
        }

        for (auto& piece : currentKit->pieces)
            for (auto& articulation : piece.articulations)
                for (auto& layer : articulation.layers)
                    layersToLoad.push_back(&layer);
    }

    struct StagedLayer
    {
        SampleLayer* layer;
        std::shared_ptr<juce::AudioBuffer<float>> preload;   // null: drop the layer's preload
        double sampleRate;
        juce::int64 length;
    };
    std::vector<StagedLayer> staged;
    staged.reserve(layersToLoad.size());
    int ringChannels = 0;   // widest sample that outlasts its preload

    // One converter pair per source rate that differs from the host's.
    auto converters = std::make_unique<ConverterBank>();
    converters->targetRate = targetRate;
    std::vector<float> scratch;

    for (auto* layer : layersToLoad)
    {
        // Bail promptly if a newer loadKit()/clearKit()/prepareToPlay()/destructor asked us
        // to stop — keeps their join() fast (worst case: one in-flight preload read).
        if (abortLoad.load())
        {
            isKitLoading.store(false);
            return;
        }

        // A rebuild must not leave a preload at the old rate behind.
        auto drop = [&]
        {
            if (rebuild)
                staged.push_back({ layer, nullptr, layer->sourceSampleRate, layer->totalSampleLength });
        };

        if (!layer->sampleFile.existsAsFile())
        {
            drop();
            continue;
        }

        std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(layer->sampleFile));
        if (!reader)
        {
            drop();
            continue;
        }

        const auto totalLength = reader->lengthInSamples;
        const int numChannels = static_cast<int>(reader->numChannels);
        const double srcSampleRate = reader->sampleRate;
        const auto ratio = RateRatio::between(srcSampleRate, targetRate);
        const auto hostLength = ratio.targetLengthOf(totalLength);

        // Real-time: the first PRELOAD_MS (100 ms) — it covers the attack while the disk
        // workers fill the voice's ring. Offline: the whole sample, capped at 30 s; the
        // ring streams anything longer. Host frames.
        const auto preloadLimit = offline
            ? static_cast<juce::int64>(targetRate * OFFLINE_PRELOAD_SECONDS)
            : static_cast<juce::int64>(SampleStreamingManager::getPreloadSamples(targetRate));
        const int preloadFrames = static_cast<int>(juce::jmin(preloadLimit, hostLength));

        auto preloadBuffer = std::make_shared<juce::AudioBuffer<float>>(numChannels, preloadFrames);
        bool ok = false;
        if (ratio.isUnity())
        {
            ok = reader->read(preloadBuffer.get(), 0, preloadFrames, 0, true, true);
        }
        else if (const auto* pair = converters->add(srcSampleRate))
        {
            // Best tier: it is also what a non-realtime tail and the converted cache use,
            // so those continue the preload exactly.
            ok = readConverted(*reader, pair->best, *preloadBuffer, scratch);
        }

        if (!ok)
        {
            drop();
            continue;
        }

        if (hostLength > preloadFrames)
            ringChannels = juce::jmax(ringChannels, numChannels);

        staged.push_back({ layer, std::move(preloadBuffer), srcSampleRate, totalLength });
    }

    if (abortLoad.load())
    {
        isKitLoading.store(false);
        return;
    }

    // Size the stream pool and install the converters before any layer of this kit can
    // play. A first load is playable layer by layer as it publishes; a rebuild only once
    // every layer is at the new rate.
    installStreaming(ringChannels, std::move(converters), rebuild ? 0.0 : targetRate);

    bool aborted = false;
    for (auto& s : staged)
    {
        if (abortLoad.load())
        {
            aborted = true;
            break;
        }

        // Publish under voiceLock: every reader of these fields (triggerNote, the voices,
        // getRequiredChannelCount) holds it. Pointer moves only — anything replaced is
        // freed after the lock.
        std::shared_ptr<juce::AudioBuffer<float>> replaced;
        {
            const juce::SpinLock::ScopedLockType pub(voiceLock);
            if (s.layer->preloadBuffer)   // replacing a playable preload: stop voices reading it
                for (auto& voice : voices)
                    if (voice.isActive && voice.sampleVoice->getCurrentLayer() == s.layer)
                        silenceVoice(voice);
            replaced = std::exchange(s.layer->preloadBuffer, std::move(s.preload));
            s.layer->sourceSampleRate = s.sampleRate;
            s.layer->totalSampleLength = s.length;
        }
    }

    if (rebuild && !aborted)
    {
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        preloadRate = targetRate;
    }

    isKitLoading.store(false);
}

void VoiceManager::installStreaming(int numChannels, std::unique_ptr<const ConverterBank> converters,
                                    double playableRate)
{
    const int wanted = juce::jlimit(0, SampleStreamingManager::MAX_CHANNELS, numChannels);

    std::unique_ptr<SampleStreamingManager::Pool> pool;
    if (wanted != streamingManager->getPoolChannels())
        pool = streamingManager->allocatePool(wanted);    // allocation, no locks held

    {
        auto service = streamingManager->lockService();   // disk workers idle
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        silenceAllVoices(/*onlyStreaming*/ true);         // nothing may read the old rings or converters
        if (pool)
            streamingManager->swapPool(pool);
        streamingManager->swapConverters(converters);
        preloadRate = playableRate;
    }
    pool.reset();         // the old pool and converters, freed outside the locks
    converters.reset();
    streamingManager->startDiskWorkers();
}

void VoiceManager::retireKit(std::unique_ptr<DrumKit> kit)
{
    // Every stream was closed and the cache unpublished under voiceLock. Taking the service
    // lock waits out a disk read or cache fill that started before that, so nothing
    // references the kit's layers afterwards.
    {
        auto service = streamingManager->lockService();
        streamingManager->clearReaderCache();   // files may have changed on disk
        streamingManager->getCache().reset();
    }
    kit.reset();
}

void VoiceManager::stopBackgroundLoad()
{
    // Caller MUST hold loadMutex, and MUST NOT hold voiceLock: the worker takes voiceLock
    // to publish each layer, so joining while holding it would deadlock.
    abortLoad.store(true);
    if (loaderThread.joinable())
        loaderThread.join();
    abortLoad.store(false);
    isKitLoading.store(false);
}

void VoiceManager::clearKit()
{
    // Serialize with loadKit and cancel/join any in-flight preload BEFORE freeing the kit
    // it points into. Not real-time safe: non-audio thread only.
    const std::lock_guard<std::mutex> loadGuard(loadMutex);
    stopBackgroundLoad();

    std::unique_ptr<DrumKit> oldKit;
    {
        const juce::SpinLock::ScopedLockType lock(voiceLock);
        silenceAllVoices();
        oldKit = std::move(currentKit);
        preloadRate = 0.0;
        streamingManager->getCache().unpublishAll();
        for (auto& history : recentSamples)
            history.clear();
    }
    retireKit(std::move(oldKit));
    installStreaming(0, nullptr, 0.0);
}

void VoiceManager::setPolyphony(int maxVoices)
{
    maxActiveVoices.store(juce::jlimit(1, MAX_VOICES, maxVoices));
}

void VoiceManager::setOfflineMode(bool offline)
{
    offlineMode.store(offline);
    streamingManager->setNonRealtime(isNonRealtime());
}

void VoiceManager::setNonRealtime(bool shouldBeNonRealtime) noexcept
{
    nonRealtime.store(shouldBeNonRealtime);
    streamingManager->setNonRealtime(isNonRealtime());
}

double VoiceManager::getPreloadRate() const
{
    const juce::SpinLock::ScopedLockType lock(voiceLock);
    return preloadRate;
}

uint64_t VoiceManager::getStreamUnderrunCount() const noexcept
{
    return streamingManager->getUnderrunCount();
}

size_t VoiceManager::getStreamPoolBytes() const noexcept
{
    return streamingManager->getPoolBytes();
}

int VoiceManager::getStreamPoolChannels() const noexcept
{
    return streamingManager->getPoolChannels();
}

int VoiceManager::findFreeVoice() const
{
    const int maxVoices = maxActiveVoices.load();

    // Pass 1: inactive voice — best choice, no audible artifact.
    for (int i = 0; i < maxVoices; ++i)
        if (!voices[static_cast<size_t>(i)].isActive)
            return i;

    // Pass 2: already-fading voice — it will be hard-stopped, but it's nearly
    // silent so the artifact is minimal compared to cutting a fully-active voice.
    int oldestFadingIndex = -1;
    juce::int64 oldestFadingAge = -1;
    for (int i = 0; i < maxVoices; ++i)
    {
        const auto& sv = *voices[static_cast<size_t>(i)].sampleVoice;
        if (voices[static_cast<size_t>(i)].isActive && sv.isFadingOut() && sv.getAge() > oldestFadingAge)
        {
            oldestFadingAge   = sv.getAge();
            oldestFadingIndex = i;
        }
    }
    if (oldestFadingIndex >= 0)
        return oldestFadingIndex;

    // Pass 3: steal the oldest active (non-fading) voice. The caller will move
    // it to a fade-overflow slot so it can ramp to silence rather than hard-cut.
    int oldestVoiceIndex = -1;
    juce::int64 oldestAge = -1;
    for (int i = 0; i < maxVoices; ++i)
    {
        const auto& sv = *voices[static_cast<size_t>(i)].sampleVoice;
        if (!sv.isFadingOut() && sv.getAge() > oldestAge)
        {
            oldestAge        = sv.getAge();
            oldestVoiceIndex = i;
        }
    }

    return oldestVoiceIndex;
}

int VoiceManager::findFadeSlot() const
{
    const int maxVoices = maxActiveVoices.load();
    for (int i = maxVoices; i < TOTAL_VOICE_SLOTS; ++i)
        if (!voices[static_cast<size_t>(i)].isActive)
            return i;
    return -1;
}

void VoiceManager::handleChokeGroup(int chokeGroup, int excludeVoice)
{
    if (chokeGroup < 0 || chokeGroup >= MAX_CHOKE_GROUPS)
        return;

    // Quick-release every other voice in this choke group (hi-hat open/closed, etc.);
    // its stream stops at the end of the release.
    for (int i = 0; i < static_cast<int>(voices.size()); ++i)
    {
        auto& voice = voices[static_cast<size_t>(i)];
        if (i != excludeVoice && voice.isActive && voice.chokeGroup == chokeGroup)
            voice.sampleVoice->forceQuickRelease();
    }

    chokeGroupLastVoice[static_cast<size_t>(chokeGroup)] = excludeVoice;
}

const SampleLayer* VoiceManager::findBestLayer(const Articulation& articulation,
                                               float velocity, int midiNote)
{
    // Allocation-free: counts candidates, then walks to the chosen one. Candidates keep
    // the kit's layer order, so a seeded RNG picks the same layer as before.
    const auto& layers = articulation.layers;
    if (layers.empty())
        return nullptr;

    // Layers whose range covers the velocity. When none does (a hole in the kit's ranges,
    // or a humanized velocity landing between two), every layer whose range is nearest
    // qualifies — never blindly layers[0], which is usually the softest sample — so
    // round-robin still works.
    auto distanceTo = [velocity](const SampleLayer& layer)
    {
        return velocity < layer.velocityMin ? layer.velocityMin - velocity
                                            : velocity - layer.velocityMax;
    };

    bool anyInRange = false;
    float nearest = std::numeric_limits<float>::max();
    for (const auto& layer : layers)
    {
        if (velocity >= layer.velocityMin && velocity <= layer.velocityMax)
            anyInRange = true;
        nearest = juce::jmin(nearest, distanceTo(layer));
    }

    constexpr float tolerance = 1.0e-6f;
    auto isCandidate = [&](const SampleLayer& layer)
    {
        return anyInRange ? (velocity >= layer.velocityMin && velocity <= layer.velocityMax)
                          : distanceTo(layer) <= nearest + tolerance;
    };

    int numCandidates = 0;
    const SampleLayer* firstCandidate = nullptr;
    for (const auto& layer : layers)
    {
        if (isCandidate(layer))
        {
            if (firstCandidate == nullptr)
                firstCandidate = &layer;
            ++numCandidates;
        }
    }

    // One candidate, or round-robin off: the first candidate.
    if (numCandidates <= 1 || !useRoundRobin.load() || midiNote < 0 || midiNote >= 128)
        return firstCandidate;

    // Smart round-robin: skip the last min(3, candidates - 1) samples played on this note,
    // then pick randomly among the rest (per-instance RNG, seedable for tests).
    const auto& history = recentSamples[static_cast<size_t>(midiNote)];
    const int historySize = juce::jmin(3, numCandidates - 1);

    int numAvailable = 0;
    for (const auto& layer : layers)
        if (isCandidate(layer) && !history.wasRecentlyPlayed(&layer, historySize))
            ++numAvailable;

    // All recently played (can't happen with this history size): use every candidate.
    const bool skipRecent = numAvailable > 0;
    if (!skipRecent)
        numAvailable = numCandidates;

    int pick = rng.nextInt(numAvailable);
    for (const auto& layer : layers)
    {
        if (!isCandidate(layer) || (skipRecent && history.wasRecentlyPlayed(&layer, historySize)))
            continue;
        if (pick-- == 0)
            return &layer;
    }

    return firstCandidate;
}

int VoiceManager::getActiveVoiceCount() const
{
    const juce::SpinLock::ScopedLockType lock(voiceLock);
    const int maxVoices = maxActiveVoices.load();
    int count = 0;
    // Count only the main voice zone; fade-overflow voices are transparent to
    // the polyphony meter — they're transient artifacts of voice stealing.
    for (int i = 0; i < maxVoices; ++i)
        if (voices[static_cast<size_t>(i)].isActive)
            ++count;
    return count;
}

int VoiceManager::getRequiredChannelCount() const
{
    const juce::SpinLock::ScopedLockType lock(voiceLock);

    if (!currentKit)
        return 2;  // Default to stereo

    int maxChannels = 2;  // Minimum stereo

    // Scan all samples in the kit to find the maximum channel count
    for (const auto& piece : currentKit->pieces)
        for (const auto& articulation : piece.articulations)
            for (const auto& layer : articulation.layers)
                if (layer.preloadBuffer)
                    maxChannels = juce::jmax(maxChannels, layer.preloadBuffer->getNumChannels());

    return maxChannels;
}

} // namespace flam
