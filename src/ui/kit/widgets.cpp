#include "ui/kit/widgets.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h> // the item info the on-screen tests read

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace avgen::ui::kit {

namespace {
float gBusyAngle = 0.0f;
std::size_t gBusyDraws = 0;

// One turn a second, from the clock the frames are drawn by (so it turns while Studio draws, and only then).
float busyAngleNow() {
    const double turns = ImGui::GetTime();
    return static_cast<float>((turns - std::floor(turns)) * 6.28318530718);
}

// The glyph's vertices turned about the middle of its box.
void drawTurned(ImDrawList* dl, ImVec2 at, ImVec2 size, ImU32 colour) {
    const int first = dl->VtxBuffer.Size;
    dl->AddText(at, colour, icon::kBusy);
    gBusyAngle = busyAngleNow();
    ++gBusyDraws;
    const float c = std::cos(gBusyAngle);
    const float s = std::sin(gBusyAngle);
    const ImVec2 mid(at.x + size.x * 0.5f, at.y + size.y * 0.5f);
    for (int i = first; i < dl->VtxBuffer.Size; ++i) {
        ImDrawVert& v = dl->VtxBuffer[i];
        const float dx = v.pos.x - mid.x;
        const float dy = v.pos.y - mid.y;
        v.pos = ImVec2(mid.x + dx * c - dy * s, mid.y + dx * s + dy * c);
    }
}
} // namespace

void busyGlyph() {
    const ImVec2 size = ImGui::CalcTextSize(icon::kBusy);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);
    drawTurned(ImGui::GetWindowDrawList(), at, size, ImGui::GetColorU32(ImGuiCol_Text));
}

void busyGlyphAt(ImDrawList* dl, ImVec2 at, ImU32 colour) { drawTurned(dl, at, ImGui::CalcTextSize(icon::kBusy), colour); }
float busyAngle() { return gBusyAngle; }
std::size_t busyDrawCount() { return gBusyDraws; }

namespace {
std::map<std::string, ChipDrawn> gChips;
} // namespace

bool chip(const char* id, std::string_view text, ImU32 fill, ImU32 textColour, const char* tip, bool busy) {
    const ImVec2 pad(10.0f, 4.0f);
    const float gap = 5.0f;
    const ImVec2 size = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    const ImVec2 glyph = busy ? ImGui::CalcTextSize(icon::kBusy) : ImVec2(0.0f, 0.0f);
    const float lead = busy ? glyph.x + (size.x > 0.0f ? gap : 0.0f) : 0.0f;
    const float inner = std::max(size.y, glyph.y);
    const ImVec2 box(lead + size.x + pad.x * 2.0f, inner + pad.y * 2.0f);
    const float itemH = std::max(ImGui::GetFrameHeight(), box.y);
    ImGui::PushID(id);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float y = at.y + (itemH - box.y) * 0.5f;
    const bool clicked = ImGui::InvisibleButton("chip", ImVec2(box.x, itemH));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = metrics().radiusPopup;
    if (fill != 0) {
        dl->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + box.x, y + box.y), fill, r);
    } else {
        dl->AddRect(ImVec2(at.x, y), ImVec2(at.x + box.x, y + box.y), textColour, r);
    }
    ChipDrawn& rec = gChips[id];
    rec.boxMin = ImVec2(at.x, y);
    rec.boxMax = ImVec2(at.x + box.x, y + box.y);
    rec.contentMin = ImVec2(at.x + pad.x, y + pad.y);
    rec.contentMax = ImVec2(at.x + box.x - pad.x, y + box.y - pad.y);
    rec.busy = busy;
    rec.text.assign(text);
    ++rec.draws;
    if (busy) {
        drawTurned(dl, ImVec2(at.x + pad.x, y + (box.y - glyph.y) * 0.5f), glyph, textColour);
        rec.glyphAngle = gBusyAngle;
    }
    dl->AddText(ImVec2(at.x + pad.x + lead, y + (box.y - size.y) * 0.5f), textColour, text.data(), text.data() + text.size());
    if (tip != nullptr && ImGui::IsItemHovered()) {
        ui::tooltip("%s", tip);
    }
    ImGui::PopID();
    return clicked;
}

ChipDrawn chipDrawn(const char* id) {
    const auto it = gChips.find(id);
    return it == gChips.end() ? ChipDrawn{} : it->second;
}

