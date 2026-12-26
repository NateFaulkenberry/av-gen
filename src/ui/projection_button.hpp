#pragma once

// The Start/Stop projection button's look, one for Show setup and Perform (ADR-3343).

#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

namespace avgen::ui {

inline bool projectionButton(bool active, const ImVec2& size) {
    const ImU32 base = active ? palette().error : palette().accent;
    ImGui::PushStyleColor(ImGuiCol_Button, base);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, mixColour(base, IM_COL32(255, 255, 255, 255), 0.15f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, mixColour(base, IM_COL32(0, 0, 0, 255), 0.15f));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
    // Two ids: the release of a held Stop must not press the Start that takes its place.
    const bool clicked = ImGui::Button(active ? "Stop projection##projection" : "Start projection##projection", size);
    ImGui::PopStyleColor(4);
    return clicked;
}

} // namespace avgen::ui
