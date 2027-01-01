#include "ui/workspace/takes_list.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <array>
#include <cstdio>

namespace avgen::ui::workspace {

void TakesList::reset() {
    renaming_.clear();
    trashing_.clear();
    takeProblem_.clear();
    focusName_ = false;
}

void TakesList::draw(const TakesHost& host) { draw(host, host.takes ? host.takes() : TakesView{}); }

void TakesList::draw(const TakesHost& host, const TakesView& view) {
    if (view.rows.empty()) {
        kit::textRow(kNoTakes, {}, kit::Tone::Muted);
    }
    bool first = true;
    for (const TakeRow& row : view.rows) {
        if (renaming_ == row.name && !row.busy) {
            drawName(host, row);
            first = false;
            continue;
        }
        // The ids carry the take's name, not its row: a list that changes under a press cannot hand it to another take.
        const std::array<std::string, 4> ids{"###take.play." + row.name, "###take.render." + row.name,
                                             "###take.rename." + row.name, "###take.delete." + row.name};
        const session::Gate canPlay =
            row.canPlay ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It can't be played", {}};
        const session::Gate free =
            row.busy ? session::Gate{session::GateState::Disabled, "It is being recorded", {}} : session::Gate::ok();
        const std::array<kit::RowMark, 4> marks{{
            {.id = ids[0].c_str(), .glyph = kit::icon::kPlay, .tooltip = "Play", .gate = canPlay},
            {.id = ids[1].c_str(), .glyph = kit::icon::kRender, .tooltip = "Render...", .gate = canPlay},
            {.id = ids[2].c_str(), .glyph = kit::icon::kEdit, .tooltip = "Rename", .gate = free},
            {.id = ids[3].c_str(), .glyph = kit::icon::kTrash, .tooltip = "Delete", .gate = free},
        }};
        const std::string detail = row.status.empty()   ? row.length
                                   : row.length.empty() ? row.status
                                                        : fmt::format("{}, {}", row.status, row.length);
        const int pressed = kit::listRow(("take." + row.name).c_str(),
                                         {.name = row.name, .detail = detail, .first = first,
                                          .tone = row.warn ? kit::Tone::Warning : kit::Tone::Plain},
                                         marks);
        first = false;
        if (pressed == 0) {
            takeProblem_ = host.playTake ? host.playTake(row.name) : std::string();
        } else if (pressed == 1 && host.renderTake) {
            host.renderTake(row.name);
        } else if (pressed == 2) {
            renaming_ = row.name;
            std::snprintf(newName_.data(), newName_.size(), "%s", row.name.c_str());
            focusName_ = true;
            takeProblem_.clear();
        } else if (pressed == 3) {
            trashing_ = row.name;
            takeProblem_.clear();
        }
    }
    if (!takeProblem_.empty()) {
        kit::cardNote(kit::Tone::Warning, takeProblem_);
    }
    drawQuestion(host);
}

// The row of the take whose name is being typed.
void TakesList::drawName(const TakesHost& host, const TakeRow& row) {
    if (focusName_) {
        ImGui::SetKeyboardFocusHere();
        focusName_ = false;
    }
    ImGui::SetNextItemWidth(-1.0f);
    const bool enter = ImGui::InputText("###take.name", newName_.data(), newName_.size(),
                                        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    if (enter) {
        takeProblem_ = host.renameTake ? host.renameTake(row.name, newName_.data()) : std::string();
        if (takeProblem_.empty()) {
            renaming_.clear();
        } else {
            focusName_ = true;
        }
    } else if (ImGui::IsItemDeactivated()) { // Escape, or a click elsewhere
        renaming_.clear();
        takeProblem_.clear();
    }
}

void TakesList::drawQuestion(const TakesHost& host) {
    constexpr const char* kAsk = "Delete take###take.ask";
    if (!kit::beginDialog(nullptr, "", kAsk, !trashing_.empty(), 420.0f)) {
        return;
    }
    kit::beginDialogCard();
    kit::beginAnswer(kit::Answer::Asks, fmt::format("Move \"{}\" to the Trash?", trashing_));
    kit::endAnswer();
    kit::endDialogCard();
    const std::array<kit::DialogButton, 2> buttons{{
        {.label = "Cancel###take.trash.no", .role = kit::ButtonRole::Cancel},
        {.label = "Move to Trash###take.trash.yes", .role = kit::ButtonRole::Primary}, // the Trash gives it back
    }};
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 1) {
        takeProblem_ = host.trashTake ? host.trashTake(trashing_) : std::string();
    }
    if (pressed >= 0) {
        trashing_.clear();
    }
    kit::endDialog(nullptr, "", pressed >= 0);
}

} // namespace avgen::ui::workspace
