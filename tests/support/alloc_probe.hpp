#pragma once

// Heap allocations made by the calling thread, for "this path allocates nothing" checks. Defined in
// unit/alloc_probe.cpp, so only avgen_tests has it. It counts operator new (not a direct malloc).

#include <cstdint>

namespace avgen::testsupport {

[[nodiscard]] std::uint64_t threadAllocations();

} // namespace avgen::testsupport
