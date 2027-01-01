#include "ui/kit/dock_tabs.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::kit {

TabFit fitTabs(const std::vector<TabNeed>& tabs, int open, float room, float menuRoom, float gap) {
    TabFit out;
    const auto count = static_cast<int>(tabs.size());
    const float gaps = gap * static_cast<float>(std::max(0, count - 1));
    const auto needOf = [&](int i) { return i == open ? tabs[static_cast<std::size_t>(i)].withClose : tabs[static_cast<std::size_t>(i)].alone; };
    float full = gaps;
    float tight = gaps;
    for (int i = 0; i < count; ++i) {
        full += tabs[static_cast<std::size_t>(i)].withClose;
        tight += needOf(i);
    }
    if (count < 2 || full <= room) {
        return out;
    }
    out.menu = tight > room;
    out.widths.assign(tabs.size(), 0.0f);
    // One in the menu still takes a point of the bar, and its gap.
    float left = room - (out.menu ? menuRoom + static_cast<float>(count) : 0.0f) - gaps;
    if (open >= 0 && open < count) {
        out.widths[static_cast<std::size_t>(open)] = std::min(needOf(open), std::max(1.0f, left));
        left -= needOf(open);
    }
    for (int i = 0; i < count; ++i) {
        if (i != open && needOf(i) <= left) {
            out.widths[static_cast<std::size_t>(i)] = needOf(i);
            left -= needOf(i);
        }
    }
    return out;
}

namespace {

// Before the dockspace is drawn: whether each bar has the menu's button. After it: how wide each tab is in the next frame.
// Dear ImGui forgets a tab's width as it draws it, and lays the bar out before that.
void fitNode(ImGuiDockNode* node, bool drawn) {
    if (node == nullptr) {
        return;
    }
    fitNode(node->ChildNodes[0], drawn);
    fitNode(node->ChildNodes[1], drawn);
    if (!node->IsLeafNode()) {
        return;
    }
    ImGuiTabBar* bar = node->TabBar;
    TabFit fit;
    if (bar != nullptr && !node->IsNoTabBar() && !node->IsHiddenTabBar()) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float button = ImGui::GetFontSize() + style.ItemInnerSpacing.x;
        // The bar's own rectangle may have been shortened by what is at its end: measured from the group instead.
        const float room = node->Size.x - 2.0f * (style.WindowBorderSize + style.FramePadding.x) - (node->HasCloseButton ? button : 0.0f);
        const ImGuiID openId = bar->NextSelectedTabId != 0 ? bar->NextSelectedTabId : bar->SelectedTabId;
        std::vector<TabNeed> tabs;
        int open = -1;
        for (int i = 0; i < bar->Tabs.Size; ++i) {
            const ImGuiTabItem& tab = bar->Tabs[i];
            const char* name = tab.Window != nullptr ? tab.Window->Name : "";
            const bool closes = (tab.Flags & ImGuiTabItemFlags_NoCloseButton) == 0;
            tabs.push_back({.withClose = ImGui::TabItemCalcSize(name, closes).x,
                            .alone = std::ceil(ImGui::CalcTextSize(name, nullptr, true).x + 2.0f * style.FramePadding.x) + 1.0f});
            open = tab.ID == openId ? i : open;
        }
        fit = fitTabs(tabs, open, room, button, style.ItemInnerSpacing.x);
        if (drawn) {
            for (std::size_t i = 0; i < fit.widths.size(); ++i) {
                bar->Tabs[static_cast<int>(i)].RequestedWidth = fit.widths[i];
            }
        }
    }
    if (!drawn) {
        node->SetLocalFlags(fit.menu ? node->LocalFlags & ~ImGuiDockNodeFlags_NoWindowMenuButton
                                     : node->LocalFlags | ImGuiDockNodeFlags_NoWindowMenuButton);
    }
}

} // namespace

ImGuiID dockSpace(ImGuiID id, const ImVec2& size, ImGuiDockNodeFlags flags) {
    if ((flags & ImGuiDockNodeFlags_KeepAliveOnly) != 0) {
        return ImGui::DockSpace(id, size, flags);
    }
    static constexpr ImGuiLocEntry kWords[] = {{ImGuiLocKey_DockingDragToUndockOrMoveNode, "Every tab here"}};
    ImGui::LocalizeRegisterEntries(kWords, 1);
    fitNode(ImGui::DockBuilderGetNode(id), false);
    // The button of a group's menu. Only here: a floating window with this would grow a collapse mark.
    ImGuiStyle& style = ImGui::GetStyle();
    const ImGuiDir before = style.WindowMenuButtonPosition;
    style.WindowMenuButtonPosition = ImGuiDir_Right;
    const ImGuiID out = ImGui::DockSpace(id, size, flags);
    style.WindowMenuButtonPosition = before;
    fitNode(ImGui::DockBuilderGetNode(id), true);
    return out;
}

} // namespace avgen::ui::kit
