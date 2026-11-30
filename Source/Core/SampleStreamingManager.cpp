// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "SampleStreamingManager.h"
#include "RealtimeProbe.h"
#include "../Formats/FlamKitLoader.h"
#include <algorithm>
#include <cmath>
#include <limits>

#if JUCE_LINUX || JUCE_MAC || JUCE_BSD
 #include <time.h>
#endif

namespace flam {

namespace {
// Idle workers poll, because the audio thread can't wake them (signalling a JUCE
// WaitableEvent takes a std::mutex). Every 2 ms while a stream is open (a ring may need
// data any moment); backing off to 16 ms when nothing streams (a new stream's 100 ms
// preload covers that); and, with no stream pool at all, only when woken (a pool being
// installed, a ServiceLock released, a non-realtime waiter), or once a second.
constexpr int IDLE_WAIT_MS = 2;
constexpr int IDLE_MAX_WAIT_MS = 16;
constexpr int IDLE_NO_POOL_WAIT_MS = 1000;

/** How long a stream whose file failed waits before a worker tries it again. */
juce::uint32 retryDelayMs(uint32_t failures) noexcept
{
    return juce::jmin(1000u, 20u << juce::jmin(failures > 0 ? failures - 1 : 0u, 6u));
}

bool reached(juce::uint32 nowMs, juce::uint32 atMs) noexcept
{
    return static_cast<juce::int32>(nowMs - atMs) >= 0;
}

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

// ---- Reader pool --------------------------------------------------------------------------

/**
 * The sample files open for the disk workers: shared by all of them, at most `capacity`
 * at once, least recently used closed first. A reader keeps a file position, so each is
 * leased to one worker at a time; two workers reading one file each get a reader.
 * Workers only (a mutex); clear() with the workers idle.
 */
class SampleStreamingManager::ReaderPool
{
    struct Entry
    {
        juce::String path;
        std::unique_ptr<juce::AudioFormatReader> reader;
        uint64_t lastUse{0};
        bool inUse{false};
    };

public:
    /** A leased reader; returned to the pool when destroyed. */
    class Lease
    {
    public:
        Lease() = default;
        Lease(ReaderPool& owner, Entry* leased) noexcept : pool(&owner), entry(leased) {}
        Lease(Lease&& other) noexcept
            : pool(std::exchange(other.pool, nullptr)), entry(std::exchange(other.entry, nullptr)), keep(other.keep)
        {
        }
        Lease& operator=(Lease&&) = delete;
        ~Lease()
        {
            if (pool != nullptr && entry != nullptr)
                pool->giveBack(entry, keep);
        }

        juce::AudioFormatReader* get() const noexcept { return entry != nullptr ? entry->reader.get() : nullptr; }
        /** A read failed: close the file instead of reusing the reader. */
        void discard() noexcept { keep = false; }

    private:
        ReaderPool* pool{nullptr};
        Entry* entry{nullptr};
        bool keep{true};
    };

    explicit ReaderPool(int maxOpen) : capacity(maxOpen) {}

    /** A reader for `file`, opened with `formats` (the caller's) if none is idle. An
     *  empty lease if the file can't be opened, even after closing every idle file (the
     *  process may be out of descriptors); the caller retries later. */
    Lease acquire(const juce::File& file, juce::AudioFormatManager& formats)
    {
        const auto path = file.getFullPathName();
        std::unique_ptr<Entry> evicted;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto& e : entries)
            {
                if (!e->inUse && e->path == path)
                {
                    e->inUse = true;
                    return { *this, e.get() };
                }
            }
            // Full: close the least recently used idle file. capacity >= workers, so one
            // is idle (every other worker leases at most one reader or opens one).
            if (static_cast<int>(entries.size()) + opening >= capacity)
                evicted = takeLeastRecentIdle();
            ++opening;
        }
        evicted.reset();   // closes the file, outside the lock

        auto reader = open(file, formats);
        if (reader == nullptr)
        {
            closeIdle();
            reader = open(file, formats);
        }

        const std::lock_guard<std::mutex> lock(mutex);
        --opening;
        if (reader == nullptr)
            return {};
        auto entry = std::make_unique<Entry>();
        entry->path = path;
        entry->reader = std::move(reader);
        entry->lastUse = ++clock;
        entry->inUse = true;
        entries.push_back(std::move(entry));
        numOpen.store(static_cast<int>(entries.size()), std::memory_order_relaxed);
        return { *this, entries.back().get() };
    }

