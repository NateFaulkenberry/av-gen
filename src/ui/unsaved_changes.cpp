// The wording and the modal for ADR-440. The state machine is in the header and has no ImGui in it.

#include "ui/unsaved_changes.hpp"

#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"

#include <imgui.h>

#include <cfloat>

#include <string>

namespace avgen::ui {

UnsavedAnswer drawUnsavedChangesModal(const UnsavedChangesGate& gate, const std::string& projectName,
                                      bool* answered) {
    if (answered != nullptr) {
        *answered = false;
    }
    // ImGui's modal has to be opened in the same frame stack it is begun in, and `OpenPopup` is
    // idempotent while the popup is already open, so this can simply be asserted every frame the
    // gate is prompting. The alternative -- remembering "I have opened it" -- is a second copy of
    // the gate's state, and two answers to "is the dialog up" is how a dialog ends up invisible
    // with the application still blocked behind it.
    const char* kId = "Unsaved changes##avgen";
    if (!gate.prompting()) {
        return UnsavedAnswer::Cancel;
    }
    ImGui::OpenPopup(kId);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    UnsavedAnswer answer = UnsavedAnswer::Cancel;
    bool chose = false;
    // `nullptr` for `p_open`: no close box. A window-manager close on a dialog whose whole subject
    // is losing work is an ambiguous answer, and this dialog has no ambiguous answer.
    // ADR-2663: the kit's dialog padding and button row. macOS's order and words: Don't Save on the left of Cancel,
    // Save rightmost and the default (Return); Escape is Cancel. It used to be Yes / No / Cancel with Yes on the left.
    const kit::Metrics& m = kit::metrics();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.dialogPadX, m.dialogPadY));
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 0.0f), ImVec2(560.0f, FLT_MAX));
    const bool open = ImGui::BeginPopupModal(kId, nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar();
    if (open) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.gapGroup));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 520.0f);
        kit::title(unsavedChangesQuestion(gate.intent(), projectName));
        kit::muted("If you don't save, your changes will be lost.");
        ImGui::PopTextWrapPos();
        const kit::DialogButton buttons[] = {
            {"Don't Save", kit::ButtonRole::Destructive, session::Gate::ok()},
            {"Cancel", kit::ButtonRole::Cancel, session::Gate::ok()},
            {"Save", kit::ButtonRole::Primary, session::Gate::ok()},
        };
        switch (kit::dialogFooter(buttons)) {
        case 0: answer = UnsavedAnswer::Discard; chose = true; break;
        case 1: answer = UnsavedAnswer::Cancel; chose = true; break;
        case 2: answer = UnsavedAnswer::Save; chose = true; break;
        default: break;
        }
        ImGui::PopStyleVar();
        if (chose) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (answered != nullptr) {
        *answered = chose;
    }
    return answer;
}

} // namespace avgen::ui
