#pragma once

// The room every menu and right-click menu gives its rows (ADR-3453).
//
//   if (const kit::MenuLook look; ImGui::BeginPopup("##more")) { ...; ImGui::EndPopup(); }

#include "ui/kit/tokens.hpp"

#include <imgui.h>

namespace avgen::ui::kit {

class MenuLook {
public:
    // `rows` false: only the room round them, for a menu opened from the menu bar, whose own spacing must stay. Call
    // `beginRows` once it is open.
    explicit MenuLook(bool rows = true) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metrics().menuPadX, metrics().menuPadY));
        if (rows) {
            beginRows();
        }
    }
    ~MenuLook() { ImGui::PopStyleVar(pushed_); }
    MenuLook(const MenuLook&) = delete;
    MenuLook& operator=(const MenuLook&) = delete;

    void beginRows() {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(metrics().itemSpacingX, metrics().menuGap));
        ++pushed_;
    }

private:
    int pushed_ = 1;
};

} // namespace avgen::ui::kit
