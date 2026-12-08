#pragma once

// The set list as Perform and Show setup draw it (ADR-2425; plan piece F-6). ImGui-free.
//
// One pure function turns the performer's list (app::SetList), the warm ledger and the open project into rows: a name,
// a status line ("cold: the first cue may hitch...", "file not found"), a tone, and whether it is the one playing. The
// drawing code has nothing to decide.

#include "app/set_list.hpp"
#include "ui/studio/perform_monitor.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct SetListRow {
    int index = 0;       // into the list (shown 1-based)
    std::string name;
    std::string status;  // "", the cold warning, "file not found"
    Tone tone = Tone::Normal;
    bool current = false;
    bool canCue = true;  // false for a missing file, or the entry already playing
};

struct SetListView {
    std::vector<SetListRow> rows;
    std::string empty;   // what to say with no entries
    bool canPrev = false;
    bool canNext = false;
};

inline constexpr const char* kSetListEmpty = "No projects in the set list. Add them in Show setup before you go live.";

[[nodiscard]] SetListView buildSetListView(const app::SetList& list, const app::WarmLedger& ledger, std::int64_t exeStamp,
                                           const std::filesystem::path& openProject);

} // namespace avgen::ui::studio
