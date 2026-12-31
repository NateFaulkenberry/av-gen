#pragma once

// ADR-3445: a level bar with its number in a fixed place to its right, so it does not move with the bar.

#include "ui/kit/meter_logic.hpp"

#include <imgui.h>

#include <algorithm>

namespace avgen::ui::kit {

// `widest` is the widest text the number can be; `width` the whole row's (negative: what is left of the line).
// Returns where the number's right edge is, on screen.
inline float levelBar(float fraction, const char* number, const char* widest, float width = -1.0f) {
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float room = ImGui::CalcTextSize(widest).x;
    const float whole = width > 0.0f ? width : ImGui::GetContentRegionAvail().x;
    const float bar = std::max(20.0f, whole - room - spacing);
    ImGui::ProgressBar(std::clamp(fraction, 0.0f, 1.0f), ImVec2(bar, 0.0f), "");
    ImGui::SameLine(0.0f, spacing);
    const float left = ImGui::GetCursorScreenPos().x;
    const float text = ImGui::CalcTextSize(number).x;
    ImGui::SetCursorScreenPos(ImVec2(left + std::max(0.0f, room - text), ImGui::GetCursorScreenPos().y));
    ImGui::TextUnformatted(number);
    return ImGui::GetItemRectMax().x;
}

} // namespace avgen::ui::kit
