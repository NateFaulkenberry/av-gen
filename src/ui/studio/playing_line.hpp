#pragma once

// The status bar's line about playing while the assistant works (ADR-3342). ImGui-free.

#include <cstddef>
#include <fmt/format.h>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct PlayingFacts {
    bool apart = false;              // an agent works: what is played now is kept apart from the project
    bool played = false;             // ... and a knob, a key or an OSC position was, since it began
    std::size_t heldBack = 0;        // scene and transport presses not performed
    std::size_t kept = 0;            // the last time: parameters that took the knob's position
    std::vector<std::string> theirs; // the last time: names whose written value stayed
};

// "" when there is nothing to say.
[[nodiscard]] inline std::string playingLine(const PlayingFacts& f) {
    if (f.apart) {
        if (!f.played && f.heldBack == 0) {
            return {}; // nobody is playing: connected devices alone are nothing to report
        }
        // Not the word "saved": beside the save state it read as a saving fault.
        std::string line = "Keys and knobs don't change the project while the assistant works";
        if (f.heldBack > 0) {
            line += fmt::format(" ({} scene or transport {} ignored)", f.heldBack, f.heldBack == 1 ? "press" : "presses");
        }
        return line;
    }
    std::string line;
    if (f.kept > 0) {
        line = fmt::format("Kept {} knob {}", f.kept, f.kept == 1 ? "position" : "positions");
    }
    if (!f.theirs.empty()) {
        constexpr std::size_t kNamed = 3;
        std::string names;
        for (std::size_t i = 0; i < f.theirs.size() && i < kNamed; ++i) {
            names += (i == 0 ? "" : ", ") + f.theirs[i];
        }
        if (f.theirs.size() > kNamed) {
            names += fmt::format(" and {} more", f.theirs.size() - kNamed);
        }
        line += line.empty() ? std::string("The assistant's value stayed for ") : std::string("; the assistant's value stayed for ");
        line += names;
    }
    return line;
}

} // namespace avgen::ui::studio
