// The test binary's allocation probe (support/alloc_probe.hpp).

#include "support/alloc_probe.hpp"

#include <cstdlib>
#include <new>

// ---- an allocation probe -------------------------------------------------------------------------
//
// The engine's own counters (core/alloc_counters.cpp) are compiled only with
// -DAVGEN_ALLOC_COUNTERS=ON. Without them this TU supplies the same interposition -- malloc and free,
// exactly as libc++'s own operator new does -- so the checks run in the default build instead of
// only in a configuration nobody runs.
#ifdef AVGEN_ALLOC_COUNTERS
#include "core/phase_profiler.hpp"
namespace avgen::testsupport {
std::uint64_t threadAllocations() { return avgen::core::allocCounters().allocations; }
} // namespace avgen::testsupport
#else
namespace {
thread_local std::uint64_t tlsAllocations = 0;
} // namespace
namespace avgen::testsupport {
std::uint64_t threadAllocations() { return tlsAllocations; }
} // namespace avgen::testsupport
void* operator new(std::size_t size) {
    ++tlsAllocations;
    if (void* p = std::malloc(size == 0 ? 1 : size)) {
        return p;
    }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    ++tlsAllocations;
    return std::malloc(size == 0 ? 1 : size);
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept {
    return ::operator new(size, tag);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif
