// AudioThreadAllocations.cpp — see AudioThreadAllocations.h.

#include "AudioThreadAllocations.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdlib>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define FLAM_SANITIZER_ALLOCATOR 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#    define FLAM_SANITIZER_ALLOCATOR 1
#  endif
#endif
#ifndef FLAM_SANITIZER_ALLOCATOR
#  define FLAM_SANITIZER_ALLOCATOR 0
#endif

// Sanitizers replace the allocator, so interposing it would bypass them; they offer
// hooks on allocations and frees instead (ASan: every form; TSan's runtime skips the
// allocation hook for aligned_alloc and posix_memalign, though their free is seen).
#if FLAM_SANITIZER_ALLOCATOR
#  if __has_include(<sanitizer/allocator_interface.h>)
#    include <sanitizer/allocator_interface.h>
#  else
// GCC doesn't install this header; its sanitizer runtimes export the call all the same.
extern "C" int __sanitizer_install_malloc_and_free_hooks(void (*)(const volatile void*, std::size_t),
                                                         void (*)(const volatile void*));
#  endif
#  define FLAM_COUNT_WITH_SANITIZER_HOOKS 1
#elif defined(__linux__) && defined(__GLIBC__)
#  define FLAM_COUNT_BY_INTERPOSING 1
#endif

namespace {
std::atomic<long long> heapCalls{0};
// initial-exec TLS: reading it from inside malloc must not itself allocate. Only the
// interposing and hook builds read it there, and both are GCC or Clang.
#if defined(__GNUC__) || defined(__clang__)
#  define FLAM_TLS_INITIAL_EXEC __attribute__((tls_model("initial-exec")))
#else
#  define FLAM_TLS_INITIAL_EXEC
#endif
FLAM_TLS_INITIAL_EXEC thread_local bool counting = false;

inline void noteHeapCall() noexcept
{
    if (counting)
        heapCalls.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

#if defined(FLAM_COUNT_BY_INTERPOSING)
// glibc: every allocation entry point, forwarded to glibc's own. operator new and delete
// (aligned or not) and the C++ library's containers all reach one of these.
extern "C" {
void* __libc_malloc(std::size_t);
void  __libc_free(void*);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void* __libc_valloc(std::size_t);
void* __libc_pvalloc(std::size_t);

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

void* memalign(std::size_t alignment, std::size_t size)
{
    noteHeapCall();
    return __libc_memalign(alignment, size);
}

void* aligned_alloc(std::size_t alignment, std::size_t size)
{
    noteHeapCall();
    return __libc_memalign(alignment, size);
}

int posix_memalign(void** result, std::size_t alignment, std::size_t size)
{
    noteHeapCall();
    if (alignment == 0 || alignment % sizeof(void*) != 0 || (alignment & (alignment - 1)) != 0)
        return EINVAL;
    void* ptr = __libc_memalign(alignment, size);
    if (ptr == nullptr)
        return ENOMEM;
    *result = ptr;
    return 0;
}

void* valloc(std::size_t size)
{
    noteHeapCall();
    return __libc_valloc(size);
}

void* pvalloc(std::size_t size)
{
    noteHeapCall();
    return __libc_pvalloc(size);
}
}

namespace {
constexpr bool countingInstalled = true;
}
#elif defined(FLAM_COUNT_WITH_SANITIZER_HOOKS)
namespace {
void onMalloc(const volatile void*, std::size_t) { noteHeapCall(); }
void onFree(const volatile void* ptr)
{
    if (ptr != nullptr)
        noteHeapCall();
}
const bool countingInstalled = __sanitizer_install_malloc_and_free_hooks(onMalloc, onFree) != 0;
}
#else
namespace {
constexpr bool countingInstalled = false;
}
#endif

namespace flamtest {

bool allocationCountingAvailable() noexcept { return countingInstalled; }

long long audioThreadHeapCalls() noexcept { return heapCalls.load(std::memory_order_relaxed); }

AudioThreadScope::AudioThreadScope() noexcept  { counting = true; }
AudioThreadScope::~AudioThreadScope() noexcept { counting = false; }

} // namespace flamtest
