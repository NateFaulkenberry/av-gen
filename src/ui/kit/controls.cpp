#include "ui/kit/controls.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

namespace avgen::ui::kit {

bool sectionBar(const char* label, ImGuiTreeNodeFlags flags) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) {
        return false;
    }
    const ImGuiID id = w->GetID(label);
    bool open = ImGui::TreeNodeUpdateNextOpen(id, flags); // also takes SetNextItemOpen
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(std::max(1.0f, ImGui::GetContentRegionAvail().x), m.listRow);
    if ((flags & ImGuiTreeNodeFlags_AllowOverlap) != 0) {
        ImGui::SetNextItemAllowOverlap();
    }
    if (ImGui::InvisibleButton(label, size, ImGuiButtonFlags_EnableNav)) {
        open = !open;
        w->DC.StateStorage->SetInt(id, open ? 1 : 0);
        ImGui::GetCurrentContext()->LastItemData.StatusFlags |= ImGuiItemStatusFlags_ToggledOpen;
    }
    const bool hot = ImGui::IsItemHovered();
    const ImVec2 end(at.x + size.x, at.y + size.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 words = ImGui::GetColorU32(ImGuiCol_Text);
    dl->AddRectFilled(at, end, ImGui::GetColorU32(ImGui::IsItemActive() ? p.active : hot ? p.hover : p.card), m.radiusCard);
    dl->AddRect(at, end, ImGui::GetColorU32(p.line), m.radiusCard);
    ImGui::RenderNavCursor(ImRect(at, end), id);
    const float midY = at.y + size.y * 0.5f;
    markAt(dl, ImVec2(at.x + 14.0f, midY), open ? icon::kChevronDown : icon::kChevronRight,
           ImGui::GetColorU32(hot ? p.text : p.textMuted), 14.0f);
    const std::string_view shown(label, static_cast<std::size_t>(ImGui::FindRenderedTextEnd(label) - label));
    ImGui::PushFont(strongFont(), m.fontUi);
    const std::string cut = ellipsize(shown, size.x - 32.0f, [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; });
    textAt(dl, at.x + 26.0f, midY, cut, words);
    ImGui::PopFont();
    if (cut.size() != shown.size() && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        ImGui::SetTooltip("%.*s", static_cast<int>(shown.size()), shown.data());
    }
    [[maybe_unused]] ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label,
                                g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Openable | (open ? ImGuiItemStatusFlags_Opened : 0));
    return open;
}

namespace {

// The rows of an open list; `next` gives the words of row i, or null after the last.
template <typename Next>
bool comboRows(int* current, Next next) {
    bool changed = false;
    for (int i = 0; const char* words = next(i); ++i) {
        ImGui::PushID(i);
        const bool on = i == *current;
        if (ImGui::Selectable(words, on) && !on) {
            *current = i;
            changed = true;
        }
        if (on) {
            ImGui::SetItemDefaultFocus();
        }
        ImGui::PopID();
    }
    ImGui::EndCombo();
    if (changed) {
        ImGui::MarkItemEdited(ImGui::GetCurrentContext()->LastItemData.ID);
    }
    return changed;
}

} // namespace

bool combo(const char* label, int* current, const char* const items[], int count) {
    const char* shown = *current >= 0 && *current < count ? items[*current] : "";
    return beginCombo(label, shown) && comboRows(current, [&](int i) { return i < count ? items[i] : nullptr; });
}

bool combo(const char* label, int* current, const char* zeros) {
    const auto at = [zeros](int i) -> const char* {
        const char* s = zeros;
        for (; *s != '\0' && i > 0; --i) {
            s += std::strlen(s) + 1;
        }
        return *s != '\0' ? s : nullptr;
    };
    const char* shown = *current >= 0 ? at(*current) : nullptr;
    return beginCombo(label, shown != nullptr ? shown : "") && comboRows(current, at);
}

bool radio(const char* label, int* value, int mine) {
    const bool pressed = radio(label, *value == mine);
    if (pressed) {
        *value = mine;
    }
    return pressed;
}

} // namespace avgen::ui::kit
