#include "ui/workspace/takes_list.hpp"

#include "ui/theme.hpp"

#include <imgui.h>

#include <cstdio>

namespace avgen::ui::workspace {

void TakesList::reset() {
    renaming_.clear();
    trashing_.clear();
    takeProblem_.clear();
    focusName_ = false;
}

void TakesList::draw(const TakesHost& host) {
    const TakesView view = host.takes ? host.takes() : TakesView{};
    if (view.rows.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
        ImGui::TextUnformatted(kNoTakes);
        ImGui::PopStyleColor();
    }
    // The ids carry the take's name, not its row: a list that changes under a press cannot hand it to another take.
    for (const TakeRow& row : view.rows) {
        ImGui::AlignTextToFramePadding();
        if (renaming_ == row.name && !row.busy) {
            if (focusName_) {
                ImGui::SetKeyboardFocusHere();
                focusName_ = false;
            }
            ImGui::SetNextItemWidth(244.0f);
            const bool enter = ImGui::InputText("###take.name", newName_.data(), newName_.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue |
                                                    ImGuiInputTextFlags_AutoSelectAll);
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
        } else {
            ImGui::TextUnformatted(row.name.c_str());
        }
        ImGui::SameLine(260.0f);
        ImGui::TextUnformatted(row.length.c_str());
        ImGui::SameLine(340.0f);
        ImGui::BeginDisabled(!row.canPlay);
        if (ImGui::Button(("Play###take.play." + row.name).c_str())) {
            takeProblem_ = host.playTake ? host.playTake(row.name) : std::string();
        }
        ImGui::SameLine();
        if (ImGui::Button(("Render...###take.render." + row.name).c_str()) && host.renderTake) {
            host.renderTake(row.name);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(row.busy);
        if (ImGui::Button(("Rename###take.rename." + row.name).c_str())) {
            renaming_ = row.name;
            std::snprintf(newName_.data(), newName_.size(), "%s", row.name.c_str());
            focusName_ = true;
            takeProblem_.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button(("Delete###take.delete." + row.name).c_str())) {
            trashing_ = row.name;
            takeProblem_.clear();
        }
        ImGui::EndDisabled();
        if (!row.status.empty()) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, row.warn ? palette().warning : palette().textMuted);
            ImGui::TextUnformatted(row.status.c_str());
            ImGui::PopStyleColor();
        }
    }
    if (!takeProblem_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted(takeProblem_.c_str());
        ImGui::PopStyleColor();
    }

    constexpr const char* kAsk = "Delete take###take.ask";
    if (!trashing_.empty() && !ImGui::IsPopupOpen(kAsk)) {
        ImGui::OpenPopup(kAsk);
    }
    if (ImGui::BeginPopupModal(kAsk, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Move \"%s\" to the Trash?", trashing_.c_str());
        ImGui::Spacing();
        if (ImGui::Button("Move to Trash###take.trash.yes")) {
            takeProblem_ = host.trashTake ? host.trashTake(trashing_) : std::string();
            trashing_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel###take.trash.no") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            trashing_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace avgen::ui::workspace
