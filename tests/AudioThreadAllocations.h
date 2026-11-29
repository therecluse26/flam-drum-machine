// AudioThreadAllocations.h — counts heap calls made inside a scope, for tests that
// assert the audio path doesn't allocate or free.
//
// Interposes malloc/free/calloc/realloc (operator new and delete go through them) on
// glibc builds. Off under ASan/TSan/MSan, which interpose the allocator themselves;
// tests then skip the assertion.

#pragma once

namespace flamtest {

/** True when this build counts allocations. */
bool allocationCountingAvailable() noexcept;

/** Heap calls (allocations and frees) made by threads inside an AudioThreadScope. */
long long audioThreadHeapCalls() noexcept;

/** Marks the current thread as "audio" for its lifetime. */
struct AudioThreadScope
{
    AudioThreadScope() noexcept;
    ~AudioThreadScope() noexcept;
    AudioThreadScope(const AudioThreadScope&) = delete;
    AudioThreadScope& operator=(const AudioThreadScope&) = delete;
};

} // namespace flamtest
