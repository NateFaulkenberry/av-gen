#pragma once

// A performance as an agent writes it (ADR-3282): data, never code. What a character does second by second, in words that mean
// the same on any two-legged body: poses with the second each is arrived at, hands put on parts of the body, feet that step,
// clips from the project's motions, and layers of breath and laughter.
//
// The text comes from a model that may have read anything, and it goes on into a Blender run. So every field is checked here, by
// a closed list: a key nobody knows is refused, a number is finite and inside its range, a name is a plain name, and lists have a
// most. What passes is rebuilt from the checked values, so nothing that was not looked at travels further.

#include <nlohmann/json.hpp>

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

// What the character can name in a performance.
struct PerformanceRules {
    std::set<std::string> motions;   // art/motions/<name>
    std::set<std::string> ownClips;  // the character's own clips, written "own:<name>"
    std::set<std::string> bones;     // for `loose`
    std::set<std::string> shapes;    // the face's, for `face`
    std::set<std::string> others;    // who else is on the stage, for `look`
    std::map<std::string, std::map<std::string, std::pair<double, double>>> meets; // "L" and "R": the meetings that hand is in, from and to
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

// What several characters share (ADR-3285): where each stands, and when and where their hands meet, each other or a thing (ADR-3287).
// `cast`: their names.
struct CheckedStage {
    nlohmann::json place = nlohmann::json::object(); // by character: at [x, z], heading, scale
    nlohmann::json meets = nlohmann::json::object();
    nlohmann::json things = nlohmann::json::object(); // boxes, by name: at [x, z], size [wide, high, deep], up, heading
    std::vector<std::string> problems;
};
[[nodiscard]] CheckedStage checkStage(const nlohmann::json& place, const nlohmann::json& meets, const nlohmann::json& things,
                                      const std::set<std::string>& cast, double seconds);

// The places a hand can be put, for the tool's schema and for checking a character's file.
[[nodiscard]] const std::vector<std::string>& performanceHandSpots();

// At most `most` bytes of a text, cut between characters: an answer goes out as JSON, which takes no half of one.
[[nodiscard]] std::string shortText(std::string_view text, std::size_t most);

} // namespace avgen::ai
