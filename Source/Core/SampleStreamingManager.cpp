// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "SampleStreamingManager.h"
#include "../Formats/FlamKitLoader.h"
#include <cmath>
#include <limits>

#if JUCE_LINUX || JUCE_MAC || JUCE_BSD
 #include <time.h>
#endif

namespace flam {

namespace {
constexpr int IDLE_WAIT_MS = 2;   // worker poll interval when no ring needs data
constexpr int READER_CACHE_SIZE = 64;

double threadCpuSeconds() noexcept
{
   #if JUCE_LINUX || JUCE_MAC || JUCE_BSD
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        return static_cast<double>(t.tv_sec) + 1.0e-9 * static_cast<double>(t.tv_nsec);
   #endif
    return 0.0;
}
} // namespace

// ---- Worker -------------------------------------------------------------------------------

/** One disk worker: its own service mutex, open readers and conversion scratch. */
class SampleStreamingManager::Worker : public juce::Thread
{
public:
    Worker(SampleStreamingManager& manager, int workerIndex)
        : juce::Thread("FlamDiskStreamer " + juce::String(workerIndex))
        , owner(manager)
        , index(workerIndex)
    {
        formats.registerBasicFormats();
    }

    ~Worker() override { stopThread(2000); }

    void run() override { owner.workerLoop(*this); }

    /** Open reader for the file, reusing a cached one (LRU). */
    juce::AudioFormatReader* getReader(const juce::File& file)
    {
        const auto& path = file.getFullPathName();
        for (auto it = readers.begin(); it != readers.end(); ++it)
        {
            if (it->path == path)
            {
                readers.splice(readers.begin(), readers, it);   // promote; keeps the pointer valid
                return readers.front().reader.get();
            }
        }

        std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(file));
        if (!reader)
            return nullptr;   // never cache a null reader

        readers.push_front({ path, std::move(reader) });
        if (static_cast<int>(readers.size()) > READER_CACHE_SIZE)
            readers.pop_back();   // closes the least recently used file
        return readers.front().reader.get();
    }

    /** Planar scratch, numChannels x frames; grows on the worker thread only. */
    float* const* sourceScratch(int numChannels, juce::int64 frames)
    {
        const auto need = static_cast<size_t>(numChannels) * static_cast<size_t>(frames);
        if (source.size() < need)
            source.resize(need);
        for (int ch = 0; ch < numChannels; ++ch)
            sourcePointers[ch] = source.data() + static_cast<size_t>(ch) * static_cast<size_t>(frames);
        return sourcePointers;
    }

    float* const* seamScratch(int numChannels)
    {
        const auto need = static_cast<size_t>(numChannels) * SEAM_FRAMES;
        if (seam.size() < need)
            seam.resize(need);
        for (int ch = 0; ch < numChannels; ++ch)
            seamPointers[ch] = seam.data() + static_cast<size_t>(ch) * SEAM_FRAMES;
        return seamPointers;
    }

    SampleStreamingManager& owner;
    const int index;
    std::mutex serviceMutex;   // held around each unit of work; see ServiceLock
    std::atomic<double> cpuSeconds{0.0};

    struct CachedReader
    {
        juce::String path;
        std::unique_ptr<juce::AudioFormatReader> reader;
    };
    // Bounded LRU of open readers keyed by path (MRU first). A kit hammers the same files,
    // so re-opening a WAV (open + header parse) per read would be wasted work.
    std::list<CachedReader> readers;

private:
    juce::AudioFormatManager formats;
    std::vector<float> source, seam;
    float* sourcePointers[MAX_CHANNELS]{};
    float* seamPointers[MAX_CHANNELS]{};
};

// ---- Lifetime -----------------------------------------------------------------------------

SampleStreamingManager::SampleStreamingManager(int slotCount, juce::SpinLock& consumerLock, int numDiskWorkers)
    : numSlots(juce::jmax(0, slotCount))
    , slots(std::make_unique<Slot[]>(static_cast<size_t>(juce::jmax(0, slotCount))))
    , cache(consumerLock)
{
    // Raised cosine: the first streamed frame is (almost) all best tier, like the
    // preload before it; the last frame of the seam is all realtime tier.
    for (int i = 0; i < SEAM_FRAMES; ++i)
        seamWeights[i] = static_cast<float>(0.5 - 0.5 * std::cos(juce::MathConstants<double>::pi
                                                                * (static_cast<double>(i) + 0.5) / SEAM_FRAMES));

    for (int i = 0; i < juce::jmax(1, numDiskWorkers); ++i)
        workers.push_back(std::make_unique<Worker>(*this, i));
}

