// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include "ConvertedSampleCache.h"
#include "SampleRateConverter.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_core/juce_core.h>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <vector>

namespace flam {

struct SampleLayer;

/**
 * Disk side of hybrid streaming: a fixed pool of per-voice read-ahead rings, the disk
 * workers that keep them filled, and the converted-sample cache.
 *
 * The first PRELOAD_MS of every sample lives in RAM (SampleLayer::preloadBuffer), already
 * at the host rate. When a voice plays a longer sample it opens a stream on its own ring
 * slot; a disk worker reads the rest of the file a chunk at a time, converts it to the
 * host rate when the file's rate differs, and writes host-rate frames into that ring,
 * ahead of the playhead and never past the frames the voice still needs. So the audio
 * thread only ever copies with gain. The pool is allocated once per kit (on the kit-load
 * thread) and is never resized while a stream is open, so nothing on the audio thread
 * allocates, frees, locks or touches the disk.
 *
 * Conversion: tails use the realtime tier during live playback and the best tier when
 * rendering non-realtime (see setTailQuality). Preloads are always the best tier, so a
 * realtime tail crossfades from best to realtime over its first SEAM_FRAMES; a best tail
 * continues the preload exactly. Every converted frame is computed from the source alone,
 * so the seam has no gap, overlap or delay.
 *
 * Threads and ownership, per slot:
 *  - Consumer: VoiceManager with voiceLock held (the audio thread, or the message thread
 *    for UI pad hits). It opens, limits and closes the stream and reads ring frames below
 *    the published write head. voiceLock serialises every consumer call, so each slot has
 *    exactly one consumer at a time.
 *  - Producer: whichever disk worker has claimed the slot; one at a time, so it is the
 *    only writer of the slot's ring data and write head. It publishes the write head with
 *    a CAS tagged by the slot's stream generation, so data read for a stream that was
 *    closed or reopened mid-read is discarded.
 *  - Kit loader: replaces the pool and the converters under lockService(), with every
 *    stream closed.
 */
class SampleStreamingManager
{
public:
    static constexpr int PRELOAD_MS         = 100;    // RAM-resident head of every sample
    static constexpr int RING_FRAMES        = 16384;  // per-voice read-ahead (power of two), host frames
    static constexpr int MAX_READ_FRAMES    = 4096;   // largest single ring write
    static constexpr int MIN_READ_FRAMES    = 1024;   // don't wake the disk for less (except a file's tail)
    static constexpr int MAX_CHANNELS       = 16;     // ring channels per voice (mic channels)
    // A non-realtime block gives up waiting for the disk after this, shared by all its
    // voices: far longer than any read from a slow disk or a network share takes, so a
    // bounce is complete unless the storage has stopped answering. Each give-up is
    // counted (getWaitTimeoutCount) and that stream is not waited for again.
    static constexpr int NON_REALTIME_TIMEOUT_MS = 60000;
    // A file that fails to open or read is retried with backoff (20 ms doubling to 1 s);
    // a non-realtime wait gives up on the stream after this many failures in a row.
    static constexpr int NON_REALTIME_GIVE_UP_FAILURES = 8;
    // Sample files open at once, per instance, shared by the disk workers. A worker holds
    // one at a time, so the rest only save re-opening (open + header parse, tens of
    // microseconds, against a few hundred for a 4096-frame multichannel read). 32 keeps a
    // groove's ringing files open while three instances stay well inside macOS's default
    // soft limit of 256 descriptors per process.
    static constexpr int MAX_OPEN_FILES = 32;
    // A 13-channel voice converting 44.1 -> 48 kHz costs about 1.3% of a core (Release,
    // Ryzen 7840HS), so one worker saturates near 75 such voices and the default polyphony
    // (64, plus 8 fading) needs two. Two carried the 128-voice maximum at 83% of two cores
    // without underruns; matched rates cost 0.12% per voice.
    static constexpr int DEFAULT_DISK_WORKERS = 2;
    static constexpr int SEAM_FRAMES        = 1024;   // best -> realtime crossfade at a realtime tail's start
    static constexpr int CACHE_FILL_FRAMES  = 4096;   // cache conversion step between stream services

