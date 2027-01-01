#pragma once

// What a picture lacks when the frames before it were not played (ADR-3448), in the words a person reads. The render job
// fills in what the scene has at that instant; the words go into the render's record. Pure.

#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

struct UnplayedHistory {
    bool frames = false;                // an effect that draws with earlier frames (echo, mosh, feedback, slit)
    std::vector<std::string> particles; // the names of the systems with particles alive
    bool motionBlur = false;
};

// "valley_mist" -> "mist"; "particles" when the name says nothing a person would know it by.
[[nodiscard]] std::string particleWord(std::string_view systemName);

// Each thing once, in the order above: "frame effects", "mist", "particles", "motion blur". Clouds are never missing:
// they settle by themselves (ADR-3441).
[[nodiscard]] std::vector<std::string> missingFrom(const UnplayedHistory& history);

} // namespace avgen::app