SampleStreamingManager::~SampleStreamingManager()
{
    for (auto& worker : workers)
        worker->signalThreadShouldExit();
    for (auto& worker : workers)
        worker->stopThread(2000);
}

void SampleStreamingManager::prepareToPlay(double sampleRate, int)
{
    hostRate.store(sampleRate);
    startDiskWorkers();
}

void SampleStreamingManager::startDiskWorkers()
{
    // The audio thread never wakes a worker (signalling takes a lock); they poll.
    for (auto& worker : workers)
        if (!worker->isThreadRunning())
            worker->startThread(juce::Thread::Priority::high);
}

void SampleStreamingManager::releaseResources()
{
    // Streams are closed by VoiceManager; the workers and the pool stay for the next prepare.
}

int SampleStreamingManager::getPreloadSamples(double sr)
{
    return static_cast<int>((sr * PRELOAD_MS) / 1000.0);
}

ConversionQuality SampleStreamingManager::getTailQuality() const noexcept
{
    switch (tailQuality.load())
    {
        case TailQuality::realtime: return ConversionQuality::realtime;
        case TailQuality::best:     return ConversionQuality::best;
        case TailQuality::automatic: break;
    }
    return nonRealtime.load() ? ConversionQuality::best : ConversionQuality::realtime;
}

double SampleStreamingManager::getWorkerCpuSeconds() const noexcept
{
    double total = 0.0;
    for (const auto& worker : workers)
        total += worker->cpuSeconds.load(std::memory_order_relaxed);
    return total;
}

// ---- Pool, converters, service lock -------------------------------------------------------

std::unique_ptr<SampleStreamingManager::Pool> SampleStreamingManager::allocatePool(int numChannels) const
{
    auto newPool = std::make_unique<Pool>();
    newPool->numChannels = juce::jlimit(0, MAX_CHANNELS, numChannels);

    const size_t floats = static_cast<size_t>(numSlots) * static_cast<size_t>(newPool->numChannels)
                        * static_cast<size_t>(RING_FRAMES);
    if (floats > 0)
    {
        // Not zeroed: pages are first touched by a worker when it writes them, so a slot
        // that never streams costs address space only, and the audio thread only ever
        // reads frames a worker has already written.
        newPool->data.malloc(floats);
        newPool->bytes = floats * sizeof(float);
    }
    return newPool;
}

SampleStreamingManager::ServiceLock SampleStreamingManager::lockService()
{
    return ServiceLock(*this);
}

SampleStreamingManager::ServiceLock::ServiceLock(SampleStreamingManager& manager) : owner(manager)
{
    // Workers stop taking their mutex while a request is pending, so this can't starve.
    owner.serviceLockRequests.fetch_add(1, std::memory_order_acq_rel);
    owner.dataReady.signal();   // a non-realtime waiter rechecks now and gives up
    for (auto& worker : owner.workers)
        worker->serviceMutex.lock();
}

SampleStreamingManager::ServiceLock::~ServiceLock()
{
    for (auto it = owner.workers.rbegin(); it != owner.workers.rend(); ++it)
        (*it)->serviceMutex.unlock();
    owner.serviceLockRequests.fetch_sub(1, std::memory_order_acq_rel);
}

void SampleStreamingManager::swapPool(std::unique_ptr<Pool>& newPool) noexcept
{
    std::swap(pool, newPool);
    poolChannels.store(pool ? pool->numChannels : 0, std::memory_order_relaxed);
    poolBytes.store(pool ? pool->bytes : 0, std::memory_order_relaxed);
}

void SampleStreamingManager::swapConverters(std::unique_ptr<const ConverterBank>& converters) noexcept
{
    std::swap(converterBank, converters);
    numConverters.store(converterBank ? static_cast<int>(converterBank->entries.size()) : 0,
                        std::memory_order_relaxed);
}

void SampleStreamingManager::clearReaderCache()
{
    for (auto& worker : workers)
        worker->readers.clear();
}

int SampleStreamingManager::getPoolChannels() const noexcept
{
    return poolChannels.load(std::memory_order_relaxed);
}

size_t SampleStreamingManager::getPoolBytes() const noexcept
{
    return poolBytes.load(std::memory_order_relaxed);
}

float* SampleStreamingManager::ringChannel(int slot, int channel) const noexcept
{
    return pool->data.get()
         + (static_cast<size_t>(slot) * static_cast<size_t>(pool->numChannels) + static_cast<size_t>(channel))
               * static_cast<size_t>(RING_FRAMES);
}

