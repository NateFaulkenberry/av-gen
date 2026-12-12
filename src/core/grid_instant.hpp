#pragma once

#include <cstdint>

namespace avgen {

// Instant k of a grid at `fps` that starts at 0, spelled as the film's clock spells it (`frameInstant(0, fps, k)` in
// core/time.hpp): k / fps, one division. A replay's instants are spelled with this so they are the clock's doubles and
// not k * (1 / fps), which is one ulp away for about 42% of frames at 30000/1001 (ADR-2531).
[[nodiscard]] inline double gridInstant(std::uint64_t k, double fps) { return static_cast<double>(k) / fps; }

} // namespace avgen
