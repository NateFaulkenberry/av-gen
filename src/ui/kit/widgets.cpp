#include "ui/kit/widgets.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <string>

namespace avgen::ui::kit {

bool chip(const char* id, std::string_view text, ImU32 fill, ImU32 textColour, const char* tip) {
    const ImVec2 pad(6.0f, 2.0f);
    const ImVec2 size = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    const ImVec2 box(size.x + pad.x * 2.0f, ImGui::GetFrameHeight() - 4.0f);
    ImGui::PushID(id);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float y = at.y + (ImGui::GetFrameHeight() - box.y) * 0.5f;
    const bool clicked = ImGui::InvisibleButton("chip", ImVec2(box.x, ImGui::GetFrameHeight()));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = metrics().radiusPopup;
    if (fill != 0) {
        dl->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + box.x, y + box.y), fill, r);
    } else {
        dl->AddRect(ImVec2(at.x, y), ImVec2(at.x + box.x, y + box.y), textColour, r);
    }
    dl->AddText(ImVec2(at.x + pad.x, y + (box.y - size.y) * 0.5f), textColour, text.data(), text.data() + text.size());
    if (tip != nullptr && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tip);
    }
    ImGui::PopID();
    return clicked;
}

void gateTooltip(const session::Gate& gate) {
    if (gate.enabled() || !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        return;
    }
    if (gate.retry.empty()) {
        ImGui::SetTooltip("%s", gate.reason.c_str());
    } else {
        ImGui::SetTooltip("%s\n%s", gate.reason.c_str(), gate.retry.c_str());
    }
}

bool gatedMenuItem(const char* label, const char* shortcut, const session::Gate& gate, const bool* checked) {
    if (!gate.visible()) {
        return false;
    }
    std::string text = label;
    if (gate.state == session::GateState::Locked) {
        text = std::string(icon::kLock) + " " + text;
    }
    const bool chosen = ImGui::MenuItem(text.c_str(), shortcut, checked != nullptr && *checked, gate.enabled());
    gateTooltip(gate);
    return chosen && gate.enabled();
}

bool gatedButton(const char* label, const session::Gate& gate, ImVec2 size) {
    if (!gate.visible()) {
        return false;
    }
    ImGui::BeginDisabled(!gate.enabled());
    const bool pressed = ImGui::Button(label, size);
    ImGui::EndDisabled();
    gateTooltip(gate);
    return pressed && gate.enabled();
}

void emptyState(const char* glyph, std::string_view title, std::string_view body) {
    const Palette& p = palette();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float wrap = std::min(avail.x - 32.0f, 440.0f);
    const ImVec2 titleSize = ImGui::CalcTextSize(title.data(), title.data() + title.size());
    const ImVec2 bodySize = ImGui::CalcTextSize(body.data(), body.data() + body.size(), false, wrap);
    const float total = titleSize.y * 2.0f + bodySize.y + 24.0f;
    const ImVec2 start = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(start.x + std::max(0.0f, (avail.x - wrap) * 0.5f),
                               start.y + std::max(0.0f, (avail.y - total) * 0.45f)));
    const float left = ImGui::GetCursorPosX();
    if (glyph != nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::PushFont(nullptr, metrics().fontUi * 2.0f);
        ImGui::TextUnformatted(glyph);
        ImGui::PopFont();
        ImGui::PopStyleColor();
        ImGui::SetCursorPosX(left);
    }
    {
        StrongScope strong;
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
    }
    ImGui::SetCursorPosX(left);
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::PushTextWrapPos(left + wrap);
    ImGui::TextUnformatted(body.data(), body.data() + body.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

void errorBlock(std::string_view code, std::string_view message, std::string_view recovery, std::string_view pointer) {
    const Palette& p = palette();
    ImGui::PushStyleColor(ImGuiCol_Text, p.error);
    ImGui::TextUnformatted(icon::kError);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(message.data(), message.data() + message.size());
    if (!recovery.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted(recovery.data(), recovery.data() + recovery.size());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    if (!code.empty() || !pointer.empty()) {
        std::string tail(code);
        if (!pointer.empty()) {
            tail += (tail.empty() ? "" : " at ") + std::string(pointer);
        }
        monoText(tail, p.textDisabled);
    }
}

int segmented(const char* id, const Segment* segments, int count, int selected) {
    const Palette& p = palette();
    int clicked = -1;
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2.0f, 0.0f));
    bool first = true;
    for (int i = 0; i < count; ++i) {
        const Segment& s = segments[i];
        if (!s.visible) {
            continue;
        }
        if (!first) {
            ImGui::SameLine();
        }
        first = false;
        const bool on = i == selected;
        ImGui::PushStyleColor(ImGuiCol_Button, on ? p.selected : p.panel);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? p.selected : p.hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.active);
        ImGui::BeginDisabled(!s.enabled);
        ImGui::PushID(i);
        if (ImGui::Button(s.label) && s.enabled) {
            clicked = i;
        }
        ImGui::PopID();
        ImGui::EndDisabled();
        ImGui::PopStyleColor(3);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!s.enabled && s.reason != nullptr) {
                ImGui::SetTooltip("%s", s.reason);
            } else if (s.tooltip != nullptr) {
                ImGui::SetTooltip("%s", s.tooltip);
            }
        }
        if (on) {
            // The one line that says which is live, as the tab overline does.
            const ImVec2 a = ImGui::GetItemRectMin();
            const ImVec2 b = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(a.x + 2.0f, b.y - 1.0f), ImVec2(b.x - 2.0f, b.y - 1.0f),
                                                p.accent, 2.0f);
        }
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return clicked;
}

void monoText(std::string_view text, ImU32 colour) {
    MonoScope mono;
    if (colour != 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    if (colour != 0) {
        ImGui::PopStyleColor();
    }
}

} // namespace avgen::ui::kit