const float* SampleStreamingManager::getRingChannel(int slot, int channel) const noexcept
{
    return ringChannel(slot, channel);
}

// ---- Consumer side ------------------------------------------------------------------------

bool SampleStreamingManager::openStream(int slot, const SampleLayer& layer, juce::int64 startFrame,
                                        juce::int64 endFrame, int numChannels) noexcept
{
    if (slot < 0 || slot >= numSlots || !pool || pool->numChannels <= 0
        || numChannels <= 0 || endFrame <= startFrame)
        return false;

    // A file at another rate streams through its converters; none means it can't stream.
    const RateConverters* converters = nullptr;
    if (!RateRatio::between(layer.sourceSampleRate, hostRate.load()).isUnity())
    {
        converters = converterBank ? converterBank->find(layer.sourceSampleRate) : nullptr;
        if (converters == nullptr
            || RateRatio::rateKey(converterBank->targetRate) != RateRatio::rateKey(hostRate.load()))
            return false;
    }

    auto& s = slots[static_cast<size_t>(slot)];
    s.streaming.store(false, std::memory_order_release);
    s.generation = (s.generation + 1) & GENERATION_MASK;

    s.layer.store(&layer, std::memory_order_relaxed);
    s.converters.store(converters, std::memory_order_relaxed);
    s.numChannels.store(juce::jmin(numChannels, pool->numChannels), std::memory_order_relaxed);
    s.endFrame.store(endFrame, std::memory_order_relaxed);
    s.readFloor.store(startFrame, std::memory_order_relaxed);
    s.seamStart.store(startFrame, std::memory_order_relaxed);
    // Release: a worker that sees this generation sees every field above.
    s.writeHead.store(pack(s.generation, startFrame), std::memory_order_release);
    s.streaming.store(true, std::memory_order_release);
    return true;
}

void SampleStreamingManager::closeStream(int slot) noexcept
{
    if (slot < 0 || slot >= numSlots)
        return;

    auto& s = slots[static_cast<size_t>(slot)];
    s.streaming.store(false, std::memory_order_release);
    s.generation = (s.generation + 1) & GENERATION_MASK;
    s.writeHead.store(pack(s.generation, 0), std::memory_order_release);
}

void SampleStreamingManager::setStreamEnd(int slot, juce::int64 endFrame) noexcept
{
    if (slot < 0 || slot >= numSlots)
        return;

    slots[static_cast<size_t>(slot)].endFrame.store(endFrame, std::memory_order_release);
}

void SampleStreamingManager::setReadPosition(int slot, juce::int64 frame) noexcept
{
    if (slot < 0 || slot >= numSlots)
        return;

    // Release: a worker may overwrite older frames only after we've read them.
    slots[static_cast<size_t>(slot)].readFloor.store(frame, std::memory_order_release);
}

juce::int64 SampleStreamingManager::getAvailableEnd(int slot) const noexcept
{
    if (slot < 0 || slot >= numSlots)
        return 0;

    return frameOf(slots[static_cast<size_t>(slot)].writeHead.load(std::memory_order_acquire));
}

void SampleStreamingManager::notifyWorkers()
{
    for (auto& worker : workers)
        worker->notify();
}

juce::int64 SampleStreamingManager::waitForFrames(int slot, juce::int64 frameEnd)
{
    auto available = getAvailableEnd(slot);
    if (available >= frameEnd || slot < 0 || slot >= numSlots)
        return available;

    const auto& s = slots[static_cast<size_t>(slot)];
    const auto generation = s.generation;
    const auto startMs = juce::Time::getMillisecondCounter();

    waitingConsumers.fetch_add(1, std::memory_order_acq_rel);
    while (available < frameEnd
           && s.failedGeneration.load(std::memory_order_acquire) != generation
           && serviceLockRequests.load(std::memory_order_acquire) == 0
           && juce::Time::getMillisecondCounter() - startMs < static_cast<juce::uint32>(NON_REALTIME_TIMEOUT_MS))
    {
        notifyWorkers();      // wake them from their idle poll
        dataReady.wait(2);
        available = getAvailableEnd(slot);
    }
    waitingConsumers.fetch_sub(1, std::memory_order_acq_rel);
    return available;
}

// ---- Disk workers -------------------------------------------------------------------------

