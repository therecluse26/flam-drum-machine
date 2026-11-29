// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_core/juce_core.h>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>

namespace flam {

struct SampleLayer;

/**
 * Disk side of hybrid streaming: a fixed pool of per-voice read-ahead rings and one
 * disk thread that keeps them filled.
 *
 * The first PRELOAD_MS of every sample lives in RAM (SampleLayer::preloadBuffer). When a
 * voice plays a longer sample it opens a stream on its own ring slot; the disk thread
 * reads the rest of the file into that ring a chunk at a time, ahead of the playhead and
 * never past the frames the voice still needs. The pool is allocated once per kit (on
 * the kit-load thread) and is never resized while a stream is open, so nothing on the
 * audio thread allocates, frees, locks or touches the disk.
 *
 * Threads and ownership, per slot:
 *  - Consumer: VoiceManager with voiceLock held (the audio thread, or the message thread
 *    for UI pad hits). It opens, limits and closes the stream and reads ring frames below
 *    the published write head. voiceLock serialises every consumer call, so each slot has
 *    exactly one consumer at a time.
 *  - Producer: the disk thread, the only writer of ring data and of the write head. It
 *    publishes the write head with a CAS tagged by the slot's stream generation, so data
 *    read for a stream that was closed or reopened mid-read is discarded.
 *  - Kit loader: replaces the pool under lockService(), with every stream closed.
 */
class SampleStreamingManager : private juce::Thread
{
public:
    static constexpr int PRELOAD_MS         = 100;    // RAM-resident head of every sample
    static constexpr int RING_FRAMES        = 16384;  // per-voice read-ahead (power of two)
    static constexpr int MAX_READ_FRAMES    = 4096;   // largest single disk read
    static constexpr int MIN_READ_FRAMES    = 1024;   // don't wake the disk for less (except a file's tail)
    static constexpr int MAX_CHANNELS       = 16;     // ring channels per voice (mic channels)
    static constexpr int NON_REALTIME_TIMEOUT_MS = 5000; // a non-realtime wait gives up after this

    /** One ring per slot; the slot count is fixed for the manager's lifetime. */
    explicit SampleStreamingManager(int numSlots);
    ~SampleStreamingManager() override;

    /** Starts the disk thread (idempotent). */
    void prepareToPlay(double sampleRate, int samplesPerBlock);
    void startDiskThread();
    void releaseResources();

    static int getPreloadSamples(double sampleRate);

    // ---- Pool (kit-load thread only, never the audio thread) -------------------------

    /** Ring storage for every slot: numSlots x numChannels x RING_FRAMES floats. */
    struct Pool
    {
        juce::HeapBlock<float> data;
        int numChannels{0};
        size_t bytes{0};
    };

    /** Allocates a pool for `numChannels` channels per slot (0 = no pool). Takes no lock. */
    std::unique_ptr<Pool> allocatePool(int numChannels) const;

    /** Keeps the disk thread between reads while it exists. See lockService(). */
    class [[nodiscard]] ServiceLock
    {
    public:
        explicit ServiceLock(SampleStreamingManager& manager);
        ~ServiceLock();
        ServiceLock(const ServiceLock&) = delete;
        ServiceLock& operator=(const ServiceLock&) = delete;

    private:
        SampleStreamingManager& owner;
    };

    /** Blocks until the disk thread is between reads and keeps it there while held. Hold it
     *  to retire memory the disk thread may be reading (an old kit, an old pool). While it
     *  is wanted or held, non-realtime waits give up at once: the waiter holds voiceLock,
     *  which the holder may need next. */
    ServiceLock lockService();

    /** Swaps `pool` with the live pool. Caller holds lockService() and voiceLock, and has
     *  closed every stream. The old pool comes back in `pool`; free it outside the locks.
     *  Call startDiskThread() afterwards (outside the locks). */
    void swapPool(std::unique_ptr<Pool>& pool) noexcept;

    /** Drops cached file readers. Caller holds lockService(). */
    void clearReaderCache();

    int getPoolChannels() const noexcept;
    size_t getPoolBytes() const noexcept;

    // ---- Consumer side (VoiceManager, voiceLock held) --------------------------------

    /** Starts streaming `layer`'s file into `slot`'s ring from startFrame up to endFrame
     *  (source frames). Returns false if there is no ring capacity for it. */
    bool openStream(int slot, const SampleLayer& layer, juce::int64 startFrame,
                    juce::int64 endFrame, int numChannels, double sourceFramesPerHostFrame) noexcept;

    /** Stops streaming into `slot`; any read in flight for it is discarded. */
    void closeStream(int slot) noexcept;

