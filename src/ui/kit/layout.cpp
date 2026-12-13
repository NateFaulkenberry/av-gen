#include "ui/kit/layout.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <string>
#include <vector>

namespace avgen::ui::kit {

void gap(Gap g) {
    const Metrics& m = metrics();
    const float want = g == Gap::Section ? m.gapSection : m.gapGroup;
    // The cursor is already one item spacing below the last item: the gap is the rest. A Dummy adds its own spacing
    // after it, so it is used only when the rest is at least that; a smaller gap moves the cursor (up, never past
    // anything drawn, so it never extends the window).
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const float dummy = want - 2.0f * spacing;
    if (dummy >= 0.0f) {
        ImGui::Dummy(ImVec2(0.0f, dummy));
    } else {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (want - spacing));
    }
}

void row() { ImGui::AlignTextToFramePadding(); }

void label(std::string_view text) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void muted(std::string_view text, bool wrap) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

void caption(std::string_view text, bool wrap) {
    ImGui::PushFont(uiFont(), metrics().fontCaption);
    muted(text, wrap);
    ImGui::PopFont();
}

void strong(std::string_view text) {
    StrongScope s;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void title(std::string_view text) {
    ImGui::PushFont(strongFont(), metrics().fontTitle);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
}

void formLabel(std::string_view text, float column, float controlWidth) {
    const float left = ImGui::GetCursorPosX();
    const float w = ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    ImGui::SetCursorPosX(left + std::max(0.0f, column - w));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::SameLine(left + column + ImGui::GetStyle().ItemSpacing.x);
    ImGui::SetNextItemWidth(controlWidth < 0.0f ? -FLT_MIN : controlWidth);
}

void formIndent(float column) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + column + ImGui::GetStyle().ItemSpacing.x);
}

namespace {

float buttonWidth(const char* label) {
    const Metrics& m = metrics();
    return std::max(m.dialogButtonMinWidth, ImGui::CalcTextSize(label, nullptr, true).x + 2.0f * m.dialogButtonPadX);
}

bool drawButton(const char* label, float width, bool primary, const session::Gate& gate) {
    const Palette& p = palette();
    if (primary) {
        ImGui::PushStyleColor(ImGuiCol_Button, p.accentMuted);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.accent);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.accent);
    }
    const bool pressed = gatedButton(label, gate, ImVec2(width, 0.0f));
    if (primary) {
        ImGui::PopStyleColor(3);
    }
    return pressed;
}

// Whether the keys belong to this dialog: it (or a child of it) is focused, no popup is open above it, and no
// multi-line field is being typed in (Return is a new line there).
bool dialogHasKeys() {
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        return false;
    }
    const ImGuiContext& g = *GImGui;
    if (g.ActiveId != 0 && g.InputTextState.ID == g.ActiveId &&
        (g.InputTextState.Flags & ImGuiInputTextFlags_Multiline) != 0) {
        return false;
    }
    return true;
}

} // namespace

bool dialogButton(const char* label, bool primary, const session::Gate& gate) {
    return drawButton(label, buttonWidth(label), primary, gate);
}

int dialogFooter(std::span<const DialogButton> buttons) {
    const Metrics& m = metrics();
    gap(Gap::Section);
    std::vector<ButtonRole> roles;
    std::vector<float> natural;
    for (const DialogButton& b : buttons) {
        roles.push_back(b.role);
        natural.push_back(buttonWidth(b.label));
    }
    const float left = ImGui::GetCursorPosX();
    const float available = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
    const FooterPlacement place = footerLayout(roles, natural, available, m.itemSpacingX, m.dialogButtonMinWidth);
    const float y = ImGui::GetCursorPosY();
    int pressed = -1;
    for (const std::size_t i : footerOrder(roles)) {
        const DialogButton& b = buttons[i];
        if (!b.gate.visible()) {
            continue;
        }
        ImGui::SetCursorPos(ImVec2(left + place.x[i], y));
        ImGui::PushID(static_cast<int>(i));
        if (drawButton(b.label, place.width[i], b.role == ButtonRole::Primary, b.gate)) {
            pressed = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    if (pressed < 0 && dialogHasKeys()) {
        const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            const DialogButton& b = buttons[i];
            if (!b.gate.enabled()) {
                continue;
            }
            if ((enter && b.role == ButtonRole::Primary) || (escape && b.role == ButtonRole::Cancel)) {
                pressed = static_cast<int>(i);
                break;
            }
        }
    }
    return pressed;
}

bool beginDialog(ModalPolicy* policy, const char* policyId, const char* id, bool wanted, float width) {
    if (wanted && !ImGui::IsPopupOpen(id)) {
        if (policy != nullptr && !policy->request(policyId)) {
            return false; // another modal owns the app; the dialog waits
        }
        ImGui::OpenPopup(id);
    }
    if (width > 0.0f) {
        ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Appearing);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    const Metrics& m = metrics();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.dialogPadX, m.dialogPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.gapGroup));
    const bool open = ImGui::BeginPopupModal(id, nullptr,
                                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    if (open) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.gapGroup));
    }
    return open;
}

void endDialog(ModalPolicy* policy, const char* policyId, bool close) {
    ImGui::PopStyleVar();
    if (policy != nullptr && !close) {
        policy->drawNested(); // a dialog opened from this one: inside its scope, so it is on top and takes input
    }
    if (close) {
        ImGui::CloseCurrentPopup();
        if (policy != nullptr) {
            policy->release(policyId);
        }
    }
    ImGui::EndPopup();
}

} // namespace avgen::ui::kit