void SampleStreamingManager::workerLoop(Worker& worker)
{
    while (!worker.threadShouldExit())
    {
        bool didWork = false;
        if (serviceLockRequests.load(std::memory_order_acquire) == 0)
        {
            const std::lock_guard<std::mutex> service(worker.serviceMutex);
            didWork = serviceOneSlot(worker);
            if (!didWork && worker.index == 0)
                didWork = serviceCache(worker);   // only when no ring needs data
        }
        worker.cpuSeconds.store(threadCpuSeconds(), std::memory_order_relaxed);

        if (didWork)
        {
            if (waitingConsumers.load(std::memory_order_acquire) > 0)
                dataReady.signal();
        }
        else
        {
            worker.wait(IDLE_WAIT_MS);
        }
    }
}

bool SampleStreamingManager::serviceOneSlot(Worker& worker)
{
    if (!pool || pool->numChannels <= 0)
        return false;

    // Serve the ring closest to running dry: least buffered audio ahead of its reader.
    // Another worker may claim the same slot first; then pick again.
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        int best = -1;
        juce::int64 bestRunway = std::numeric_limits<juce::int64>::max();

        for (int i = 0; i < numSlots; ++i)
        {
            auto& s = slots[static_cast<size_t>(i)];
            if (!s.streaming.load(std::memory_order_acquire) || s.claimed.load(std::memory_order_acquire))
                continue;

            const uint64_t head = s.writeHead.load(std::memory_order_acquire);
            if (s.failedGeneration.load(std::memory_order_acquire) == generationOf(head))
                continue;

            const juce::int64 written = frameOf(head);
            const juce::int64 floor   = s.readFloor.load(std::memory_order_acquire);
            const juce::int64 end     = s.endFrame.load(std::memory_order_acquire);
            const juce::int64 start   = juce::jmax(written, floor);
            const juce::int64 limit   = juce::jmin(end, floor + RING_FRAMES);
            const juce::int64 room    = limit - start;
            if (room <= 0 || (room < MIN_READ_FRAMES && limit < end))
                continue;

            if (written - floor < bestRunway)
            {
                best = i;
                bestRunway = written - floor;
            }
        }

        if (best < 0)
            return false;

        auto& s = slots[static_cast<size_t>(best)];
        bool expected = false;
        if (!s.claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            continue;   // another worker took it

        // Re-read under the claim: only the claimant writes this ring.
        const uint64_t head = s.writeHead.load(std::memory_order_acquire);
        const uint32_t generation = generationOf(head);
        const juce::int64 floor = s.readFloor.load(std::memory_order_acquire);
        const juce::int64 end   = s.endFrame.load(std::memory_order_acquire);
        const juce::int64 start = juce::jmax(frameOf(head), floor);
        const juce::int64 room  = juce::jmin(end, floor + RING_FRAMES) - start;
        const auto* layer = s.layer.load(std::memory_order_acquire);
        const auto* converters = s.converters.load(std::memory_order_acquire);
        const int numChannels = juce::jmin(s.numChannels.load(std::memory_order_relaxed), pool->numChannels);

        if (!s.streaming.load(std::memory_order_acquire) || room <= 0
            || s.failedGeneration.load(std::memory_order_acquire) == generation)
        {
            s.claimed.store(false, std::memory_order_release);
            continue;
        }

        const int count = static_cast<int>(juce::jmin(room, static_cast<juce::int64>(MAX_READ_FRAMES)));
        auto* reader = (layer != nullptr && numChannels > 0) ? worker.getReader(layer->sampleFile) : nullptr;

        bool ok = reader != nullptr;
        if (ok && converters == nullptr)
        {
            // The file is at the host rate: read straight into the ring, one read per
            // contiguous span (two when the range wraps).
            const int first = ringIndex(start);
            const int firstCount = juce::jmin(count, RING_FRAMES - first);

            float* dest[MAX_CHANNELS];
            for (int ch = 0; ch < numChannels; ++ch)
                dest[ch] = ringChannel(best, ch) + first;
            ok = reader->read(dest, numChannels, start, firstCount);

            if (ok && firstCount < count)
            {
                for (int ch = 0; ch < numChannels; ++ch)
                    dest[ch] = ringChannel(best, ch);
                ok = reader->read(dest, numChannels, start + firstCount, count - firstCount);
            }
            sourceFramesRead.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
        }
        else if (ok)
        {
            ok = readConverted(worker, *reader, *converters, best, numChannels, start, count,
                               s.seamStart.load(std::memory_order_relaxed));
        }

        if (!ok)
        {
            s.failedGeneration.store(generation, std::memory_order_release);   // stop retrying
        }
        else
        {
            // Publish. Fails (and the frames are discarded) if the stream was closed or
            // reopened while we read; a reopened stream's frames are rewritten first.
            auto expectedHead = head;
            s.writeHead.compare_exchange_strong(expectedHead, pack(generation, start + count),
                                                std::memory_order_acq_rel, std::memory_order_relaxed);
        }

        s.claimed.store(false, std::memory_order_release);
        return true;
    }

    return true;   // lost every claim race: there is work, look again at once
}