    /** Moves the end of what the disk thread fetches: lowered when a voice is choked,
     *  retriggered or stolen, so it reads only what the voice will still play. */
    void setStreamEnd(int slot, juce::int64 endFrame) noexcept;

    /** Publishes the lowest source frame the voice can still read. The disk thread
     *  refills the ring up to RING_FRAMES past it. */
    void setReadPosition(int slot, juce::int64 frame) noexcept;

    /** Frames below this are in the ring (or in the preload). */
    juce::int64 getAvailableEnd(int slot) const noexcept;

    /** Non-realtime only: blocks until frames below `frameEnd` are available, the stream
     *  fails, a ServiceLock is wanted, or NON_REALTIME_TIMEOUT_MS passes. Returns the
     *  available end. */
    juce::int64 waitForFrames(int slot, juce::int64 frameEnd);

    /** Ring storage for one channel; frame f lives at index ringIndex(f). */
    const float* getRingChannel(int slot, int channel) const noexcept;
    static constexpr int ringIndex(juce::int64 frame) noexcept
    {
        return static_cast<int>(frame & (RING_FRAMES - 1));
    }

    void reportUnderrun() noexcept { underruns.fetch_add(1, std::memory_order_relaxed); }
    /** Number of times a voice needed streamed frames that had not arrived yet. */
    uint64_t getUnderrunCount() const noexcept { return underruns.load(std::memory_order_relaxed); }

private:
    static_assert((RING_FRAMES & (RING_FRAMES - 1)) == 0, "RING_FRAMES must be a power of two");
    static_assert(MAX_READ_FRAMES <= RING_FRAMES / 2, "a read must leave room for the reader");

    // writeHead packs the slot's stream generation above the frame index, so a CAS from
    // the disk thread fails if the consumer closed or reopened the stream mid-read.
    static constexpr int FRAME_BITS = 40;
    static constexpr uint64_t FRAME_MASK = (uint64_t{1} << FRAME_BITS) - 1;
    static constexpr uint32_t GENERATION_MASK = (1u << (64 - FRAME_BITS)) - 1;
    static uint64_t pack(uint32_t generation, juce::int64 frame) noexcept
    {
        return (static_cast<uint64_t>(generation) << FRAME_BITS) | (static_cast<uint64_t>(frame) & FRAME_MASK);
    }
    static juce::int64 frameOf(uint64_t packed) noexcept { return static_cast<juce::int64>(packed & FRAME_MASK); }
    static uint32_t generationOf(uint64_t packed) noexcept { return static_cast<uint32_t>(packed >> FRAME_BITS); }

    struct Slot
    {
        std::atomic<bool> streaming{false};
        std::atomic<uint64_t> writeHead{0};        // producer-published: pack(generation, frame)
        std::atomic<juce::int64> readFloor{0};     // consumer-published
        std::atomic<juce::int64> endFrame{0};      // consumer-published
        std::atomic<const SampleLayer*> layer{nullptr};
        std::atomic<int> numChannels{0};
        std::atomic<float> framesPerHostFrame{1.0f};
        std::atomic<uint32_t> failedGeneration{GENERATION_MASK + 1u}; // never a real generation
        uint32_t generation{0};                    // consumer-owned (voiceLock)
    };

    void run() override;
    bool serviceOneSlot();   // disk thread, serviceMutex held
    float* ringChannel(int slot, int channel) const noexcept;

    /** Open reader for the file, reusing a cached one (LRU). Disk thread only. */
    juce::AudioFormatReader* getCachedReader(const juce::File& file);

    const int numSlots;
    std::unique_ptr<Slot[]> slots;

    std::unique_ptr<Pool> pool;               // swapped only under serviceMutex + voiceLock
    std::atomic<int> poolChannels{0};
    std::atomic<size_t> poolBytes{0};

    std::mutex serviceMutex;                  // held by the disk thread around each read
    juce::WaitableEvent dataReady;            // disk thread -> non-realtime waiters
    std::atomic<int> waitingConsumers{0};
    std::atomic<int> serviceLockRequests{0};  // ServiceLocks wanted or held
    std::atomic<uint64_t> underruns{0};

    juce::AudioFormatManager formatManager;

    // Bounded LRU cache of open readers, keyed by file path (MRU at the front). A drum kit
    // hammers the same files, so re-opening a WAV (open + header parse) per read would be
    // wasted work. Touched only by the disk thread, or under lockService().
    static constexpr int READER_CACHE_SIZE = 64;
    struct CachedReader
    {
        juce::String path;
        std::unique_ptr<juce::AudioFormatReader> reader;
    };
    std::list<CachedReader> readerCache;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SampleStreamingManager)
};

} // namespace flam