    /** Which converter tails use. automatic: best when rendering non-realtime, realtime
     *  otherwise. */
    enum class TailQuality { automatic, realtime, best };

    /** One ring per slot; the slot count is fixed for the manager's lifetime. The consumer
     *  lock is the cache's (VoiceManager's voiceLock); workers only ever try it. */
    SampleStreamingManager(int numSlots, juce::SpinLock& consumerLock,
                           int numDiskWorkers = DEFAULT_DISK_WORKERS);
    ~SampleStreamingManager();

    /** Records the host rate and starts the disk workers (idempotent). */
    void prepareToPlay(double sampleRate, int samplesPerBlock);
    void startDiskWorkers();
    void releaseResources();

    static int getPreloadSamples(double sampleRate);

    // ---- Kit-load thread only, never the audio thread ---------------------------------

    /** Ring storage for every slot: numSlots x numChannels x RING_FRAMES floats. */
    struct Pool
    {
        juce::HeapBlock<float> data;
        int numChannels{0};
        size_t bytes{0};
    };

    /** Allocates a pool for `numChannels` channels per slot (0 = no pool). Takes no lock. */
    std::unique_ptr<Pool> allocatePool(int numChannels) const;

    /** Keeps every disk worker between reads while it exists. See lockService(). */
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

    /** Blocks until every disk worker is between reads and keeps them there while held.
     *  Hold it to retire memory a worker may be reading (an old kit, pool, converters or
     *  cache entries). While it is wanted or held, non-realtime waits give up at once: the
     *  waiter holds voiceLock, which the holder may need next. */
    ServiceLock lockService();

    /** Swap the live pool / converters. Caller holds lockService() and voiceLock, and has
     *  closed every stream. The old one comes back in the argument; free it outside the
     *  locks. Call startDiskWorkers() afterwards (outside the locks). */
    void swapPool(std::unique_ptr<Pool>& pool) noexcept;
    void swapConverters(std::unique_ptr<const ConverterBank>& converters) noexcept;

    /** Closes every open sample file. Caller holds lockService(). */
    void clearReaderCache();
    /** Sample files the disk workers have open (at most MAX_OPEN_FILES). */
    int getNumOpenFiles() const noexcept;

    /** Whole converted samples; see ConvertedSampleCache for which side may call what. */
    ConvertedSampleCache& getCache() noexcept { return cache; }

    int getPoolChannels() const noexcept;
    size_t getPoolBytes() const noexcept;

    // ---- Any thread -------------------------------------------------------------------

    /** Rendering non-realtime: the automatic tail quality becomes best. Real-time safe. */
    void setNonRealtime(bool shouldBeNonRealtime) noexcept { nonRealtime.store(shouldBeNonRealtime); }
    void setTailQuality(TailQuality quality) noexcept { tailQuality.store(quality); }
    ConversionQuality getTailQuality() const noexcept;

    int getNumDiskWorkers() const noexcept { return static_cast<int>(workers.size()); }

    /** Source rates the installed converters cover (0: every file is at the host rate, so
     *  nothing is ever converted). */
    int getNumConverters() const noexcept { return numConverters.load(std::memory_order_relaxed); }

    /** Source frames the workers have read from disk (streams and cache fills). */
    uint64_t getSourceFramesRead() const noexcept { return sourceFramesRead.load(std::memory_order_relaxed); }

    /** CPU time the disk workers have used, in seconds (0 where unsupported). */
    double getWorkerCpuSeconds() const noexcept;

