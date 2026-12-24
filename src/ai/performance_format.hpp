#pragma once

// A performance as an agent writes it (ADR-3282): data, never code. What a character does second by second, in words that mean
// the same on any two-legged body: poses with the second each is arrived at, hands put on parts of the body, feet that step,
// clips from the project's motions, and layers of breath and laughter.
//
// The text comes from a model that may have read anything, and it goes on into a Blender run. So every field is checked here, by
// a closed list: a key nobody knows is refused, a number is finite and inside its range, a name is a plain name, and lists have a
// most. What passes is rebuilt from the checked values, so nothing that was not looked at travels further.

#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// What the character can name in a performance.
struct PerformanceRules {
    std::set<std::string> motions;   // art/motions/<name>
    std::set<std::string> ownClips;  // the character's own clips, written "own:<name>"
    std::set<std::string> bones;     // for `loose`
};

struct CheckedPerformance {
    nlohmann::json value;               // rebuilt, or null when there are problems
    std::vector<std::string> problems;  // "poses[3].hands.L.on: 'nose' is not a place; one of ..."
    std::set<std::string> clips;        // the clips it uses, as written
};

inline constexpr double kPerformanceMaxSeconds = 60.0;
inline constexpr std::size_t kPerformanceMaxPoses = 120;
inline constexpr std::size_t kPerformanceMaxBytes = 256u << 10;

[[nodiscard]] CheckedPerformance checkPerformance(const nlohmann::json& given, const PerformanceRules& rules);

// The places a hand can be put, for the tool's schema and for checking a character's file.
[[nodiscard]] const std::vector<std::string>& performanceHandSpots();

// At most `most` bytes of a text, cut between characters: an answer goes out as JSON, which takes no half of one.
[[nodiscard]] std::string shortText(std::string_view text, std::size_t most);

} // namespace avgen::ai
