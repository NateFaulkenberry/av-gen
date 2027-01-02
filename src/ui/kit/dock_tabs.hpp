#pragma once

// The tabs of a docked group of panels, in a group too narrow for all of them. The open panel's tab always shows its whole
// name, and so does every other tab that is shown: those there is no room for are in a menu at the bar's end, which lists
// every tab. Dear ImGui cuts names, and lays two arrows at the end of a bar that scrolls.

#include <imgui.h>

#include <vector>

namespace avgen::ui::kit {

struct TabNeed {
    float withClose = 0.0f; // its name, with room for the close mark
    float alone = 0.0f;     // its name alone
};
struct TabFit {
    std::vector<float> widths; // 0: in the menu. Empty: every tab has all it asks for
    bool menu = false;
};
// `room` is the bar without the menu's button, `menuRoom` what that button takes of it, `gap` what is between two tabs.
[[nodiscard]] TabFit fitTabs(const std::vector<TabNeed>& tabs, int open, float room, float menuRoom, float gap);

// ImGui::DockSpace, with its groups' tabs fitted and the divider between them.
ImGuiID dockSpace(ImGuiID id, const ImVec2& size, ImGuiDockNodeFlags flags);

// The same divider between the groups of every floating window. Right after ImGui::NewFrame, which draws those.
void floatingDividers();

} // namespace avgen::ui::kit
