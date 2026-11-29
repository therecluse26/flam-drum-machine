// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "SampleStreamingManager.h"
#include "../Formats/FlamKitLoader.h"
#include <limits>

namespace flam {

namespace {
constexpr int IDLE_WAIT_MS = 2;  // disk thread poll interval when no ring needs data
}

SampleStreamingManager::SampleStreamingManager(int slotCount)
    : juce::Thread("FlamDiskStreamer")
    , numSlots(juce::jmax(0, slotCount))
    , slots(std::make_unique<Slot[]>(static_cast<size_t>(juce::jmax(0, slotCount))))
{
    formatManager.registerBasicFormats();
}

SampleStreamingManager::~SampleStreamingManager()
{
    stopThread(2000);
}

void SampleStreamingManager::prepareToPlay(double, int)
{
    startDiskThread();
}

void SampleStreamingManager::startDiskThread()
{
    // The audio thread never wakes the disk thread (signalling takes a lock); it polls.
    if (!isThreadRunning())
        startThread(juce::Thread::Priority::high);
}

void SampleStreamingManager::releaseResources()
{
    // Streams are closed by VoiceManager; the thread and the pool stay for the next prepare.
}

int SampleStreamingManager::getPreloadSamples(double sr)
{
    return static_cast<int>((sr * PRELOAD_MS) / 1000.0);
}

// ---- Pool ---------------------------------------------------------------------------

std::unique_ptr<SampleStreamingManager::Pool> SampleStreamingManager::allocatePool(int numChannels) const
{
    auto newPool = std::make_unique<Pool>();
    newPool->numChannels = juce::jlimit(0, MAX_CHANNELS, numChannels);

    const size_t floats = static_cast<size_t>(numSlots) * static_cast<size_t>(newPool->numChannels)
                        * static_cast<size_t>(RING_FRAMES);
    if (floats > 0)
    {
        // Not zeroed: pages are first touched by the disk thread when it writes them, so a
        // slot that never streams costs address space only, and the audio thread only ever
        // reads frames the disk thread has already written.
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
    owner.serviceLockRequests.fetch_add(1, std::memory_order_acq_rel);
    owner.dataReady.signal();   // a non-realtime waiter rechecks now and gives up
    owner.serviceMutex.lock();
}

SampleStreamingManager::ServiceLock::~ServiceLock()
{
    owner.serviceMutex.unlock();
    owner.serviceLockRequests.fetch_sub(1, std::memory_order_acq_rel);
}

void SampleStreamingManager::swapPool(std::unique_ptr<Pool>& newPool) noexcept
{
    std::swap(pool, newPool);
    poolChannels.store(pool ? pool->numChannels : 0, std::memory_order_relaxed);
    poolBytes.store(pool ? pool->bytes : 0, std::memory_order_relaxed);
}

void SampleStreamingManager::clearReaderCache()
{
    readerCache.clear();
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

// ---- Consumer side ------------------------------------------------------------------

bool SampleStreamingManager::openStream(int slot, const SampleLayer& layer, juce::int64 startFrame,
                                        juce::int64 endFrame, int numChannels,
                                        double sourceFramesPerHostFrame) noexcept
{
    if (slot < 0 || slot >= numSlots || !pool || pool->numChannels <= 0
        || numChannels <= 0 || endFrame <= startFrame)
        return false;

    auto& s = slots[static_cast<size_t>(slot)];
    s.streaming.store(false, std::memory_order_release);
    s.generation = (s.generation + 1) & GENERATION_MASK;

    s.layer.store(&layer, std::memory_order_relaxed);
    s.numChannels.store(juce::jmin(numChannels, pool->numChannels), std::memory_order_relaxed);
    s.endFrame.store(endFrame, std::memory_order_relaxed);
    s.readFloor.store(startFrame, std::memory_order_relaxed);
    s.framesPerHostFrame.store(static_cast<float>(sourceFramesPerHostFrame), std::memory_order_relaxed);
    // Release: a disk thread that sees this generation sees every field above.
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

    // Release: the disk thread may overwrite older frames only after we've read them.
    slots[static_cast<size_t>(slot)].readFloor.store(frame, std::memory_order_release);
}

juce::int64 SampleStreamingManager::getAvailableEnd(int slot) const noexcept
{
    if (slot < 0 || slot >= numSlots)
        return 0;

    return frameOf(slots[static_cast<size_t>(slot)].writeHead.load(std::memory_order_acquire));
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
        notify();             // wake the disk thread from its idle poll
        dataReady.wait(2);
        available = getAvailableEnd(slot);
    }
    waitingConsumers.fetch_sub(1, std::memory_order_acq_rel);
    return available;
}

// ---- Disk thread --------------------------------------------------------------------

void SampleStreamingManager::run()
{
    while (!threadShouldExit())
    {
        bool didRead = false;
        {
            const std::lock_guard<std::mutex> service(serviceMutex);
            didRead = serviceOneSlot();
        }

        if (didRead)
        {
            if (waitingConsumers.load(std::memory_order_acquire) > 0)
                dataReady.signal();
        }
        else
        {
            wait(IDLE_WAIT_MS);
        }
    }
}

bool SampleStreamingManager::serviceOneSlot()
{
    if (!pool || pool->numChannels <= 0)
        return false;

    // Serve the ring closest to running dry: least buffered audio ahead of its reader,
    // measured in host time so voices at different playback rates compare fairly.
    int best = -1;
    double bestRunway = std::numeric_limits<double>::max();
    uint64_t bestHead = 0;
    juce::int64 bestStart = 0, bestCount = 0;

    for (int i = 0; i < numSlots; ++i)
    {
        auto& s = slots[static_cast<size_t>(i)];
        if (!s.streaming.load(std::memory_order_acquire))
            continue;

        const uint64_t head  = s.writeHead.load(std::memory_order_acquire);
        if (s.failedGeneration.load(std::memory_order_acquire) == generationOf(head))
            continue;

        const juce::int64 written = frameOf(head);
        const juce::int64 floor   = s.readFloor.load(std::memory_order_acquire);
        const juce::int64 end     = s.endFrame.load(std::memory_order_acquire);

        // Late data is never fetched: if the reader is already past the write head, the
        // missed frames were played as silence and the read resumes at the reader.
        const juce::int64 start = juce::jmax(written, floor);
        const juce::int64 limit = juce::jmin(end, floor + RING_FRAMES);
        const juce::int64 room  = limit - start;
        if (room <= 0 || (room < MIN_READ_FRAMES && limit < end))
            continue;

        const double runway = static_cast<double>(written - floor)
                            / juce::jmax(1.0e-3, static_cast<double>(s.framesPerHostFrame.load(std::memory_order_relaxed)));
        if (runway < bestRunway)
        {
            best = i;
            bestRunway = runway;
            bestHead = head;
            bestStart = start;
            bestCount = juce::jmin(room, static_cast<juce::int64>(MAX_READ_FRAMES));
        }
    }

    if (best < 0)
        return false;

    auto& s = slots[static_cast<size_t>(best)];
    const uint32_t generation = generationOf(bestHead);
    const auto* layer = s.layer.load(std::memory_order_acquire);
    const int numChannels = juce::jmin(s.numChannels.load(std::memory_order_relaxed), pool->numChannels);

    auto* reader = (layer != nullptr && numChannels > 0) ? getCachedReader(layer->sampleFile) : nullptr;
    if (reader == nullptr)
    {
        s.failedGeneration.store(generation, std::memory_order_release);  // stop retrying
        return true;
    }

    // One read per contiguous ring span (two when the range wraps).
    const int count = static_cast<int>(bestCount);
    const int first = ringIndex(bestStart);
    const int firstCount = juce::jmin(count, RING_FRAMES - first);

    float* dest[MAX_CHANNELS];
    for (int ch = 0; ch < numChannels; ++ch)
        dest[ch] = ringChannel(best, ch) + first;
    bool ok = reader->read(dest, numChannels, bestStart, firstCount);

    if (ok && firstCount < count)
    {
        for (int ch = 0; ch < numChannels; ++ch)
            dest[ch] = ringChannel(best, ch);
        ok = reader->read(dest, numChannels, bestStart + firstCount, count - firstCount);
    }

    if (!ok)
    {
        s.failedGeneration.store(generation, std::memory_order_release);
        return true;
    }

    // Publish. Fails (and the frames are discarded) if the stream was closed or reopened
    // while we read; a reopened stream's frames are rewritten before they are published.
    auto expected = bestHead;
    s.writeHead.compare_exchange_strong(expected, pack(generation, bestStart + count),
                                        std::memory_order_acq_rel, std::memory_order_relaxed);
    return true;
}

juce::AudioFormatReader* SampleStreamingManager::getCachedReader(const juce::File& file)
{
    const auto& path = file.getFullPathName();

    for (auto it = readerCache.begin(); it != readerCache.end(); ++it)
    {
        if (it->path == path)
        {
            // Hit — promote to most-recently-used (O(1) splice, keeps the pointer valid).
            readerCache.splice(readerCache.begin(), readerCache, it);
            return readerCache.front().reader.get();
        }
    }

    // Miss — open the file. Never cache a null reader.
    std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(file));
    if (!reader)
        return nullptr;

    readerCache.push_front({ path, std::move(reader) });

    // Evict the least-recently-used entry; its unique_ptr closes the file handle.
    if (static_cast<int>(readerCache.size()) > READER_CACHE_SIZE)
        readerCache.pop_back();

    return readerCache.front().reader.get();
}

} // namespace flam
