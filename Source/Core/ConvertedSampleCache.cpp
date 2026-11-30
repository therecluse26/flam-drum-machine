// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "ConvertedSampleCache.h"
#include <algorithm>

namespace flam {

ConvertedSampleCache::ConvertedSampleCache(juce::SpinLock& lock) : consumerLock(lock) {}

ConvertedSampleCache::~ConvertedSampleCache() = default;

// ---- Consumer side ------------------------------------------------------------------------

const ConvertedSampleCache::Entry* ConvertedSampleCache::acquire(const SampleLayer& layer, double sourceRate,
                                                                 juce::int64 frames, int numChannels) noexcept
{
    // Hits are a sample for the policy: when the queue is full this one is dropped.
    int start1, size1, start2, size2;
    hitQueue.prepareToWrite(1, start1, size1, start2, size2);
    if (size1 > 0)
    {
        hitStorage[static_cast<size_t>(start1)] = { &layer, sourceRate, frames, numChannels, epoch };
        hitQueue.finishedWrite(1);
    }

    for (int i = 0; i < numPublished; ++i)
    {
        auto* entry = published[static_cast<size_t>(i)];
        if (entry->layer == &layer && entry->audio.getNumSamples() == frames
            && entry->audio.getNumChannels() >= numChannels)
        {
            // Relaxed: the maintenance side reads users only after unpublishing the entry
            // under the consumer lock, which orders this increment before that read.
            entry->users.fetch_add(1, std::memory_order_relaxed);
            statHits.fetch_add(1, std::memory_order_relaxed);
            return entry;
        }
    }
    return nullptr;
}

void ConvertedSampleCache::release(const Entry* entry) noexcept
{
    // Release: the voice's reads of the audio happen before the maintenance side frees it.
    if (entry != nullptr)
        const_cast<Entry*>(entry)->users.fetch_sub(1, std::memory_order_release);
}

// ---- Maintenance side ---------------------------------------------------------------------

void ConvertedSampleCache::maintain()
{
    const auto now = currentEpoch.load(std::memory_order_acquire);

    int start1, size1, start2, size2;
    hitQueue.prepareToRead(hitQueue.getNumReady(), start1, size1, start2, size2);
    auto apply = [this, now](const Hit& hit)
    {
        if (hit.epoch != now)
            return;   // recorded before a kit or rate change: the layer may be gone
        auto& c = candidates[hit.layer];
        ++c.hits;
        c.lastHit = ++hitClock;
        c.frames = hit.frames;
        c.numChannels = hit.numChannels;
        c.sourceRate = hit.sourceRate;
        ++hitsSinceAging;
    };
    for (int i = 0; i < size1; ++i)
        apply(hitStorage[static_cast<size_t>(start1 + i)]);
    for (int i = 0; i < size2; ++i)
        apply(hitStorage[static_cast<size_t>(start2 + i)]);
    hitQueue.finishedRead(size1 + size2);

    if (hitsSinceAging >= AGING_PERIOD)
    {
        hitsSinceAging = 0;
        for (auto it = candidates.begin(); it != candidates.end();)
        {
            it->second.hits >>= 1;
            if (it->second.hits == 0 && it->second.entry == nullptr)
                it = candidates.erase(it);
            else
                ++it;
        }
    }

    // Free evicted entries whose last voice has finished.
    std::vector<Entry*> done;
    for (const auto& entry : owned)
        if (entry->retired && entry->users.load(std::memory_order_acquire) == 0)
            done.push_back(entry.get());
    for (auto* entry : done)
        freeEntry(entry);

    updateCounts();
}

size_t ConvertedSampleCache::bytesFor(const Candidate& c) const noexcept
{
    return static_cast<size_t>(c.frames) * static_cast<size_t>(c.numChannels) * sizeof(float);
}

ConvertedSampleCache::Entry* ConvertedSampleCache::nextFill()
{
    if (filling != nullptr)
        return filling;

    const size_t maxEntryBytes = budget.load(std::memory_order_relaxed) / 4;
    const auto nowMs = juce::Time::getMillisecondCounter();

    const SampleLayer* chosenLayer = nullptr;
    Candidate* chosen = nullptr;
    for (auto& [layer, c] : candidates)
    {
        if (c.waiting)
        {
            if (static_cast<juce::int32>(nowMs - c.retryAtMs) < 0)
                continue;
            c.waiting = false;   // its file failed a while ago: try it again
        }
        if (c.entry != nullptr || c.hits < ADMIT_AFTER_HITS || c.frames <= 0 || c.numChannels <= 0)
            continue;
        const auto bytes = bytesFor(c);
        if (bytes == 0 || bytes > maxEntryBytes)
            continue;
        if (chosen == nullptr || c.hits > chosen->hits || (c.hits == chosen->hits && c.lastHit > chosen->lastHit))
        {
            chosen = &c;
            chosenLayer = layer;
        }
    }

    if (chosen == nullptr)
        return nullptr;

    const auto needed = bytesFor(*chosen);
    if (!evictFor(*chosen, needed))
        return nullptr;

    auto entry = std::make_unique<Entry>();
    entry->layer = chosenLayer;
    entry->sourceRate = chosen->sourceRate;
    entry->audio.setSize(chosen->numChannels, static_cast<int>(chosen->frames));
    entry->bytes = needed;
    entry->epoch = currentEpoch.load(std::memory_order_acquire);

    bytesOwned += needed;
    chosen->entry = entry.get();
    filling = entry.get();
    owned.push_back(std::move(entry));
    updateCounts();
    return filling;
}

bool ConvertedSampleCache::evictFor(const Candidate& candidate, size_t needed)
{
    const size_t cap = budget.load(std::memory_order_relaxed);
    auto fits = [&](size_t bytes, int entries) { return bytes + needed <= cap && entries < MAX_ENTRIES; };

    // Victims: fewest hits first, then least recently hit. The candidate must outrank each
    // one (more hits, or as many and hit more recently), or it waits. An evicted entry then
    // ranks below every entry left, so without a new hit it can't evict its way back in:
    // equally popular samples never take turns being converted.
    std::array<Entry*, MAX_ENTRIES> order{};
    std::copy_n(published.begin(), numPublished, order.begin());
    auto rank = [this](const Entry* e)
    {
        const auto& c = candidates[e->layer];
        return std::make_pair(c.hits, c.lastHit);
    };
    const auto candidateRank = std::make_pair(candidate.hits, candidate.lastHit);
    std::sort(order.begin(), order.begin() + numPublished,
              [&](const Entry* a, const Entry* b) { return rank(a) < rank(b); });

    std::array<Entry*, MAX_ENTRIES> victims{};
    int numVictims = 0;
    size_t bytesAfter = bytesOwned;   // counting every victim as freed
    int entriesAfter = numPublished;
    for (int i = 0; i < numPublished && !fits(bytesAfter, entriesAfter); ++i)
    {
        if (!(rank(order[static_cast<size_t>(i)]) < candidateRank))
            return false;
        victims[static_cast<size_t>(numVictims++)] = order[static_cast<size_t>(i)];
        bytesAfter -= order[static_cast<size_t>(i)]->bytes;
        --entriesAfter;
    }
    if (!fits(bytesAfter, entriesAfter))
        return false;   // retired entries still in use hold the space

    if (numVictims > 0)
    {
        // Never wait for the consumer lock: try again on a later pass.
        if (!consumerLock.tryEnter())
            return false;
        int kept = 0;
        for (int i = 0; i < numPublished; ++i)
        {
            auto* entry = published[static_cast<size_t>(i)];
            if (std::find(victims.begin(), victims.begin() + numVictims, entry) == victims.begin() + numVictims)
                published[static_cast<size_t>(kept++)] = entry;
        }
        for (int i = kept; i < numPublished; ++i)
            published[static_cast<size_t>(i)] = nullptr;
        numPublished = kept;
        consumerLock.exit();

        for (int i = 0; i < numVictims; ++i)
        {
            auto* victim = victims[static_cast<size_t>(i)];
            victim->retired = true;
            candidates[victim->layer].entry = nullptr;
            statEvictions.fetch_add(1, std::memory_order_relaxed);
            // Acquire: pairs with release() so the voice's reads are complete.
            if (victim->users.load(std::memory_order_acquire) == 0)
                freeEntry(victim);
        }
        updateCounts();
    }

    return fits(bytesOwned, numPublished);
}

bool ConvertedSampleCache::publish(Entry* entry)
{
    if (entry == nullptr || entry != filling)
        return true;

    if (!consumerLock.tryEnter())
        return false;
    // Filled for an earlier kit or rate (unpublishAll() ran since nextFill()): its layer
    // may be gone, and no voice may ever find it.
    const bool listed = entry->epoch == epoch && numPublished < MAX_ENTRIES;
    if (listed)
        published[static_cast<size_t>(numPublished++)] = entry;
    consumerLock.exit();

    if (listed)
    {
        filling = nullptr;
        statFills.fetch_add(1, std::memory_order_relaxed);
        updateCounts();
    }
    else
    {
        drop(entry);
    }
    return true;
}

void ConvertedSampleCache::abandon(Entry* entry)
{
    if (entry == nullptr)
        return;
    auto it = candidates.find(entry->layer);
    if (it != candidates.end())
    {
        it->second.waiting = true;
        it->second.retryAtMs = juce::Time::getMillisecondCounter() + RETRY_AFTER_MS;
    }
    statAbandoned.fetch_add(1, std::memory_order_relaxed);
    drop(entry);
}

void ConvertedSampleCache::drop(Entry* entry)
{
    auto it = candidates.find(entry->layer);
    if (it != candidates.end() && it->second.entry == entry)
        it->second.entry = nullptr;
    if (entry == filling)
        filling = nullptr;
    freeEntry(entry);
    updateCounts();
}

void ConvertedSampleCache::freeEntry(Entry* entry)
{
    auto it = std::find_if(owned.begin(), owned.end(),
                           [entry](const std::unique_ptr<Entry>& e) { return e.get() == entry; });
    if (it == owned.end())
        return;
    bytesOwned -= entry->bytes;
    owned.erase(it);
}

void ConvertedSampleCache::updateCounts() noexcept
{
    int retired = 0;
    for (const auto& entry : owned)
        if (entry->retired)
            ++retired;
    statBytes.store(bytesOwned, std::memory_order_relaxed);
    statEntries.store(numPublished, std::memory_order_relaxed);
    statRetired.store(retired, std::memory_order_relaxed);
}

// ---- Kit or rate change -------------------------------------------------------------------

void ConvertedSampleCache::unpublishAll() noexcept
{
    published.fill(nullptr);
    numPublished = 0;
    ++epoch;
    currentEpoch.store(epoch, std::memory_order_release);
    statEntries.store(0, std::memory_order_relaxed);
}

void ConvertedSampleCache::reset()
{
    // Nothing may stay listed once its entry is freed, whoever published it since the last
    // unpublishAll().
    {
        const juce::SpinLock::ScopedLockType lock(consumerLock);
        unpublishAll();
    }

    for (const auto& entry : owned)
        jassertquiet(entry->users.load(std::memory_order_acquire) == 0);

    candidates.clear();
    owned.clear();
    filling = nullptr;
    bytesOwned = 0;
    hitsSinceAging = 0;
    updateCounts();
}

ConvertedSampleCache::Stats ConvertedSampleCache::getStats() const noexcept
{
    Stats s;
    s.bytes = statBytes.load(std::memory_order_relaxed);
    s.budget = budget.load(std::memory_order_relaxed);
    s.entries = statEntries.load(std::memory_order_relaxed);
    s.retired = statRetired.load(std::memory_order_relaxed);
    s.hits = statHits.load(std::memory_order_relaxed);
    s.fills = statFills.load(std::memory_order_relaxed);
    s.evictions = statEvictions.load(std::memory_order_relaxed);
    s.abandoned = statAbandoned.load(std::memory_order_relaxed);
    return s;
}

} // namespace flam
