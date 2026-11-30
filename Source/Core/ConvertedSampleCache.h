// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <vector>

namespace flam {

struct SampleLayer;

/**
 * Whole samples converted to the host rate, kept for the layers hit most often, so a
 * repeated kick or snare is neither re-read nor re-converted: its voice plays the entry
 * straight from RAM and opens no stream. Exists only for samples whose rate differs from
 * the host's.
 *
 * Budget: every byte the cache owns counts (published entries, the entry being filled,
 * and evicted entries a voice still plays), and never exceeds the budget. One entry may
 * take at most a quarter of it, so the cache holds short samples only.
 *
 * Policy: a layer becomes a candidate after ADMIT_AFTER_HITS hits. Making room evicts the
 * entries with the fewest hits (least recently hit first), and a candidate is admitted only
 * if it outranks each entry it would evict (more hits, or as many and hit more recently),
 * so a run of new samples can't flush the kick and equally popular samples don't take
 * turns. Hit counts halve every AGING_PERIOD hits, so the cache follows the groove.
 *
 * Threads. Consumer side (acquire/release): the consumer lock (VoiceManager's voiceLock)
 * is held, on the audio or message thread; it never allocates, frees or blocks.
 * Maintenance side (maintain/nextFill/publish/abandon): one disk worker at a time, under its
 * service mutex. It only ever tries the consumer lock, because the audio thread may hold it
 * while waiting for that worker, and it frees an evicted entry only once no voice plays it,
 * so a voice never reads freed or changing audio.
 *
 * The published table is written under the consumer lock, by the maintenance side or by
 * unpublishAll()/reset(); the maintenance side reads it without that lock. So unpublishAll()
 * and reset() require the maintenance side to be idle (the streamer's service lock held),
 * and a fill that began before the last unpublishAll() is never published.
 */
class ConvertedSampleCache
{
public:
    static constexpr size_t DEFAULT_BUDGET_BYTES = size_t{32} << 20;   // 32 MiB
    static constexpr int MAX_ENTRIES = 64;
    static constexpr int ADMIT_AFTER_HITS = 2;
    static constexpr int AGING_PERIOD = 512;
    static constexpr int HIT_QUEUE_SIZE = 1024;
    static constexpr juce::uint32 RETRY_AFTER_MS = 1000;   // a fill whose file failed tries again after this

    struct Entry
    {
        const SampleLayer* layer{nullptr};
        double sourceRate{0.0};
        juce::AudioBuffer<float> audio;   // the whole sample at the host rate; immutable once published
        juce::int64 filled{0};            // frames converted so far (maintenance side)
        std::atomic<int> users{0};        // voices playing it
        size_t bytes{0};
        uint32_t epoch{0};                // the kit/rate epoch it was filled for
        bool retired{false};              // evicted; freed when users reaches 0
    };

    struct Stats
    {
        size_t bytes{0};        // everything the cache owns
        size_t budget{0};
        int entries{0};         // published
        int retired{0};         // evicted, still played by a voice
        uint64_t hits{0};       // voices started from an entry
        uint64_t fills{0};      // entries converted and published
        uint64_t evictions{0};
        uint64_t abandoned{0};  // fills dropped because the file failed (retried later)
    };

    explicit ConvertedSampleCache(juce::SpinLock& consumerLock);
    ~ConvertedSampleCache();

    // ---- Consumer side: consumer lock held ------------------------------------------------

    /** Records a hit on `layer` (`frames` x `numChannels` at the host rate) and returns its
     *  converted audio if cached; the caller must release() it when the voice stops. */
    const Entry* acquire(const SampleLayer& layer, double sourceRate, juce::int64 frames,
                         int numChannels) noexcept;
    void release(const Entry* entry) noexcept;

    // ---- Maintenance side: one disk worker --------------------------------------------------

    /** Applies queued hits and frees evicted entries that no voice plays any more. */
    void maintain();

    /** The entry to convert next, allocated and unpublished, or nullptr. Evicts to make
     *  room for it. The same entry is returned until it is published or abandoned. */
    Entry* nextFill();

    /** Publishes a fully converted entry. False when the consumer lock was busy. An entry
     *  filled before the last unpublishAll() is dropped instead (its layer may be gone). */
    bool publish(Entry* entry);

    /** Drops the entry being filled because its file could not be opened or read; the
     *  layer is tried again after RETRY_AFTER_MS (a full file table, a busy network share). */
    void abandon(Entry* entry);

    // ---- Kit or rate change -----------------------------------------------------------------

    /** Consumer lock held, maintenance side idle (service lock held) and no voice playing:
     *  no entry can be acquired after this, an unfinished fill is never published, and
     *  hits recorded before it are ignored. Frees nothing. */
    void unpublishAll() noexcept;
    /** Maintenance side idle (service lock held), consumer lock NOT held, no voice playing:
     *  empties the published table (under the consumer lock) and frees every entry. */
    void reset();

    void setBudget(size_t bytes) noexcept { budget.store(bytes, std::memory_order_relaxed); }
    Stats getStats() const noexcept;

private:
    struct Hit
    {
        const SampleLayer* layer;
        double sourceRate;
        juce::int64 frames;
        int numChannels;
        uint32_t epoch;
    };

    struct Candidate
    {
        uint32_t hits{0};
        uint64_t lastHit{0};
        juce::int64 frames{0};
        int numChannels{0};
        double sourceRate{0.0};
        Entry* entry{nullptr};          // cached or filling
        bool waiting{false};            // its last fill failed: not before retryAtMs
        juce::uint32 retryAtMs{0};
    };

    size_t bytesFor(const Candidate& c) const noexcept;
    bool evictFor(const Candidate& candidate, size_t needed);
    void drop(Entry* entry);   // frees the entry being filled, without blaming the layer
    void freeEntry(Entry* entry);
    void updateCounts() noexcept;

    juce::SpinLock& consumerLock;

    // Consumer-visible table: written by the maintenance side under the consumer lock.
    std::array<Entry*, MAX_ENTRIES> published{};
    int numPublished{0};
    uint32_t epoch{0};                          // consumer lock
    std::atomic<uint32_t> currentEpoch{0};

    // Hits: consumers (one at a time, under the lock) -> maintenance side.
    juce::AbstractFifo hitQueue{HIT_QUEUE_SIZE};
    std::array<Hit, HIT_QUEUE_SIZE> hitStorage{};

    // Maintenance side only.
    std::unordered_map<const SampleLayer*, Candidate> candidates;
    std::vector<std::unique_ptr<Entry>> owned;
    Entry* filling{nullptr};
    uint64_t hitClock{0};
    int hitsSinceAging{0};
    size_t bytesOwned{0};

    std::atomic<size_t> budget{DEFAULT_BUDGET_BYTES};
    std::atomic<size_t> statBytes{0};
    std::atomic<int> statEntries{0}, statRetired{0};
    std::atomic<uint64_t> statHits{0}, statFills{0}, statEvictions{0}, statAbandoned{0};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ConvertedSampleCache)
};

} // namespace flam
