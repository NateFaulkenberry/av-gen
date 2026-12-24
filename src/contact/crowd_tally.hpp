#pragma once

// What a crowd touches, counted (ADR-3231). Hundreds of people make thousands of footfalls a minute, and no one asks
// for one of them by name: a crowd's contacts are totals for each second -- how many footfalls, which plants, how
// much ground -- while everyone else's are records in the log.
//
// A crowd is a function of the second alone (crowd/crowd_world.hpp), so this runs a copy of it from the start and
// reads its people as it goes. It costs nothing until it is asked for.

#include "contact/crowd_feet.hpp"
#include "contact/statics.hpp"
#include "crowd/crowd_world.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace avgen::contact {

struct CrowdSecond {
    std::uint32_t footfalls = 0;
    std::vector<std::uint32_t> plants; // into the plant field, ascending
    std::vector<std::uint64_t> cells;  // squares of ground walked on, ascending
};

struct CrowdTotals {
    std::uint64_t footfalls = 0;
    std::vector<std::uint32_t> plants;
    float area = 0.0f; // square metres
};

struct CrowdTally {
    std::uint32_t people = 0;
    std::vector<CrowdSecond> seconds;
    std::vector<crowd::Footfall> feet; // each of them, when the crowd notes its feet
    // Whole seconds: the ones `from` and `to` fall in, and those between.
    [[nodiscard]] CrowdTotals between(double from, double to) const;
};

// `cancelled` is asked once a second of the piece; a tally that was stopped is empty.
[[nodiscard]] CrowdTally tallyCrowd(crowd::CrowdWorld crowd, std::vector<CrowdMember> members, const PlantField& plants,
                                    double seconds, const std::function<bool()>& cancelled = {});

} // namespace avgen::contact
