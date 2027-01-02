#include "ui/kit/dock_tabs.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/page.hpp"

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
    // The ones after the open one first, so that what is at the bar's end is a name and not the gaps of those in the menu.
    int shown = open >= 0 && open < count ? 1 : 0;
    for (int step = 1; step <= count; ++step) {
        const int i = (std::max(open, -1) + step) % count;
        if (i != open && needOf(i) <= left) {
            out.widths[static_cast<std::size_t>(i)] = needOf(i);
            left -= needOf(i);
            ++shown;
        }
    }
    // With the menu beside them, they fill the bar: the last one is as far from the menu as the menu is from the close mark.
    left += out.menu ? static_cast<float>(shown) : 0.0f; // the point kept for each that turned out to be shown
    if (out.menu && shown > 0 && left > 0.0f) {
        const float more = std::floor(left / static_cast<float>(shown));
        float rest = std::floor(left - more * static_cast<float>(shown));
        for (float& w : out.widths) {
            if (w > 0.0f) {
                w += more + (rest >= 1.0f ? 1.0f : 0.0f);
                rest -= 1.0f;
            }
        }
    }
    return out;
}

namespace {

// Where Dear ImGui puts the button of a group's menu: left of the group's close mark.
ImRect menuButton(const ImGuiDockNode* node) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float side = ImGui::GetFontSize();
    const float right = node->Pos.x + node->Size.x - style.WindowBorderSize - style.FramePadding.x -
                        (node->HasCloseButton ? side + style.ItemInnerSpacing.x : 0.0f);
    const float top = node->Pos.y + style.FramePadding.y;
    return {right - side, top, right, top + side};
}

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

// The menu's mark, over Dear ImGui's own: as thin as the close mark beside it, in a field of the same size.
void drawMenuMark(ImGuiDockNode* node) {
    if (node == nullptr) {
        return;
    }
    drawMenuMark(node->ChildNodes[0]);
    drawMenuMark(node->ChildNodes[1]);
    if (!node->IsLeafNode() || !node->HasWindowMenuButton || node->HostWindow == nullptr || node->TabBar == nullptr) {
        return;
    }
    const ImRect at = menuButton(node);
    const ImGuiID id = ImGui::DockNodeGetWindowMenuButtonId(node);
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImGuiCol under = g.HoveredId != id ? ImGuiCol_TitleBg : g.ActiveId == id ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered;
    ImDrawList* dl = node->HostWindow->DrawList;
    dl->PushClipRect(at.Min, at.Max, false);
    dl->AddRectFilled(at.Min, at.Max, ImGui::GetColorU32(under));
    markAt(dl, at.GetCenter(), icon::kChevronDown, ImGui::GetColorU32(ImGuiCol_Text), at.GetWidth());
    dl->PopClipRect();
}

// The line between two groups, over Dear ImGui's own, which has the color of a field's outline whatever the style says.
// One that is pointed at or pulled keeps the color that says so.
void drawDividers(const ImGuiDockNode* node, ImGuiWindow* host) {
    if (node == nullptr || host == nullptr || node->IsLeafNode()) {
        return;
    }
    const ImGuiDockNode* a = node->ChildNodes[0];
    const ImGuiDockNode* b = node->ChildNodes[1];
    if (a->IsVisible && b->IsVisible) {
        const auto axis = static_cast<ImGuiAxis>(node->SplitAxis);
        ImRect line(a->Pos, b->Pos);
        line.Min[axis] += a->Size[axis];
        line.Max[axis ^ 1] += b->Size[axis ^ 1];
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        const ImGuiID id = ImHashStr("##Splitter", 0, ImHashData(&node->ID, sizeof(node->ID), host->ID));
        constexpr float kPointedAt = 0.04f; // seconds until Dear ImGui marks it
        if (g.ActiveId != id && (g.HoveredId != id || g.HoveredIdTimer < kPointedAt)) {
            host->DrawList->PushClipRect(line.Min, line.Max, false);
            host->DrawList->AddRectFilled(line.Min, line.Max, palette().divider);
            host->DrawList->PopClipRect();
        }
    }
    drawDividers(a, host);
    drawDividers(b, host);
}

} // namespace

void floatingDividers() {
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    for (const ImGuiStoragePair& pair : g.DockContext.Nodes.Data) {
        const auto* node = static_cast<const ImGuiDockNode*>(pair.val_p);
        if (node != nullptr && node->IsFloatingNode() && node->IsVisible && node->LastFrameActive == g.FrameCount) {
            drawDividers(node, node->HostWindow);
        }
    }
}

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
    // One ground under all the tabs, used or not: the open tab and its line say which group has the keyboard.
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImGui::GetStyleColorVec4(ImGuiCol_TitleBg));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f); // the line beside a group of fixed size is rounded by it, and too wide to cover
    const ImGuiID out = ImGui::DockSpace(id, size, flags);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    style.WindowMenuButtonPosition = before;
    fitNode(ImGui::DockBuilderGetNode(id), true);
    drawMenuMark(ImGui::DockBuilderGetNode(id));
    if (const ImGuiDockNode* root = ImGui::DockBuilderGetNode(id)) {
        drawDividers(root, root->HostWindow);
    }
    return out;
}

} // namespace avgen::ui::kit
