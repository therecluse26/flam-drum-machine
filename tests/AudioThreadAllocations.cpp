// AudioThreadAllocations.cpp — see AudioThreadAllocations.h.

#include "AudioThreadAllocations.h"

#include <atomic>
#include <cstddef>
#include <cstdlib>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define FLAM_COUNT_HEAP_CALLS 0
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#    define FLAM_COUNT_HEAP_CALLS 0
#  endif
#endif

#ifndef FLAM_COUNT_HEAP_CALLS
#  if defined(__linux__) && defined(__GLIBC__)
#    define FLAM_COUNT_HEAP_CALLS 1
#  else
#    define FLAM_COUNT_HEAP_CALLS 0
#  endif
#endif

namespace {
std::atomic<long long> heapCalls{0};
// initial-exec TLS: reading it from inside malloc must not itself allocate.
__attribute__((tls_model("initial-exec"))) thread_local bool counting = false;

inline void noteHeapCall() noexcept
{
    if (counting)
        heapCalls.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

#if FLAM_COUNT_HEAP_CALLS
extern "C" {
void* __libc_malloc(std::size_t);
void  __libc_free(void*);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);

void* malloc(std::size_t size)
{
    noteHeapCall();
    return __libc_malloc(size);
}

void free(void* ptr)
{
    if (ptr != nullptr)
        noteHeapCall();
    __libc_free(ptr);
}

void* calloc(std::size_t count, std::size_t size)
{
    noteHeapCall();
    return __libc_calloc(count, size);
}

void* realloc(void* ptr, std::size_t size)
{
    noteHeapCall();
    return __libc_realloc(ptr, size);
}
}
#endif

namespace flamtest {

bool allocationCountingAvailable() noexcept { return FLAM_COUNT_HEAP_CALLS != 0; }

long long audioThreadHeapCalls() noexcept { return heapCalls.load(std::memory_order_relaxed); }

AudioThreadScope::AudioThreadScope() noexcept  { counting = true; }
AudioThreadScope::~AudioThreadScope() noexcept { counting = false; }

} // namespace flamtest