    /** Non-realtime disk waits that gave up at their block's deadline (data played as
     *  silence). 0 unless the storage stalled for NON_REALTIME_TIMEOUT_MS. */
    uint64_t getWaitTimeoutCount() const noexcept { return waitTimeouts.load(std::memory_order_relaxed); }
    int getNonRealtimeTimeoutMs() const noexcept { return nonRealtimeTimeoutMs.load(std::memory_order_relaxed); }
    /** Test hook: the non-realtime block deadline. */
    void setNonRealtimeTimeoutMs(int ms) noexcept { nonRealtimeTimeoutMs.store(juce::jmax(0, ms), std::memory_order_relaxed); }

    /** Test hook: paused workers start no read or cache fill; pausing returns once a pass
     *  under way has finished. Unlike lockService(), non-realtime waits keep waiting. */
    void setWorkersPaused(bool paused);

    /** Sample-file opens or reads that failed on the disk workers (each is retried: a
     *  stream after a backoff, a cache fill after RETRY_AFTER_MS). */
    uint64_t getReadFailureCount() const noexcept { return readFailures.load(std::memory_order_relaxed); }

    /** Times the disk workers have woken, busy or idle (diagnostics: an idle engine should
     *  barely wake them). */
    uint64_t getWorkerPassCount() const noexcept { return workerPasses.load(std::memory_order_relaxed); }

    /** A non-realtime render is inside waitForFrames, holding voiceLock. */
    bool hasWaitingConsumers() const noexcept { return waitingConsumers.load(std::memory_order_acquire) > 0; }

    // ---- Consumer side (VoiceManager, voiceLock held) --------------------------------

    /** Starts streaming `layer` into `slot`'s ring from startFrame up to endFrame, in
     *  host-rate frames; the disk workers convert when the layer's rate differs from the
     *  host's, with the tail tier in effect now for the whole stream (a realtime /
     *  non-realtime switch mid-tail would otherwise change filters without a crossfade).
     *  Returns false if there is no ring capacity or converter for it. */
    bool openStream(int slot, const SampleLayer& layer, juce::int64 startFrame,
                    juce::int64 endFrame, int numChannels) noexcept;

    /** Stops streaming into `slot`; any read in flight for it is discarded. */
    void closeStream(int slot) noexcept;

    /** Moves the end of what the disk fetches: lowered when a voice is choked,
     *  retriggered or stolen, so it reads only what the voice will still play. */
    void setStreamEnd(int slot, juce::int64 endFrame) noexcept;

    /** Publishes the lowest frame the voice can still read. The workers refill the ring
     *  up to RING_FRAMES past it. */
    void setReadPosition(int slot, juce::int64 frame) noexcept;

    /** Frames below this are in the ring (or in the preload). */
    juce::int64 getAvailableEnd(int slot) const noexcept;

    /** Non-realtime only: blocks until frames below `frameEnd` are available, the stream's
     *  file has failed NON_REALTIME_GIVE_UP_FAILURES times in a row, a ServiceLock is
     *  wanted, or the millisecond counter reaches `deadlineMs` (then the stream is not
     *  waited for again). Returns the available end. */
    juce::int64 waitForFrames(int slot, juce::int64 frameEnd, juce::uint32 deadlineMs);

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
    // a worker fails if the consumer closed or reopened the stream mid-read.
    static constexpr int FRAME_BITS = 40;
    static constexpr uint64_t FRAME_MASK = (uint64_t{1} << FRAME_BITS) - 1;
    static constexpr uint32_t GENERATION_MASK = (1u << (64 - FRAME_BITS)) - 1;
    static uint64_t pack(uint32_t generation, juce::int64 frame) noexcept
    {
        return (static_cast<uint64_t>(generation) << FRAME_BITS) | (static_cast<uint64_t>(frame) & FRAME_MASK);
    }
    static juce::int64 frameOf(uint64_t packed) noexcept { return static_cast<juce::int64>(packed & FRAME_MASK); }
    static uint32_t generationOf(uint64_t packed) noexcept { return static_cast<uint32_t>(packed >> FRAME_BITS); }

