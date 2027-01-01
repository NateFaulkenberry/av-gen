#pragma once

// The plain controls of the docked panels, in the look of the pages (ADR-3453). Each one is called like the ImGui control
// it stands for. Ticks, round marks, sliders and lists with their own number are in ui/kit/page.hpp.

#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"

#include <imgui.h>

namespace avgen::ui::kit {

// ImGui::CollapsingHeader: a section that opens in place. Same flags, same stored state, same last item (so a right-click
// menu or a drag can hang on it). Its words take the current text colour.
bool sectionBar(const char* label, ImGuiTreeNodeFlags flags = 0);

// ImGui::Combo.
bool combo(const char* label, int* current, const char* const items[], int count);
bool combo(const char* label, int* current, const char* itemsSeparatedByZeros);

// ImGui::RadioButton for a whole number.
bool radio(const char* label, int* value, int mine);

// Inside it ImGui's controls keep the lower height of a working surface (the timeline, the graph), where the room belongs
// to the work.
class LowControls {
public:
    LowControls() {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(metrics().framePadX, metrics().lowPadY));
    }
    ~LowControls() { ImGui::PopStyleVar(); }
    LowControls(const LowControls&) = delete;
    LowControls& operator=(const LowControls&) = delete;
};

// Inside it they are as tall as a page's buttons, with more room between the rows: Perform, which is used in the dark and in
// a hurry. In a card, after `beginCard`.
class TallControls {
public:
    TallControls() {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(metrics().framePadX, (metrics().pageButton - metrics().fontUi) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(metrics().itemSpacingX, 6.0f));
    }
    ~TallControls() { ImGui::PopStyleVar(2); }
    TallControls(const TallControls&) = delete;
    TallControls& operator=(const TallControls&) = delete;
};

} // namespace avgen::ui::kit
