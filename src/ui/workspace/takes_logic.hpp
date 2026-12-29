#pragma once

// What the Takes list says (ADR-3335). No ImGui.

#include "take/take_reader.hpp"

#include <chrono>
#include <filesystem>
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

// The takes folder, read once a second and not once a frame.
class TakesShelf {
public:
    // `busyName` as above. `repair`: opening the list also finishes a take that a crash cut short.
    [[nodiscard]] TakesView view(const std::filesystem::path& folder, const std::string& busyName,
                                 std::chrono::steady_clock::time_point now, bool repair);
    void changed() { stale_ = true; } // a take was renamed or removed: read again at the next look

private:
    std::vector<take::TakeSummary> found_;
    std::filesystem::path folder_;
    std::string busy_;
    std::chrono::steady_clock::time_point read_{};
    bool repaired_ = false;
    bool stale_ = true;
};

} // namespace avgen::ui::workspace
