#pragma once

// The Studio E2E suite's item registry (ADR-2690).
//
// Dear ImGui has hook points for an external test engine: built with IMGUI_ENABLE_TEST_ENGINE, every item it submits
// calls `ImGuiTestEngineHook_ItemAdd` (its ID and rectangle) and most widgets then call `ImGuiTestEngineHook_ItemInfo`
// (its label and status: checkable, checked, openable, open, inputable). Those calls are gated at run time by
// `GImGui->TestEngineHookItems`, which is false unless the suite turns it on, so a person's Studio pays one bool test per
// item. This file implements the hooks itself -- no test engine is linked -- and keeps the last complete frame's items,
// so a scripted step can find a control the way a person does: by the window it is in and the words on it.

#include "ui/e2e/e2e_logic.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdint>
#include <string>
#include <vector>

namespace avgen::ui::e2e {

struct Item {
    ImGuiID id = 0;
    std::string label;        // as submitted, "Create##studio"; empty when the widget gave none
    std::string window;       // the window it was submitted in ("New Project##studio", "##Menu_00", a child's path)
    std::string rootWindow;   // that window's root
    ImGuiID windowId = 0;
    ImGuiID rootWindowId = 0;
    Rect rect;                // full rectangle, screen space
    Rect clip;                // the window's clip rectangle when the item was submitted
    bool disabled = false;
    bool checkable = false;
    bool checked = false;
    bool openable = false;
    bool opened = false;
    bool inputable = false;
    bool labelled = false;    // ItemInfo arrived (a real widget, not a bare ItemAdd)
    int order = 0;            // submission order within the frame

    // The part of the item a pointer can reach: the rectangle cut to the clip rectangle.
    [[nodiscard]] Rect visible() const { return intersect(rect, clip); }
    [[nodiscard]] bool reachable() const { return !visible().empty(); }
    [[nodiscard]] ImVec2 centre() const {
        const Rect v = visible();
        return ImVec2((v.x0 + v.x1) * 0.5f, (v.y0 + v.y1) * 0.5f);
    }
    [[nodiscard]] std::string shown() const { return shownLabel(label); }
};

struct Query {
    std::string window;   // "" = any window; else matched with windowMatches
    std::string label;
    bool exact = false;   // the shown label equals `label` (else contains)
    bool fullLabel = false;
    int index = 0;        // the n-th match in submission order
    bool reachableOnly = true; // skip items scrolled or clipped out of sight
};

class ItemRegistry {
public:
    static ItemRegistry& get();

    void enable(bool on);
    [[nodiscard]] bool enabled() const { return enabled_; }

    // The last complete frame's items. Valid between frames (the suite's step runs before NewFrame).
    [[nodiscard]] const std::vector<Item>& items() const { return current_; }
    [[nodiscard]] int frame() const { return building_; }

    [[nodiscard]] std::vector<const Item*> findAll(const Query& q) const;
    [[nodiscard]] const Item* find(const Query& q) const;
    [[nodiscard]] const Item* findId(ImGuiID id) const;
    // Labels that ARE in a window, for a failure message.
    [[nodiscard]] std::string near(const std::string& window, std::size_t max = 20) const;

    void add(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* data);
    void info(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags);

private:
    bool enabled_ = false;
    int building_ = -1;
    std::vector<Item> current_;
};

} // namespace avgen::ui::e2e