bool SampleStreamingManager::readConverted(Worker& worker, juce::AudioFormatReader& reader,
                                           const RateConverters& converters, int slot, int numChannels,
                                           juce::int64 start, int count, juce::int64 seamStart)
{
    const auto& tier = converters.forQuality(getTailQuality());

    // A realtime tail starts from the best tier, which made the preload before it, and
    // crossfades to the realtime tier over SEAM_FRAMES.
    const juce::int64 seamEnd = seamStart + SEAM_FRAMES;
    const int seamCount = (&tier == &converters.realtime && start < seamEnd)
                              ? static_cast<int>(juce::jmin(static_cast<juce::int64>(count), seamEnd - start))
                              : 0;

    // Source frames for every target frame, including the filter history before `start`
    // (from before the preload boundary on the first read). The reader zero-fills
    // anything outside the file.
    auto range = tier.getSourceRange(start, count);
    if (seamCount > 0)
        range = range.getUnionWith(converters.best.getSourceRange(start, seamCount));

    auto* const* source = worker.sourceScratch(numChannels, range.getLength());
    if (!reader.read(source, numChannels, range.getStart(), static_cast<int>(range.getLength())))
        return false;
    sourceFramesRead.fetch_add(static_cast<uint64_t>(range.getLength()), std::memory_order_relaxed);

    // Convert into the ring, one call per contiguous span.
    const int first = ringIndex(start);
    const int firstCount = juce::jmin(count, RING_FRAMES - first);
    float* dest[MAX_CHANNELS];
    for (int ch = 0; ch < numChannels; ++ch)
        dest[ch] = ringChannel(slot, ch) + first;
    tier.process(source, range.getStart(), numChannels, start, firstCount, dest);

    if (firstCount < count)
    {
        for (int ch = 0; ch < numChannels; ++ch)
            dest[ch] = ringChannel(slot, ch);
        tier.process(source, range.getStart(), numChannels, start + firstCount, count - firstCount, dest);
    }

    if (seamCount > 0)
    {
        auto* const* bestFrames = worker.seamScratch(numChannels);
        converters.best.process(source, range.getStart(), numChannels, start, seamCount, bestFrames);

        const auto offset = static_cast<int>(start - seamStart);
        for (int ch = 0; ch < numChannels; ++ch)
        {
            float* ring = ringChannel(slot, ch);
            for (int i = 0; i < seamCount; ++i)
            {
                float& frame = ring[ringIndex(start + i)];
                const float b = bestFrames[ch][i];
                frame = b + seamWeights[offset + i] * (frame - b);
            }
        }
    }
    return true;
}

bool SampleStreamingManager::serviceCache(Worker& worker)
{
    cache.maintain();

    auto* entry = cache.nextFill();
    if (entry == nullptr)
        return false;

    const auto total = static_cast<juce::int64>(entry->audio.getNumSamples());
    if (entry->filled >= total)
        return cache.publish(entry);   // false: the consumer lock was busy, retry later

    const auto* converters = converterBank ? converterBank->find(entry->sourceRate) : nullptr;
    auto* reader = (converters != nullptr && entry->layer != nullptr) ? worker.getReader(entry->layer->sampleFile)
                                                                      : nullptr;
    const int numChannels = juce::jmin(entry->audio.getNumChannels(), MAX_CHANNELS);
    if (reader == nullptr || numChannels <= 0)
    {
        cache.abandon(entry);
        return true;
    }

    // One step at a time, so a ring that needs data waits at most one step.
    const int count = static_cast<int>(juce::jmin(total - entry->filled, static_cast<juce::int64>(CACHE_FILL_FRAMES)));
    const auto& best = converters->best;
    const auto range = best.getSourceRange(entry->filled, count);

    auto* const* source = worker.sourceScratch(numChannels, range.getLength());
    if (!reader->read(source, numChannels, range.getStart(), static_cast<int>(range.getLength())))
    {
        cache.abandon(entry);
        return true;
    }
    sourceFramesRead.fetch_add(static_cast<uint64_t>(range.getLength()), std::memory_order_relaxed);

    float* dest[MAX_CHANNELS];
    for (int ch = 0; ch < numChannels; ++ch)
        dest[ch] = entry->audio.getWritePointer(ch, static_cast<int>(entry->filled));
    best.process(source, range.getStart(), numChannels, entry->filled, count, dest);
    entry->filled += count;
    return true;
}

} // namespace flam
