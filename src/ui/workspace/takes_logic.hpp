#pragma once

// What the Takes list in Show setup says (ADR-3335). No ImGui.

#include "take/take_reader.hpp"

#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct TakeRow {
    std::string name;
    std::string length; // "4:12"
    std::string status; // "", "Recording", "Recovered", "Unfinished", "No sound"
    bool warn = false;
    bool busy = false;  // being recorded: neither renamed nor deleted
    bool canPlay = false;
};

struct TakesView {
    std::vector<TakeRow> rows; // newest name last, as the folder sorts
};

inline constexpr const char* kNoTakes = "No takes yet.";

// `busyName` is the take being recorded now, or empty.
[[nodiscard]] TakesView takesView(const std::vector<take::TakeSummary>& takes, const std::string& busyName);

} // namespace avgen::ui::workspace