void gateTooltip(const session::Gate& gate) {
    if (gate.enabled() || !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        return;
    }
    if (gate.retry.empty()) {
        ui::tooltip("%s", gate.reason.c_str());
    } else {
        ui::tooltip("%s\n%s", gate.reason.c_str(), gate.retry.c_str());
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

namespace {

// The box, its hover fill and its tooltip; `draw` puts the mark in the middle.
template <typename Draw>
bool markButton(const char* id, const char* tooltip, const session::Gate& gate, ImVec2 size, Draw draw) {
    const float side = metrics().valueAction;
    const ImVec2 box(size.x > 0.0f ? size.x : side, size.y > 0.0f ? size.y : side);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!gate.enabled());
    const bool pressed = ImGui::InvisibleButton(id, box, ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (gate.enabled() && (ImGui::IsItemHovered() || ImGui::IsItemActive())) {
        dl->AddRectFilled(at, ImVec2(at.x + box.x, at.y + box.y), ImGui::IsItemActive() ? p.active : p.hover, ImGui::GetStyle().FrameRounding);
    }
    draw(dl, ImVec2(at.x + box.x * 0.5f, at.y + box.y * 0.5f));
    if (!gate.enabled() && !gate.reason.empty()) {
        gateTooltip(gate);
    } else if (tooltip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ui::tooltip("%s", tooltip);
    }
    return pressed && gate.enabled();
}

// A mark that is there but does nothing now.
ImU32 faint() {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(palette().textDisabled);
    c.w *= 0.45f;
    return ImGui::GetColorU32(c);
}

} // namespace

bool iconButton(const char* id, const char* glyph, const char* tooltip, const session::Gate& gate, ImU32 colour, ImVec2 size) {
    if (!gate.visible()) {
        return false;
    }
    return markButton(id, tooltip, gate, size, [&](ImDrawList* dl, ImVec2 mid) {
        markAt(dl, mid, glyph, !gate.enabled() ? faint() : ImGui::GetColorU32(colour != 0 ? colour : palette().text));
    });
}

bool keyButton(const char* id, KeyMark mark, const char* tooltip, const session::Gate& gate) {
    if (!gate.visible()) {
        return false;
    }
    const bool pressed = markButton(id, tooltip, gate, ImVec2(0, 0), [&](ImDrawList* dl, ImVec2 mid) {
        const Palette& p = palette();
        const float r = 5.0f;
        const ImVec2 n(mid.x, mid.y - r);
        const ImVec2 e(mid.x + r, mid.y);
        const ImVec2 s(mid.x, mid.y + r);
        const ImVec2 w(mid.x - r, mid.y);
        if (mark == KeyMark::Here) {
            dl->AddQuadFilled(n, e, s, w, p.accent);
        } else {
            dl->AddQuad(n, e, s, w, mark == KeyMark::Elsewhere ? p.accent : gate.enabled() ? p.textMuted : faint(), 1.5f);
        }
    });
    // What it shows, for the suite that reads the screen: a filled diamond is a checked item.
    [[maybe_unused]] ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(ImGui::GetItemID(), id,
                                g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Checkable |
                                    (mark == KeyMark::Here ? ImGuiItemStatusFlags_Checked : 0));
    return pressed;
}

void emptyState(const char* glyph, std::string_view title, std::string_view body) {
    const Palette& p = palette();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float wrap = std::min(avail.x - 32.0f, kEmptyStateWidth);
    const ImVec2 titleSize = ImGui::CalcTextSize(title.data(), title.data() + title.size());
    const ImVec2 bodySize = ImGui::CalcTextSize(body.data(), body.data() + body.size(), false, wrap);
    const float total = titleSize.y * 2.0f + bodySize.y + 34.0f;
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
        ImGui::SetCursorPos(ImVec2(left, ImGui::GetCursorPosY() + 8.0f));
    }
    {
        StrongScope strong;
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
    }
    ImGui::SetCursorPos(ImVec2(left, ImGui::GetCursorPosY() + 2.0f));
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

int segmented(const char* id, const Segment* segments, int count, int selected, int perRow) {
    const Palette& p = palette();
    const Metrics& m = metrics();
    int clicked = -1;
    int shown = 0;
    for (int i = 0; i < count; ++i) {
        shown += segments[i].visible ? 1 : 0;
    }
    if (shown == 0) {
        return -1;
    }
    ImGui::PushID(id);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float height = ImGui::GetFrameHeight();
    const float room = std::floor(ImGui::CalcItemWidth());
    const ImVec2 start = ImGui::GetCursorScreenPos();
    int across = perRow > 0 ? std::min(perRow, shown) : shown;
    if (perRow > 0) { // fewer on a line when words would touch an edge
        float widest = 0.0f;
        for (int i = 0; i < count; ++i) {
            widest = segments[i].visible ? std::max(widest, ImGui::CalcTextSize(segments[i].label, nullptr, true).x) : widest;
        }
        while (across > 1 && std::floor(room / static_cast<float>(across)) < std::ceil(widest) + 16.0f) {
            --across;
        }
    }
    const int rows = (shown + across - 1) / across;
    float side = std::max(10.0f, ImGui::GetStyle().FramePadding.x); // beside each one's words; less where they would run over the edge
    if (perRow <= 0) {
        float words = 0.0f;
        for (int i = 0; i < count; ++i) {
            words += segments[i].visible ? std::ceil(ImGui::CalcTextSize(segments[i].label, nullptr, true).x) : 0.0f;
        }
        side = std::clamp(std::floor((ImGui::GetContentRegionAvail().x - words) / (2.0f * static_cast<float>(shown))), std::min(5.0f, side), side);
    }
    ImVec2 end = start;
    std::vector<ImVec4> lines; // between two of them
    int n = 0;
    for (int i = 0; i < count; ++i) {
        const Segment& s = segments[i];
        if (!s.visible) {
            continue;
        }
        const int row = n / across;
        const int column = n - row * across;
        const int inRow = std::min(across, shown - row * across);
        const bool on = i == selected;
        const ImVec2 words = ImGui::CalcTextSize(s.label, nullptr, true);
        ImVec2 at(end.x, start.y + static_cast<float>(row) * height);
        ImVec2 size(std::ceil(words.x) + 2.0f * side, height);
        if (perRow > 0) {
            at.x = start.x + std::round(room * static_cast<float>(column) / static_cast<float>(inRow));
            size.x = start.x + std::round(room * static_cast<float>(column + 1) / static_cast<float>(inRow)) - at.x;
        }
        if (column > 0) {
            lines.emplace_back(at.x, at.y, at.x, at.y + height);
        } else if (row > 0) {
            lines.emplace_back(start.x, at.y, start.x + room, at.y);
        }
        if (n > 0) {
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::SetCursorScreenPos(at);
        }
        ImGui::PushID(i);
        ImGui::BeginDisabled(!s.enabled);
        const bool pressed = ImGui::InvisibleButton(s.label, size, ImGuiButtonFlags_EnableNav);
        const bool hot = ImGui::IsItemHovered();
        ImDrawFlags corners = 0;
        corners |= row == 0 && column == 0 ? ImDrawFlags_RoundCornersTopLeft : 0;
        corners |= row == 0 && column == inRow - 1 ? ImDrawFlags_RoundCornersTopRight : 0;
        corners |= row == rows - 1 && column == 0 ? ImDrawFlags_RoundCornersBottomLeft : 0;
        corners |= row == rows - 1 && column == inRow - 1 ? ImDrawFlags_RoundCornersBottomRight : 0;
        const ImU32 fill = on ? p.primary : ImGui::IsItemActive() ? p.active : hot ? p.hover : p.raised;
        dl->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(fill), m.radiusButton,
                          corners == 0 ? ImDrawFlags_RoundCornersNone : corners);
        ImGui::PushStyleColor(ImGuiCol_Text, on ? p.onPrimary : p.text);
        const ImVec2 textAt(at.x + std::max(2.0f, (size.x - words.x) * 0.5f), at.y + (size.y - words.y) * 0.5f);
        if (words.x + 4.0f > size.x) { // no room for all of it
            ImGui::RenderTextEllipsis(dl, textAt, ImVec2(at.x + size.x - 2.0f, at.y + size.y), at.x + size.x - 2.0f, s.label, nullptr, &words);
        } else {
            ImGui::RenderText(textAt, s.label);
        }
        ImGui::PopStyleColor();
        ImGui::RenderNavCursor(ImRect(at, ImVec2(at.x + size.x, at.y + size.y)), ImGui::GetItemID());
        ImGui::EndDisabled();
        ImGui::PopID();
        if (pressed && s.enabled) {
            clicked = i;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!s.enabled && s.reason != nullptr) {
                ui::tooltip("%s", s.reason);
            } else if (s.tooltip != nullptr) {
                ui::tooltip("%s", s.tooltip);
            }
        }
        end = ImVec2(at.x + size.x, at.y + size.y);
        ++n;
    }
    for (const ImVec4& l : lines) {
        dl->AddLine(ImVec2(l.x, l.y), ImVec2(l.z, l.w), ImGui::GetColorU32(p.border));
    }
    dl->AddRect(start, end, ImGui::GetColorU32(p.border), m.radiusButton);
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
