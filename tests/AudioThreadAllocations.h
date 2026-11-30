// AudioThreadAllocations.h — counts heap calls made inside a scope, for tests that
// assert the audio path doesn't allocate or free.
//
// glibc builds interpose every allocation entry point (malloc, free, calloc, realloc,
// memalign, aligned_alloc, posix_memalign, valloc, pvalloc; operator new and delete, plain
// and aligned, go through them). Sanitizer builds, whose allocator must not be bypassed,
// count through the sanitizer's malloc/free hooks instead (under TSan an aligned_alloc or
// posix_memalign is seen only when freed). Elsewhere counting is off and tests skip the
// assertion.

#pragma once

namespace flamtest {

/** True when this build counts allocations. */
bool allocationCountingAvailable() noexcept;

/** Where counting must work: Linux (glibc interposing, or a sanitizer's hooks). Elsewhere the
    allocation tests skip, and this constant makes a silently lost counter on Linux a failure. */
#if defined(__linux__)
inline constexpr bool allocationCountingExpected = true;
#else
inline constexpr bool allocationCountingExpected = false;
#endif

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