    /** Closes every file. No lease may be outstanding (the workers are idle). */
    void clear()
    {
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto& e : entries)
            jassertquiet(!e->inUse);
        entries.clear();
        numOpen.store(0, std::memory_order_relaxed);
    }

    int getNumOpen() const noexcept { return numOpen.load(std::memory_order_relaxed); }

private:
    static std::unique_ptr<juce::AudioFormatReader> open(const juce::File& file, juce::AudioFormatManager& formats)
    {
        FLAM_RT_FILE_OPEN();
        return std::unique_ptr<juce::AudioFormatReader>(formats.createReaderFor(file));
    }

    void giveBack(Entry* entry, bool keep)
    {
        std::unique_ptr<Entry> closed;
        const std::lock_guard<std::mutex> lock(mutex);
        entry->inUse = false;
        entry->lastUse = ++clock;
        if (!keep)
        {
            auto it = std::find_if(entries.begin(), entries.end(), [entry](const auto& e) { return e.get() == entry; });
            if (it != entries.end())
            {
                closed = std::move(*it);
                entries.erase(it);
                numOpen.store(static_cast<int>(entries.size()), std::memory_order_relaxed);
            }
        }
        // `closed` is destroyed after the lock is released (declared before it).
    }

    /** Mutex held: removes the least recently used idle entry, if any. */
    std::unique_ptr<Entry> takeLeastRecentIdle()
    {
        auto lru = entries.end();
        for (auto it = entries.begin(); it != entries.end(); ++it)
            if (!(*it)->inUse && (lru == entries.end() || (*it)->lastUse < (*lru)->lastUse))
                lru = it;
        if (lru == entries.end())
            return {};
        auto entry = std::move(*lru);
        entries.erase(lru);
        numOpen.store(static_cast<int>(entries.size()), std::memory_order_relaxed);
        return entry;
    }

    void closeIdle()
    {
        std::vector<std::unique_ptr<Entry>> closed;
        const std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
        {
            if ((*it)->inUse)
            {
                ++it;
                continue;
            }
            closed.push_back(std::move(*it));
            it = entries.erase(it);
        }
        numOpen.store(static_cast<int>(entries.size()), std::memory_order_relaxed);
    }

    const int capacity;
    std::mutex mutex;
    std::vector<std::unique_ptr<Entry>> entries;
    int opening{0};
    uint64_t clock{0};
    std::atomic<int> numOpen{0};
};

// ---- Worker -------------------------------------------------------------------------------

/** One disk worker: its own service mutex, file formats and conversion scratch. */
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

    ~Worker() override { stop(); }

    /** Stops the thread without ever killing it: a read stalled on a network share would
     *  otherwise die holding the service mutex and a half-written ring. */
    void stop()
    {
        signalThreadShouldExit();
        notify();
        if (!waitForThreadToExit(2000))
        {
            juce::Logger::writeToLog("FlamDiskStreamer: waiting for a disk read to finish");
            waitForThreadToExit(-1);
        }
    }

    void run() override { owner.workerLoop(*this); }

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
    juce::AudioFormatManager formats;

private:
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

    const int numWorkers = juce::jmax(1, numDiskWorkers);
    readers = std::make_unique<ReaderPool>(juce::jmax(MAX_OPEN_FILES, numWorkers));
    for (int i = 0; i < numWorkers; ++i)
        workers.push_back(std::make_unique<Worker>(*this, i));
}

SampleStreamingManager::~SampleStreamingManager()
{
    for (auto& worker : workers)
    {
        worker->signalThreadShouldExit();
        worker->notify();
    }
    for (auto& worker : workers)
        worker->stop();
}

void SampleStreamingManager::prepareToPlay(double sampleRate, int)
{
    hostRate.store(sampleRate);
    startDiskWorkers();
}

void SampleStreamingManager::startDiskWorkers()
{
    // Not the audio thread: it never wakes a worker (signalling takes a lock); they poll.
    // Woken here because a new pool or converters may have work for them.
    for (auto& worker : workers)
        if (!worker->isThreadRunning())
            worker->startThread(juce::Thread::Priority::high);
    notifyWorkers();
}