    // A slot's failure word packs the stream generation it belongs to, the failures in a
    // row (0: none) and the millisecond counter value from which a worker may retry.
    static uint64_t packFailure(uint32_t generation, uint32_t count, juce::uint32 retryAtMs) noexcept
    {
        return (static_cast<uint64_t>(generation & GENERATION_MASK) << FRAME_BITS)
             | (static_cast<uint64_t>(juce::jmin(count, 255u)) << 32) | retryAtMs;
    }
    static uint32_t failureGeneration(uint64_t f) noexcept { return static_cast<uint32_t>(f >> FRAME_BITS); }
    static uint32_t failureCount(uint64_t f) noexcept { return static_cast<uint32_t>(f >> 32) & 0xFFu; }
    static juce::uint32 failureRetryAt(uint64_t f) noexcept { return static_cast<juce::uint32>(f); }

    struct Slot
    {
        std::atomic<bool> streaming{false};
        std::atomic<bool> claimed{false};          // a worker is servicing it
        std::atomic<uint64_t> writeHead{0};        // producer-published: pack(generation, frame)
        std::atomic<juce::int64> readFloor{0};     // consumer-published
        std::atomic<juce::int64> endFrame{0};      // consumer-published
        std::atomic<juce::int64> seamStart{0};     // first streamed frame (the preload's end)
        std::atomic<const SampleLayer*> layer{nullptr};
        std::atomic<const RateConverters*> converters{nullptr};   // null: file is at the host rate
        std::atomic<int> numChannels{0};
        std::atomic<bool> bestTail{false};         // the tier latched at openStream
        std::atomic<uint64_t> failure{0};          // claimant-written; see packFailure
        uint32_t generation{0};                    // consumer-owned (voiceLock)
        uint32_t abandonedGeneration{GENERATION_MASK + 1u};   // consumer-owned: a wait timed out
    };

    class Worker;
    friend class Worker;
    class ReaderPool;

    void workerLoop(Worker& worker);
    bool serviceOneSlot(Worker& worker, bool& sawStream);   // worker's service mutex held
    bool serviceCache(Worker& worker);         // worker 0 only, service mutex held
    bool readConverted(Worker& worker, juce::AudioFormatReader& reader, const RateConverters& converters,
                       bool bestTail, int slot, int numChannels, juce::int64 start, int count,
                       juce::int64 seamStart);
    float* ringChannel(int slot, int channel) const noexcept;
    void notifyWorkers();
    int idleWaitMs(bool streamsOpen, int idlePasses) const noexcept;

    const int numSlots;
    std::unique_ptr<Slot[]> slots;

    std::unique_ptr<Pool> pool;                              // swapped only under the service lock + voiceLock
    std::unique_ptr<const ConverterBank> converterBank;     // likewise
    std::atomic<int> poolChannels{0};
    std::atomic<int> numConverters{0};
    std::atomic<size_t> poolBytes{0};
    std::atomic<double> hostRate{0.0};

    std::atomic<bool> nonRealtime{false};
    std::atomic<TailQuality> tailQuality{TailQuality::automatic};

    juce::WaitableEvent dataReady;            // workers -> non-realtime waiters
    std::atomic<int> waitingConsumers{0};
    std::atomic<int> serviceLockRequests{0};  // ServiceLocks wanted or held
    std::atomic<bool> workersPaused{false};   // test hook
    std::atomic<int> nonRealtimeTimeoutMs{NON_REALTIME_TIMEOUT_MS};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> waitTimeouts{0};
    std::atomic<uint64_t> workerPasses{0};
    std::atomic<uint64_t> readFailures{0};
    std::atomic<uint64_t> sourceFramesRead{0};

    float seamWeights[SEAM_FRAMES];           // realtime tier's share across the seam, 0 -> 1

    ConvertedSampleCache cache;
    std::unique_ptr<ReaderPool> readers;      // the workers' open files

    // Declared last: destroyed (threads stopped) before anything they use.
    std::vector<std::unique_ptr<Worker>> workers;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SampleStreamingManager)
};

} // namespace flam
