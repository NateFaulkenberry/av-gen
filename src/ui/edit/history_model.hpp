#pragma once

// The History tab's model, ImGui-free (ADR-2406; plan Phase E, E-9). It turns the one undo history (the person's and the
// agents' edits share it) into the rows the tab draws: the future above, the present, the past below, and the start of
// the history last. Every row says who made it (You, or a task's label such as "Iteration 3"), whether it is the state
// the document is in now, and whether it is the state that was saved; hovering one shows what its transaction changed.
// Clicking a row is `EditSystem::jumpTo(row.depth)`, which undoes or redoes the steps in between (so a jump can never
// reach a state stepping could not, and the write gate refuses it while an agent works).
//
// The view (the tab in Edit's bottom dock) comes with the Edit workspace (E-2).

#include "ui/edit_history.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

struct HistoryRow {
    enum class Kind : std::uint8_t {
        Start,  // before everything the history still holds
        Past,   // applied
        Future, // undone, can be redone
    };
    Kind kind = Kind::Past;
    std::uint64_t state = 0;
    std::size_t depth = 0; // commands applied once the document is at this row: the argument of `jumpTo`
    std::string label;     // the edit in the person's words; "Start" for the start row
    std::string author;    // "You", or the task's label; empty on the start row
    bool current = false;  // the document is in this state now
    bool saved = false;    // this is the state that was saved
    bool byAgent = false;  // made by a task, not the person
    std::string affectedText; // the hover: what the transaction changed; empty when unknown
};

struct HistoryView {
    // Top to bottom: the furthest future first, then the newest past, down to the start of the history.
    std::vector<HistoryRow> rows;
    std::size_t current = 0; // the index in `rows` of the present
    [[nodiscard]] bool empty() const { return rows.size() <= 1; } // only the start row
};

// Builds the view. `saved` is `EditSystem::savedState()`. The start row's label is "Start of history" when entries were
// trimmed away and "Opened" otherwise.
[[nodiscard]] HistoryView buildHistoryView(const EditHistory& history, std::optional<std::uint64_t> saved);

// "3 values changed, 1 added; 2 nodes added; routes changed" from a (compacted) `affected` block; empty when it says
// nothing changed or is not an object. At most `maxNames` names are listed, the rest counted.
[[nodiscard]] std::string affectedSummary(const nlohmann::json& affected, std::size_t maxNames = 4);

// Whether a row can be jumped to: not the present, and the writer is free (`writeRefusal` empty). The reason otherwise.
struct JumpGate {
    bool allowed = false;
    std::string reason;
};
[[nodiscard]] JumpGate jumpGate(const HistoryRow& row, const std::string& writeRefusal);

} // namespace avgen::ui::edit