void SampleStreamingManager::setWorkersPaused(bool paused)
{
    workersPaused.store(paused, std::memory_order_release);
    if (paused)
    {
        // Wait out a pass already under way; any later one sees the flag (it is checked
        // again under the service mutex).
        for (auto& worker : workers)
        {
            const std::lock_guard<std::mutex> drain(worker->serviceMutex);
        }
    }
    else
    {
        notifyWorkers();
    }
}

int SampleStreamingManager::getNumOpenFiles() const noexcept
{
    return readers->getNumOpen();
}

int SampleStreamingManager::idleWaitMs(bool streamsOpen, int idlePasses) const noexcept
{
    if (poolChannels.load(std::memory_order_relaxed) <= 0)
        return IDLE_NO_POOL_WAIT_MS;
    if (streamsOpen)
        return IDLE_WAIT_MS;
    return juce::jmin(IDLE_MAX_WAIT_MS, IDLE_WAIT_MS << juce::jmin(idlePasses, 3));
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
    owner.notifyWorkers();   // they backed off while it was held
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
    readers->clear();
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
    s.bestTail.store(getTailQuality() == ConversionQuality::best, std::memory_order_relaxed);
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

juce::int64 SampleStreamingManager::waitForFrames(int slot, juce::int64 frameEnd, juce::uint32 deadlineMs)
{
    auto available = getAvailableEnd(slot);
    if (available >= frameEnd || slot < 0 || slot >= numSlots)
        return available;

    auto& s = slots[static_cast<size_t>(slot)];
    const auto generation = s.generation;
    if (s.abandonedGeneration == generation)
        return available;   // this stream already timed out: don't stall every block on it

    auto fileGaveUp = [&s, generation]
    {
        const auto f = s.failure.load(std::memory_order_acquire);
        return failureGeneration(f) == generation
            && failureCount(f) >= static_cast<uint32_t>(NON_REALTIME_GIVE_UP_FAILURES);
    };

    FLAM_RT_BLOCKING_WAIT();
    waitingConsumers.fetch_add(1, std::memory_order_acq_rel);
    while (available < frameEnd && !fileGaveUp() && serviceLockRequests.load(std::memory_order_acquire) == 0)
    {
        if (reached(juce::Time::getMillisecondCounter(), deadlineMs))
        {
            s.abandonedGeneration = generation;
            waitTimeouts.fetch_add(1, std::memory_order_relaxed);
            break;
        }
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
    int idlePasses = 0;
    while (!worker.threadShouldExit())
    {
        bool didWork = false;
        bool streamsOpen = false;
        if (serviceLockRequests.load(std::memory_order_acquire) == 0
            && !workersPaused.load(std::memory_order_acquire))
        {
            const std::lock_guard<std::mutex> service(worker.serviceMutex);
            if (!workersPaused.load(std::memory_order_acquire))
            {
                didWork = serviceOneSlot(worker, streamsOpen);
                if (!didWork && worker.index == 0)
                    didWork = serviceCache(worker);   // only when no ring needs data
            }
        }
        worker.cpuSeconds.store(threadCpuSeconds(), std::memory_order_relaxed);
        workerPasses.fetch_add(1, std::memory_order_relaxed);

        if (didWork)
        {
            idlePasses = 0;
            if (waitingConsumers.load(std::memory_order_acquire) > 0)
                dataReady.signal();
        }
        else
        {
            worker.wait(idleWaitMs(streamsOpen, idlePasses));
            idlePasses = juce::jmin(idlePasses + 1, 8);
        }
    }
}

bool SampleStreamingManager::serviceOneSlot(Worker& worker, bool& sawStream)
{
    if (!pool || pool->numChannels <= 0)
        return false;

    // A file that failed is retried once its backoff has passed.
    auto backingOff = [](uint64_t failure, uint32_t generation, juce::uint32 nowMs)
    {
        return failureCount(failure) > 0 && failureGeneration(failure) == generation
            && !reached(nowMs, failureRetryAt(failure));
    };

    // Serve the ring closest to running dry: least buffered audio ahead of its reader.
    // Another worker may claim the same slot first; then pick again.
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        int best = -1;
        juce::int64 bestRunway = std::numeric_limits<juce::int64>::max();
        const auto nowMs = juce::Time::getMillisecondCounter();

        for (int i = 0; i < numSlots; ++i)
        {
            auto& s = slots[static_cast<size_t>(i)];
            if (!s.streaming.load(std::memory_order_acquire))
                continue;
            sawStream = true;
            if (s.claimed.load(std::memory_order_acquire))
                continue;

            const uint64_t head = s.writeHead.load(std::memory_order_acquire);
            if (backingOff(s.failure.load(std::memory_order_acquire), generationOf(head), nowMs))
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

        // Re-read under the claim: only the claimant writes this ring and its failure word.
        const uint64_t head = s.writeHead.load(std::memory_order_acquire);
        const uint32_t generation = generationOf(head);
        const juce::int64 floor = s.readFloor.load(std::memory_order_acquire);
        const juce::int64 end   = s.endFrame.load(std::memory_order_acquire);
        const juce::int64 start = juce::jmax(frameOf(head), floor);
        const juce::int64 room  = juce::jmin(end, floor + RING_FRAMES) - start;
        const auto* layer = s.layer.load(std::memory_order_acquire);
        const auto* converters = s.converters.load(std::memory_order_acquire);
        const bool bestTail = s.bestTail.load(std::memory_order_relaxed);
        const int numChannels = juce::jmin(s.numChannels.load(std::memory_order_relaxed), pool->numChannels);
        const uint64_t failure = s.failure.load(std::memory_order_acquire);

        if (!s.streaming.load(std::memory_order_acquire) || room <= 0 || backingOff(failure, generation, nowMs))
        {
            s.claimed.store(false, std::memory_order_release);
            continue;
        }

        const int count = static_cast<int>(juce::jmin(room, static_cast<juce::int64>(MAX_READ_FRAMES)));
        auto lease = (layer != nullptr && numChannels > 0) ? readers->acquire(layer->sampleFile, worker.formats)
                                                           : ReaderPool::Lease();
        auto* reader = lease.get();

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
            ok = readConverted(worker, *reader, *converters, bestTail, best, numChannels, start, count,
                               s.seamStart.load(std::memory_order_relaxed));
        }

        if (!ok)
        {
            // The file couldn't be opened or read: a drive waking up, a share reconnecting,
            // or the process out of file descriptors. Retry with backoff.
            if (reader != nullptr)
                lease.discard();
            readFailures.fetch_add(1, std::memory_order_relaxed);
            const uint32_t failures = (failureGeneration(failure) == generation ? failureCount(failure) : 0u) + 1u;
            s.failure.store(packFailure(generation, failures,
                                        juce::Time::getMillisecondCounter() + retryDelayMs(failures)),
                            std::memory_order_release);
        }
        else
        {
            if (failureCount(failure) > 0)
                s.failure.store(0, std::memory_order_release);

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
                                           const RateConverters& converters, bool bestTail, int slot,
                                           int numChannels, juce::int64 start, int count, juce::int64 seamStart)
{
    const auto& tier = bestTail ? converters.best : converters.realtime;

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
    const int numChannels = juce::jmin(entry->audio.getNumChannels(), MAX_CHANNELS);
    auto lease = (converters != nullptr && entry->layer != nullptr && numChannels > 0)
                     ? readers->acquire(entry->layer->sampleFile, worker.formats)
                     : ReaderPool::Lease();
    auto* reader = lease.get();
    if (reader == nullptr)
    {
        readFailures.fetch_add(1, std::memory_order_relaxed);
        cache.abandon(entry);   // the layer may be admitted again after RETRY_AFTER_MS
        return true;
    }

    // One step at a time, so a ring that needs data waits at most one step.
    const int count = static_cast<int>(juce::jmin(total - entry->filled, static_cast<juce::int64>(CACHE_FILL_FRAMES)));
    const auto& best = converters->best;
    const auto range = best.getSourceRange(entry->filled, count);

    auto* const* source = worker.sourceScratch(numChannels, range.getLength());
    if (!reader->read(source, numChannels, range.getStart(), static_cast<int>(range.getLength())))
    {
        lease.discard();
        readFailures.fetch_add(1, std::memory_order_relaxed);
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
