#include "ui/kit/page.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::kit {

namespace {

// A palette colour as it is drawn now: a disabled part of the page is fainter.
ImU32 ink(ImU32 colour) { return ImGui::GetColorU32(colour); }

float textWidth(std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }

std::string_view shownPart(std::string_view label) { return label.substr(0, label.find("##")); }

void tooltip(const char* tip, const session::Gate& gate) {
    if (!gate.enabled() && !gate.reason.empty()) {
        gateTooltip(gate);
    } else if (tip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", tip);
    }
}

// The cursor at the window's left padding, at `y`.
void nextAt(float y) {
    const ImVec2 at(ImGui::GetCurrentWindow()->DC.CursorStartPos.x, y);
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::SetCursorScreenPos(at);
}

} // namespace

ImU32 toneColour(Tone t) {
    const Palette& p = palette();
    switch (t) {
    case Tone::Plain: return p.text;
    case Tone::Muted: return p.textMuted;
    case Tone::Good: return p.success;
    case Tone::Warning: return p.warning;
    case Tone::Bad: return p.error;
    }
    return p.text;
}

// ---- drawing on a line -------------------------------------------------------------------------------------------------

void markAt(ImDrawList* dl, ImVec2 middle, const char* glyph, ImU32 colour, float size) {
    ImGui::PushFont(uiFont(), size > 0.0f ? size : metrics().fontUi);
    const ImVec2 box = ImGui::CalcTextSize(glyph);
    const ImVec2 at(middle.x - box.x * 0.5f, middle.y - box.y * 0.5f);
    const int first = dl->VtxBuffer.Size;
    dl->AddText(at, colour, glyph);
    // The icon font gives every glyph a box that starts at the baseline's left end, whatever the glyph's ink: that corner is
    // the corner of the square the icon was drawn in, one font size wide, and the square's middle is the icon's. The font's
    // pixels are finer across than the screen's, and smoothing them moves the drawing right by half of one. Moved by whole
    // screen pixels, so the strokes stay sharp.
    if (dl->VtxBuffer.Size > first) {
        float left = dl->VtxBuffer[first].pos.x;
        float bottom = dl->VtxBuffer[first].pos.y;
        const ImDrawVert& a = dl->VtxBuffer[first];
        const ImDrawVert& b = dl->VtxBuffer[first + 2];
        const float texels = (b.uv.x - a.uv.x) * static_cast<float>(ImGui::GetIO().Fonts->TexData->Width);
        for (int i = first; i < dl->VtxBuffer.Size; ++i) {
            left = std::min(left, dl->VtxBuffer[i].pos.x);
            bottom = std::max(bottom, dl->VtxBuffer[i].pos.y);
        }
        const float half = ImGui::GetFontSize() * 0.5f;
        const float smoothed = texels > 0.0f ? (b.pos.x - a.pos.x) / texels * 0.5f : 0.0f;
        const float pixel = 1.0f / std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f);
        const float dx = std::round((middle.x - (left + half + smoothed)) / pixel) * pixel;
        const float dy = std::round((middle.y - (bottom - half)) / pixel) * pixel;
        for (int i = first; i < dl->VtxBuffer.Size; ++i) {
            dl->VtxBuffer[i].pos.x += dx;
            dl->VtxBuffer[i].pos.y += dy;
        }
    }
    if (GImGui->LogEnabled) {
        ImGui::LogRenderedText(&at, glyph);
    }
    ImGui::PopFont();
}

void textAt(ImDrawList* dl, float x, float midY, std::string_view text, ImU32 colour) {
    if (text.empty()) {
        return;
    }
    ImFontBaked* baked = ImGui::GetFontBaked();
    float off = ImGui::GetFontSize() * 0.5f;
    if (const ImFontGlyph* g = baked->FindGlyph('H'); g != nullptr) {
        off = (g->Y0 + g->Y1) * 0.5f * ImGui::GetFontSize() / baked->Size;
    }
    const ImVec2 at(std::round(x), std::round(midY - off));
    dl->AddText(at, colour, text.data(), text.data() + text.size());
    if (GImGui->LogEnabled) { // what a test reads of the screen
        ImGui::LogRenderedText(&at, text.data(), text.data() + text.size());
    }
}

void captionAt(ImDrawList* dl, float x, float midY, std::string_view text, ImU32 colour) {
    ImGui::PushFont(nullptr, metrics().fontCaption);
    textAt(dl, x, midY, text, colour);
    ImGui::PopFont();
}

void divider(ImDrawList* dl, ImVec2 from, float length, bool upright, ImU32 colour) {
    const ImVec2 a(std::round(from.x), std::round(from.y));
    const ImVec2 b = upright ? ImVec2(a.x + 1.0f, std::round(from.y + length)) : ImVec2(std::round(from.x + length), a.y + 1.0f);
    dl->AddRectFilled(a, b, colour != 0 ? colour : palette().divider);
}

void barLine(ImDrawList* dl, float x, float midY) {
    constexpr float kTall = 12.0f;
    dl->AddRectFilled(ImVec2(x, midY - kTall * 0.5f), ImVec2(x + 1.0f, midY + kTall * 0.5f), palette().border);
}

float captionWidth(std::string_view text) {
    ImGui::PushFont(nullptr, metrics().fontCaption);
    const float wide = ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    ImGui::PopFont();
    return wide;
}

void words(std::string_view text, ImU32 colour) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = metrics().fieldHeight;
    textAt(ImGui::GetWindowDrawList(), at.x, at.y + h * 0.5f, text, colour != 0 ? colour : palette().textMuted);
    ImGui::Dummy(ImVec2(ImGui::CalcTextSize(text.data(), text.data() + text.size()).x, h));
}

Line::Line(bool first) : space(metrics().itemSpacingX), first_(first), right_(ImGui::GetCurrentWindow()->WorkRect.Max.x) {}
void Line::next(float width) {
    const float between = space + std::exchange(gap_, 0.0f);
    if (!std::exchange(first_, false) && ImGui::GetItemRectMax().x + between + width <= right_ + 0.5f) {
        ImGui::SameLine(0.0f, between);
    }
}
void Line::end(float width) {
    const float x = right_ - width;
    if (!std::exchange(first_, false) && ImGui::GetItemRectMax().x + space <= x + 0.5f) {
        const ImGuiWindow* w = ImGui::GetCurrentWindow();
        ImGui::SameLine(x - w->Pos.x + w->Scroll.x);
    }
    gap_ = 0.0f;
}
float Line::room() const { return right_ - ImGui::GetCursorScreenPos().x; }

// ---- buttons ------------------------------------------------------------------------------------------------------------

namespace {

struct ButtonShape {
    float height = 0.0f;
    float pad = 0.0f;
    float radius = 0.0f;
};

ButtonShape shapeOf(const ButtonLook& look) {
    const Metrics& m = metrics();
    switch (look.size) {
    case ButtonSize::Row: return {m.fieldHeight, 10.0f, m.radiusButton};
    case ButtonSize::Page: return {m.pageButton, 14.0f, m.radiusButton};
    case ButtonSize::Bar: return {m.barButton, 12.0f, m.radiusBar};
    case ButtonSize::Foot: return {m.footButton, 6.0f, m.radiusButton};
    case ButtonSize::View: return {m.fieldHeight, 8.0f, m.radiusButton};
    }
    return {};
}

constexpr float kMark = 16.0f;  // the room a mark takes on a line
constexpr float kInner = 7.0f;  // between a mark and its words
constexpr float kDot = 7.0f;

bool isSolid(const ButtonLook& look) { return look.kind == ButtonKind::Primary || look.kind == ButtonKind::Danger; }

// The parts of a button from its left padding to its right one.
float contentWidth(std::string_view words, const ButtonLook& look) {
    float w = 0.0f;
    const auto add = [&w](float part) { w += part + (w > 0.0f ? kInner : 0.0f); };
    if (look.dot != 0) {
        add(kDot);
    }
    if (look.icon != nullptr) {
        add(kMark);
    }
    if (!words.empty()) {
        ImGui::PushFont(isSolid(look) ? strongFont() : uiFont(), metrics().fontUi);
        add(textWidth(words));
        ImGui::PopFont();
    }
    if (look.after != nullptr) {
        add(textWidth(look.after));
    }
    return w;
}

} // namespace

ImVec2 buttonSize(const char* label, const ButtonLook& look) {
    const ButtonShape s = shapeOf(look);
    return {look.width > 0.0f ? look.width : std::ceil(contentWidth(look.wordless ? std::string_view() : shownPart(label), look) + 2.0f * s.pad), s.height};
}

bool button(const char* label, const ButtonLook& look, const session::Gate& gate) {
    if (!gate.visible()) {
        return false;
    }
    const Palette& p = palette();
    const ButtonShape s = shapeOf(look);
    const ImVec2 size = buttonSize(label, look);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const std::string_view words = look.wordless ? std::string_view() : shownPart(label);
    ImGui::BeginDisabled(!gate.enabled());
    const bool pressed = ImGui::InvisibleButton(label, size, ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool can = gate.enabled();
    const bool hot = can && ImGui::IsItemHovered();
    const bool held = can && ImGui::IsItemActive();
    const bool solid = isSolid(look);
    const ImVec2 end(at.x + size.x, at.y + size.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImDrawFlags corners = look.join == Join::Left    ? ImDrawFlags_RoundCornersLeft
                                : look.join == Join::Right ? ImDrawFlags_RoundCornersRight
                                                           : ImDrawFlags_RoundCornersAll;
    ImU32 fill = 0;
    ImU32 edge = 0;
    ImU32 word = look.ink != 0 ? look.ink : p.text;
    if (solid) {
        fill = !can ? p.raised : look.kind == ButtonKind::Primary ? p.primary : p.danger;
        word = can ? p.onPrimary : p.textDisabled;
    } else if (look.kind == ButtonKind::Quiet) {
        const bool tab = look.size == ButtonSize::Bar || look.size == ButtonSize::View;
        fill = look.on ? (look.size == ButtonSize::View ? p.primary : tab ? p.picked : p.raised) : hot ? p.raised : 0;
        word = !can                ? p.textDisabled
               : look.on && tab    ? (look.size == ButtonSize::View ? p.onPrimary : p.onPicked)
               : look.ink != 0     ? look.ink
               : hot || look.on    ? p.text
                                   : p.textMuted;
    } else if (can) {
        fill = look.on ? p.selected : held ? p.active : hot ? p.hover : p.raised;
        edge = p.border;
    } else {
        edge = p.line;
        word = p.textDisabled;
    }
    if (fill != 0) {
        dl->AddRectFilled(at, end, ink(fill), s.radius, corners);
    }
    if (solid && can && (hot || held)) { // the fill under a light or a dark wash
        dl->AddRectFilled(at, end, ImGui::GetColorU32(held ? p.penOutline : p.onPrimary, held ? 0.22f : 0.12f), s.radius, corners);
    }
    if (edge != 0) {
        dl->AddRect(at, end, ink(edge), s.radius, 1.0f, corners);
    }
    if (look.join == Join::Right) {
        dl->AddLine(ImVec2(at.x, at.y + 1.0f), ImVec2(at.x, end.y - 1.0f), ImGui::GetColorU32(word, 0.25f));
    }
    ImGui::RenderNavCursor(ImRect(at, end), ImGui::GetItemID());

    const float midY = at.y + size.y * 0.5f;
    float x = at.x + std::max(4.0f, (size.x - contentWidth(words, look)) * 0.5f);
    if (look.dot != 0) {
        dl->AddCircleFilled(ImVec2(x + kDot * 0.5f, midY), kDot * 0.5f, ink(look.dot), 16);
        x += kDot + kInner;
    }
    if (look.icon != nullptr) {
        markAt(dl, ImVec2(x + kMark * 0.5f, midY), look.icon, ink(word), 15.0f);
        x += kMark + kInner;
    }
    if (!words.empty()) {
        ImGui::PushFont(solid ? strongFont() : uiFont(), metrics().fontUi);
        const float room = std::max(1.0f, end.x - 4.0f - x - (look.after != nullptr ? textWidth(look.after) + kInner : 0.0f));
        const std::string shown = ellipsize(words, room, textWidth);
        textAt(dl, x, midY, shown, ink(word));
        x += textWidth(shown) + kInner;
        ImGui::PopFont();
    }
    if (look.after != nullptr) {
        const ImU32 quiet = solid ? word : can ? p.textMuted : p.textDisabled;
        unsigned int code = 0;
        ImTextCharFromUtf8(&code, look.after, nullptr);
        if (code >= icon::kRangeFirst && code <= icon::kRangeLast) {
            markAt(dl, ImVec2(x + textWidth(look.after) * 0.5f, midY), look.after, ink(quiet));
        } else {
            textAt(dl, x, midY, look.after, ink(quiet));
        }
    }
    tooltip(look.tooltip, gate);
    return pressed && can;
}

// ---- over the picture ---------------------------------------------------------------------------------------------------

namespace {
constexpr float kOverPad = 4.0f;
}

float overHeight() { return metrics().fieldHeight + 2.0f * kOverPad; }

Over::Over(ImVec2 at) : at_(at) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    split_.Split(dl, 2);
    split_.SetCurrentChannel(dl, 1);
    ImGui::SetCursorScreenPos(ImVec2(at.x + kOverPad, at.y + kOverPad));
    ImGui::BeginGroup();
}

ImVec2 Over::end() {
    const ImVec2 last = ImGui::GetItemRectMax();
    if (!open_) {
        return last;
    }
    open_ = false;
    ImGui::EndGroup();
    const ImVec2 corner(ImGui::GetItemRectMax().x + kOverPad, std::max(ImGui::GetItemRectMax().y + kOverPad, at_.y + overHeight()));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    split_.SetCurrentChannel(dl, 0);
    dl->AddRectFilled(at_, corner, ink(palette().bar), metrics().radiusBar);
    split_.Merge(dl);
    return corner;
}

Over::~Over() { (void)end(); }

// ---- the page -----------------------------------------------------------------------------------------------------------

namespace {

float actionsWidth(std::span<const PageAction> actions, ButtonSize size, float gapX, bool tight = false) {
    float w = 0.0f;
    for (const PageAction& a : actions) {
        if (a.gate.visible()) {
            w += buttonSize(a.label, {.kind = a.kind, .size = size, .icon = a.icon, .wordless = tight && a.wordless, .width = a.width}).x + (w > 0.0f ? gapX : 0.0f);
        }
    }
    return w;
}

// The buttons of a bar, against `right` on the line whose middle is `midY`.
int actionsAt(float right, float midY, std::span<const PageAction> actions, ButtonSize size, float gapX, bool tight = false) {
    float x = right - actionsWidth(actions, size, gapX, tight);
    int pressed = -1;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const PageAction& a = actions[i];
        if (!a.gate.visible()) {
            continue;
        }
        const ButtonLook look{.kind = a.kind, .size = size, .icon = a.icon, .tooltip = a.tooltip,
                              .wordless = tight && a.wordless, .on = a.on, .width = a.width};
        const ImVec2 box = buttonSize(a.label, look);
        ImGui::SetCursorScreenPos(ImVec2(x, midY - box.y * 0.5f));
        if (button(a.label, look, a.gate)) {
            pressed = static_cast<int>(i);
        }
        if (a.refused != nullptr && !a.gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
            ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            *a.refused = true;
        }
        x += box.x + gapX;
    }
    return pressed;
}

// The window's inside edges, whatever its padding: a page's bar and its lines reach both sides.
struct Edges {
    float left;
    float right;
};
Edges windowEdges() {
    const ImGuiWindow* w = ImGui::GetCurrentWindow();
    return {w->InnerRect.Min.x, w->InnerRect.Max.x};
}

constexpr float kRunGap = 10.0f;
constexpr float kRunMeter = 60.0f; // the least a running thing's meter takes

// What runs, in the page bar from `x` to `right`. True when its stop mark was pressed.
bool runAt(float x, float right, float midY, const PageRun& run) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string percent = std::to_string(static_cast<int>(std::lround(std::clamp(run.fraction, 0.0f, 1.0f) * 100.0f))) + "%";
    float percentW = 0.0f;
    {
        MonoScope mono;
        percentW = textWidth("100%");
    }
    right = std::min(right, x + 620.0f);
    const float fixed = (run.icon != nullptr ? kMark + kRunGap : 0.0f) + kRunGap + percentW + (run.stop != nullptr ? kRunGap + m.valueAction : 0.0f);
    const float words = textWidth(run.text);
    const float restW = run.rest.empty() ? 0.0f : textWidth(run.rest) + kRunGap;
    const bool rest = restW > 0.0f && fixed + words + restW + 2.0f * kRunMeter <= right - x; // the meter comes before it
    const float free = right - x - fixed - (rest ? restW : 0.0f);
    const float bar = std::clamp(free - words, kRunMeter, 260.0f);
    const std::string shown = ellipsize(run.text, std::max(1.0f, free - bar), textWidth);
    const float from = x;
    if (run.icon != nullptr) {
        markAt(dl, ImVec2(x + kMark * 0.5f, midY), run.icon, p.textMuted, 15.0f);
        x += kMark + kRunGap;
    }
    textAt(dl, x, midY, shown, p.text);
    x += textWidth(shown) + kRunGap;
    dl->AddRectFilled(ImVec2(x, midY - 4.0f), ImVec2(x + bar, midY + 4.0f), p.track, m.radiusMark);
    if (const float filled = std::clamp(run.fraction, 0.0f, 1.0f) * bar; filled >= 0.5f) {
        dl->AddRectFilled(ImVec2(x, midY - 4.0f), ImVec2(x + filled, midY + 4.0f), p.accentMuted, m.radiusMark);
    }
    x += bar + kRunGap;
    {
        MonoScope mono;
        textAt(dl, x, midY, percent, p.text);
    }
    x += percentW;
    if (rest) {
        textAt(dl, x + kRunGap, midY, run.rest, p.textMuted);
        x += restW;
    }
    ImGui::SetCursorScreenPos(ImVec2(from, midY - m.pageButton * 0.5f));
    ImGui::Dummy(ImVec2(x - from, m.pageButton));
    if ((shown.size() != run.text.size() || (restW > 0.0f && !rest)) && ImGui::IsItemHovered()) {
        ui::tooltip("%.*s%s%.*s", static_cast<int>(run.text.size()), run.text.data(), run.rest.empty() ? "" : "\n",
                    static_cast<int>(run.rest.size()), run.rest.data());
    }
    if (run.stop == nullptr) {
        return false;
    }
    ImGui::SetCursorScreenPos(ImVec2(x + kRunGap, midY - m.valueAction * 0.5f));
    return iconButton(run.stop->id, run.stop->glyph, run.stop->tooltip, run.stop->gate, run.stop->ink != 0 ? run.stop->ink : p.textMuted);
}

int barOf(const char* id, std::string_view title, std::string_view summary, const PageRun* run, std::span<const PageAction> actions, ImU32 dot) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const Edges e = windowEdges();
    const float top = ImGui::GetCursorScreenPos().y;
    const float left = e.left + m.pageMargin + (dot != 0 ? kDot + 9.0f : 0.0f);
    const float right = e.right - m.pageMargin;
    const float gapX = 10.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushID(id);
    ImGui::PushFont(strongFont(), dot != 0 ? m.fontUi + 1.0f : m.fontTitle);
    const float titleW = textWidth(title);
    ImGui::PushFont(uiFont(), m.fontUi); // the buttons' own
    const bool tight = left + titleW + 16.0f + (run != nullptr ? 300.0f : 160.0f) > right - actionsWidth(actions, ButtonSize::Page, gapX);
    const float want = actionsWidth(actions, ButtonSize::Page, gapX, tight);
    ImGui::PopFont();
    // No room for the title and the buttons on one line: the buttons go under it.
    const bool stacked = want > 0.0f && left + std::min(titleW, 120.0f) + 16.0f > right - want;
    const float room = std::max(1.0f, (stacked ? right : right - want - (want > 0.0f ? 16.0f : 0.0f)) - left);
    const std::string shown = ellipsize(title, room, textWidth);
    float midY = top + m.pageBarPad + m.pageButton * 0.5f;
    textAt(dl, left, midY, shown, p.text);
    if (dot != 0) {
        dl->AddCircleFilled(ImVec2(e.left + m.pageMargin + kDot * 0.5f, midY), kDot * 0.5f, dot, 16);
    }
    const float titleEnd = left + textWidth(shown);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(left, top + m.pageBarPad));
    ImGui::Dummy(ImVec2(titleEnd - left, m.pageButton));
    if (shown.size() != title.size() && ImGui::IsItemHovered()) {
        ui::tooltip("%.*s", static_cast<int>(title.size()), title.data());
    }
    const bool stopped = run != nullptr && runAt(titleEnd + 20.0f, left + room, midY, *run);
    const float summaryRoom = left + room - (titleEnd + 16.0f);
    if (!summary.empty() && summaryRoom > 60.0f) {
        const std::string said = ellipsize(summary, summaryRoom, textWidth);
        textAt(dl, titleEnd + 16.0f, midY, said, p.textMuted);
        if (said.size() != summary.size() && ImGui::IsWindowHovered() &&
            ImGui::IsMouseHoveringRect(ImVec2(titleEnd + 16.0f, top), ImVec2(left + room, top + m.pageBarPad + m.pageButton))) {
            ui::tooltip("%.*s", static_cast<int>(summary.size()), summary.data());
        }
    }
    if (stacked) {
        midY += m.pageButton + m.gapGroup;
    }
    int pressed = -1;
    for (std::size_t from = 0; from < actions.size();) { // as many to a line as there is room for
        std::size_t n = actions.size() - from;
        while (stacked && n > 1 && actionsWidth(actions.subspan(from, n), ButtonSize::Page, gapX, tight) > right - left) {
            --n;
        }
        const std::span<const PageAction> line = actions.subspan(from, n);
        if (const int hit = actionsAt(right, midY, line, ButtonSize::Page, gapX, tight); hit >= 0) {
            pressed = static_cast<int>(from) + hit;
        }
        from += n;
        midY += from < actions.size() ? m.pageButton + m.gapGroup : 0.0f;
    }
    const float bottom = midY + m.pageButton * 0.5f + m.pageBarPad;
    divider(dl, ImVec2(e.left, bottom), e.right - e.left);
    ImGui::PopID();
    nextAt(bottom + 1.0f);
    return stopped ? kRunStopped : pressed;
}

} // namespace

int pageBar(const char* id, std::string_view title, std::string_view summary, std::span<const PageAction> actions, ImU32 dot) {
    return barOf(id, title, summary, nullptr, actions, dot);
}

int pageBar(const char* id, std::string_view title, const PageRun& run, std::span<const PageAction> actions) {
    return barOf(id, title, {}, &run, actions, 0);
}

int pageNotice(const char* id, Tone tone, std::string_view text, std::span<const PageAction> actions) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const Edges e = windowEdges();
    const ImVec2 at(e.left + m.pageMargin, ImGui::GetCursorScreenPos().y + m.cardGap);
    const float width = std::max(40.0f, e.right - m.pageMargin - at.x);
    const float want = actionsWidth(actions, ButtonSize::Row, m.gapGroup);
    const bool stacked = want > 0.0f && width - want < 220.0f;
    const bool beside = want > 0.0f && !stacked;
    const float textX = m.inset + kMark + kInner;
    const float wrap = std::max(40.0f, width - textX - m.inset - (beside ? want + m.inset : 0.0f));
    const ImVec2 words = ImGui::CalcTextSize(text.data(), text.data() + text.size(), false, wrap);
    const float line = std::max(words.y, beside ? m.fieldHeight : 0.0f);
    const float h = line + 16.0f + (stacked ? m.fieldHeight + 8.0f : 0.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 end(at.x + width, at.y + h);
    dl->AddRectFilled(at, end, p.card, m.radiusCard);
    dl->AddRect(at, end, tone == Tone::Bad ? p.error : p.line, m.radiusCard);
    const float textY = at.y + 8.0f + (line - words.y) * 0.5f;
    const char* mark = tone == Tone::Good                              ? icon::kSuccess
                       : tone == Tone::Warning || tone == Tone::Bad    ? icon::kWarning
                                                                       : icon::kInfo;
    markAt(dl, ImVec2(at.x + m.inset + kMark * 0.5f, textY + ImGui::GetTextLineHeight() * 0.5f), mark,
           toneColour(tone == Tone::Plain ? Tone::Muted : tone), 15.0f);
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(ImVec2(at.x + textX, textY));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    const float midY = stacked ? end.y - 8.0f - m.fieldHeight * 0.5f : at.y + h * 0.5f;
    const int pressed = actionsAt(stacked ? at.x + textX + want : end.x - m.inset, midY, actions, ButtonSize::Row, m.gapGroup);
    ImGui::PopID();
    nextAt(end.y);
    return pressed;
}

bool windowHeader(const char* title) {
    const Metrics& m = metrics();
    const Edges e = windowEdges();
    const float top = ImGui::GetCursorScreenPos().y;
    const float midY = top + 24.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(strongFont(), m.fontTitle);
    textAt(dl, e.left + m.pageMargin, midY, title, palette().text);
    ImGui::PopFont();
    const float side = m.pageButton;
    ImGui::SetCursorScreenPos(ImVec2(e.right - 14.0f - side, midY - side * 0.5f));
    const bool close = iconButton("Close", icon::kClose, "Close", session::Gate::ok(), palette().textMuted, ImVec2(side, side));
    divider(dl, ImVec2(e.left, top + 47.0f), e.right - e.left);
    ImGui::SetCursorScreenPos(ImVec2(e.left, top + 48.0f));
    return close;
}

bool searchBox(const char* id, const char* hint, char* text, std::size_t size, float width, bool page) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const Metrics& m = metrics();
    const float height = page ? m.pageButton : m.fieldHeight;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(30.0f, (height - m.fontUi) * 0.5f));
    ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputTextWithHint(id, hint, text, size);
    ImGui::PopStyleVar();
    markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 17.0f, at.y + height * 0.5f), icon::kSearch, ink(palette().textMuted), 14.0f);
    return changed;
}

bool beginPageBody(const char* id) {
    const Metrics& m = metrics();
    const Edges e = windowEdges();
    ImGui::SetCursorScreenPos(ImVec2(e.left, ImGui::GetCursorScreenPos().y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.pageMargin, m.pageTop));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, palette().panel);
    const float h = std::max(1.0f, ImGui::GetCurrentWindow()->InnerRect.Max.y - ImGui::GetCursorScreenPos().y);
    const bool open = ImGui::BeginChild(id, ImVec2(e.right - e.left, h), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    return open;
}
void endPageBody() { ImGui::EndChild(); }

int columnsFor(float width) { return width >= 2000.0f ? 4 : width >= 1340.0f ? 3 : width >= 900.0f ? 2 : 1; }

bool beginColumns(const char* id, std::span<const float> shares) {
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(metrics().columnGap * 0.5f, 0.0f));
    const bool open = ImGui::BeginTable(id, static_cast<int>(shares.size()),
                                        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX |
                                            ImGuiTableFlags_NoSavedSettings);
    ImGui::PopStyleVar();
    if (open) {
        for (std::size_t i = 0; i < shares.size(); ++i) {
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, shares[i]);
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
    }
    return open;
}
void nextColumn() { ImGui::TableNextColumn(); }
void endColumns() { ImGui::EndTable(); }

// ---- section cards -------------------------------------------------------------------------------------------------------

namespace {

struct CardFrame {
    ImVec2 at;
    float width = 0.0f;
    float workMax = 0.0f;
    float contentMax = 0.0f;
    float head = 0.0f; // from its top to its first row
    bool open = false;
    float closedPart = -1.0f; // where a folded part of it ended
    float readings = 0.0f;    // what readingStrength was before it
    int locks = 0;            // how deep BeginDisabled went with its own lock; 0: it has none
    ImDrawListSplitter split;
};
// The cards being drawn now (one UI thread). The splitters are kept from frame to frame: their buffers are reused.
std::vector<CardFrame>& cards() {
    static std::vector<CardFrame> all;
    return all;
}
std::size_t g_cardDepth = 0;

ImGuiID openKey(const char* id) { return ImGui::GetID(id) ^ 0x5EC7104EU; }

// A heading line: the chevron, the title, and the state at the right, cut when it does not fit. True when open.
bool heading(const char* id, std::string_view title, const Heading& state, bool folds, bool startsOpen, bool locked,
             bool isStrong, ImVec2 at, float width, float height) {
    const Palette& p = palette();
    bool* open = ImGui::GetStateStorage()->GetBoolRef(openKey(id), startsOpen);
    if (!folds) {
        *open = true;
    }
    ImGui::SetCursorScreenPos(at);
    bool hot = false;
    if (folds) {
        if (ImGui::InvisibleButton(id, ImVec2(std::max(width, 1.0f), height), ImGuiButtonFlags_EnableNav)) {
            *open = !*open;
        }
        hot = ImGui::IsItemHovered();
        ImGui::RenderNavCursor(ImRect(at, ImVec2(at.x + width, at.y + height)), ImGui::GetItemID());
        [[maybe_unused]] ImGuiContext& g = *GImGui;
        IMGUI_TEST_ENGINE_ITEM_INFO(ImGui::GetItemID(), id,
                                    g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Openable |
                                        (*open ? ImGuiItemStatusFlags_Opened : 0));
    } else {
        ImGui::Dummy(ImVec2(std::max(width, 1.0f), height));
    }
    const bool overIt = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float midY = at.y + height * 0.5f;
    float x = at.x;
    if (folds) {
        markAt(dl, ImVec2(x + kMark * 0.5f - 4.0f, midY), *open ? icon::kChevronDown : icon::kChevronRight,
               ink(hot ? p.text : p.textMuted), 14.0f);
        x += kMark + 2.0f;
    }
    ImGui::PushFont(isStrong ? strongFont() : uiFont(), metrics().fontUi);
    const std::string shown = ellipsize(title, std::max(1.0f, at.x + width - x), textWidth);
    textAt(dl, x, midY, shown, ink(p.text));
    const float titleEnd = x + textWidth(shown);
    ImGui::PopFont();

    const float mark = kMark + 6.0f;
    const bool alarm = state.tone == Tone::Warning || state.tone == Tone::Bad;
    const float lead = (locked ? mark : 0.0f) + (state.dot >= 0 ? 15.0f : 0.0f) + (alarm ? mark : 0.0f);
    const float room = at.x + width - titleEnd - 12.0f - lead;
    const std::string said = state.text.empty() || room < 24.0f ? std::string() : ellipsize(state.text, room, textWidth);
    const float start = at.x + width - textWidth(said) - lead;
    float sx = start;
    const ImU32 colour = ink(toneColour(state.tone == Tone::Plain ? Tone::Muted : state.tone));
    if (locked) {
        markAt(dl, ImVec2(sx + kMark * 0.5f, midY), icon::kLock, ink(p.textMuted), 14.0f);
        sx += mark;
    }
    if (state.dot >= 0) {
        dl->AddCircleFilled(ImVec2(sx + 4.0f, midY), 4.0f, ink(state.dot > 0 ? p.success : p.textDisabled), 16);
        sx += 15.0f;
    }
    if (alarm) {
        markAt(dl, ImVec2(sx + kMark * 0.5f, midY), icon::kWarning, colour, 14.0f);
        sx += mark;
    }
    textAt(dl, sx, midY, said, colour);
    if (overIt && ImGui::GetMousePos().x >= start) {
        if (!state.tooltip.empty()) {
            ui::tooltip("%s", state.tooltip.c_str());
        } else if (said.size() != state.text.size()) {
            ui::tooltip("%s", state.text.c_str());
        }
    }
    return *open;
}

} // namespace

void setOpen(const char* id, bool open) { ImGui::GetStateStorage()->SetBool(openKey(id), open); }

bool beginCard(const Card& card) {
    const Metrics& m = metrics();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (cards().size() == g_cardDepth) {
        cards().emplace_back();
    }
    CardFrame& f = cards()[g_cardDepth++];
    f.at = ImGui::GetCursorScreenPos();
    f.width = std::max(2.0f * m.cardPad + 1.0f, ImGui::GetContentRegionAvail().x);
    f.workMax = w->WorkRect.Max.x;
    f.contentMax = w->ContentRegionRect.Max.x;
    f.split.Split(w->DrawList, 2);
    f.split.SetCurrentChannel(w->DrawList, 1);
    const ImVec2 inside(f.at.x + m.cardPad, f.at.y);
    const float width = f.width - 2.0f * m.cardPad;
    const float head = card.title.empty() && !card.folds ? 10.0f : m.cardHead; // no heading: the rows' own room
    f.head = head;
    f.open = heading(card.id, card.title, card.state, card.folds, card.startsOpen, card.locked, true, inside, width, head);
    if (!f.open) {
        return false;
    }
    w->WorkRect.Max.x = inside.x + width;
    w->ContentRegionRect.Max.x = inside.x + width;
    ImGui::PushID(card.id);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f, (m.fieldHeight - m.fontUi) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.itemSpacingY));
    ImGui::SetCursorScreenPos(ImVec2(inside.x, f.at.y + head));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0); // a list that scrolls in it has the card behind it
    ImGui::BeginGroup();
    f.readings = readingStrength(card.locked ? ImGui::GetStyle().Alpha : 0.0f);
    ImGui::BeginDisabled(card.locked);
    f.locks = card.locked ? GImGui->DisabledStackSize : 0;
    return true;
}

void endCard() {
    const Metrics& m = metrics();
    const Palette& p = palette();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    CardFrame& f = cards()[--g_cardDepth];
    float bottom = f.at.y + (f.open ? 0.0f : m.cardHead);
    if (f.open) {
        ImGui::EndDisabled();
        (void)readingStrength(f.readings);
        ImGui::EndGroup();
        ImGui::PopStyleColor();
        const float last = ImGui::GetItemRectMax().y;
        const bool empty = last - f.at.y <= f.head + 0.5f; // a heading alone, as tall as one that is closed
        bottom = std::max(bottom, last + (empty ? 0.0f : std::abs(last - f.closedPart) < 1.0f ? 2.0f : 12.0f)); // a folded part has room of its own
        ImGui::PopStyleVar(2);
        ImGui::PopID();
        w->WorkRect.Max.x = f.workMax;
        w->ContentRegionRect.Max.x = f.contentMax;
    }
    const ImVec2 end(f.at.x + f.width, bottom);
    f.split.SetCurrentChannel(w->DrawList, 0);
    w->DrawList->AddRectFilled(f.at, end, p.card, m.radiusCard);
    w->DrawList->AddRect(f.at, end, p.line, m.radiusCard);
    f.split.Merge(w->DrawList);
    ImGui::SetCursorScreenPos(f.at);
    ImGui::Dummy(ImVec2(f.width, bottom - f.at.y + m.cardGap - ImGui::GetStyle().ItemSpacing.y));
}

bool cardPart(const char* id, std::string_view title, const Heading& state, bool startsOpen, const RowMark* mark,
              bool* marked) {
    const Metrics& m = metrics();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float y = at.y + 4.0f;
    const float markRoom = mark != nullptr ? m.valueAction + 4.0f : 0.0f;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, y), ImVec2(at.x + width, y), ink(palette().line));
    // It opens in a locked card too: looking changes nothing.
    const bool opens = g_cardDepth > 0 && cards()[g_cardDepth - 1].locks > 0 && cards()[g_cardDepth - 1].locks == GImGui->DisabledStackSize;
    if (opens) {
        ImGui::EndDisabled();
    }
    const bool open = heading(id, title, state, true, startsOpen, false, false, ImVec2(at.x, y), width - markRoom, m.partHead);
    if (opens) {
        ImGui::BeginDisabled();
    }
    if (mark != nullptr) {
        ImGui::SetCursorScreenPos(ImVec2(at.x + width - m.valueAction, y + (m.partHead - m.valueAction) * 0.5f));
        if (iconButton(mark->id, mark->glyph, mark->tooltip, mark->gate, palette().textMuted) && marked != nullptr) {
            *marked = true;
        }
    }
    // Its rows start right under it: the heading has room of its own.
    ImGui::SetCursorScreenPos(at);
    const float high = y - at.y + m.partHead - ImGui::GetStyle().ItemSpacing.y;
    ImGui::Dummy(ImVec2(width, high));
    if (!open && g_cardDepth > 0) {
        cards()[g_cardDepth - 1].closedPart = at.y + high;
    }
    return open;
}

void cardNote(Tone tone, std::string_view text) {
    const ReadingScope reading;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float lead = kMark + kInner;
    const char* mark = tone == Tone::Good                           ? icon::kSuccess
                       : tone == Tone::Warning || tone == Tone::Bad ? icon::kWarning
                                                                    : icon::kInfo;
    const ImU32 colour = ink(toneColour(tone == Tone::Plain ? Tone::Muted : tone));
    markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + kMark * 0.5f, at.y + 2.0f + ImGui::GetTextLineHeight() * 0.5f), mark,
           colour, 14.0f);
    ImGui::SetCursorScreenPos(ImVec2(at.x + lead, at.y + 2.0f));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(40.0f, ImGui::GetContentRegionAvail().x));
    ImGui::PushStyleColor(ImGuiCol_Text, toneColour(tone));
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::EndGroup();
}

bool fieldRow(std::string_view label, float controlWidth) { return formRow(label, controlWidth, metrics().fieldLabel); }

void textRow(std::string_view label, std::string_view value, Tone tone) {
    (void)fieldRow(label);
    ImGui::AlignTextToFramePadding();
    fitText(value, toneColour(tone));
}

void rowTip(const char* tip) {
    if (tip == nullptr || !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
        GImGui->MouseStationaryTimer < ImGui::GetStyle().HoverStationaryDelay || ImGui::IsAnyItemActive()) {
        return;
    }
    const ImVec2 a(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x, ImGui::GetItemRectMin().y);
    if (ImGui::IsMouseHoveringRect(a, ImGui::GetItemRectMax())) {
        ui::tooltipUnformatted(tip);
    }
}

bool sliderRow(const char* label, float* value, float low, float high, const char* format, const char* tip, ImGuiSliderFlags flags,
               Reach reach) {
    (void)fieldRow(shownPart(label));
    ImGui::PushID(label);
    const bool changed = slider(label, value, low, high, format, flags, reach);
    ImGui::PopID();
    rowTip(tip);
    return changed;
}

bool checkRow(const char* label, bool* on, const char* tip) {
    (void)fieldRow(shownPart(label));
    const std::string id = "##" + std::string(label);
    const bool pressed = check(id.c_str(), on);
    rowTip(tip);
    return pressed;
}

bool number(const char* id, float* value, float low, float high, const char* format, float width, float speed) {
    const MonoScope mono;
    ImGui::SetNextItemWidth(width > 0.0f ? width : width < 0.0f ? ImGui::CalcItemWidth() : metrics().numberField);
    return ImGui::DragFloat(id, value, speed > 0.0f ? speed : (high - low) / 300.0f, low, high, format, ImGuiSliderFlags_AlwaysClamp);
}

bool number(const char* id, int* value, int low, int high, const char* format, float width) {
    const MonoScope mono;
    ImGui::SetNextItemWidth(width > 0.0f ? width : width < 0.0f ? ImGui::CalcItemWidth() : metrics().numberField);
    return ImGui::DragInt(id, value, std::max(0.05f, static_cast<float>(std::min(high - low, 3000)) / 300.0f), low, high, format,
                          ImGuiSliderFlags_AlwaysClamp);
}

namespace {

template <typename Field>
bool inTheMiddle(const char* id, const Field& field) {
    const MonoScope mono;
    const bool typing = ImGui::GetActiveID() == ImGui::GetID(id);
    if (!typing) { // the field's own words start at its left: they are drawn here instead
        ImGui::PushStyleColor(ImGuiCol_Text, 0);
    }
    const auto [changed, text] = field();
    if (!typing) {
        ImGui::PopStyleColor();
        if (!ImGui::IsItemActive()) {
            const ImVec2 a = ImGui::GetItemRectMin();
            const ImVec2 b = ImGui::GetItemRectMax();
            const float pad = ImGui::GetStyle().FramePadding.x;
            const float wide = ImGui::CalcTextSize(text.c_str()).x;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->PushClipRect(ImVec2(a.x + 2.0f, a.y), ImVec2(b.x - 2.0f, b.y), true);
            textAt(dl, std::max(a.x + std::min(pad, 4.0f), std::round((a.x + b.x - wide) * 0.5f)), (a.y + b.y) * 0.5f, text, ImGui::GetColorU32(ImGuiCol_Text));
            dl->PopClipRect();
        }
    }
    return changed;
}

} // namespace

bool typed(const char* id, int* value, ImGuiInputTextFlags flags) {
    return inTheMiddle(id, [&] {
        const bool changed = ImGui::InputInt(id, value, 0, 0, flags);
        return std::pair{changed, std::to_string(*value)};
    });
}

bool typedPair(const char* label, int* values) {
    bool changed = false;
    ImGui::BeginGroup();
    ImGui::PushID(label);
    ImGui::PushMultiItemsWidths(2, ImGui::CalcItemWidth());
    for (int i = 0; i < 2; ++i) {
        ImGui::PushID(i);
        if (i > 0) {
            ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
        }
        changed = typed("", &values[i]) || changed;
        ImGui::PopID();
        ImGui::PopItemWidth();
    }
    ImGui::PopID();
    if (const std::string_view words = shownPart(label); !words.empty()) {
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
        ImGui::TextUnformatted(words.data(), words.data() + words.size());
    }
    ImGui::EndGroup();
    return changed;
}

bool typed(const char* id, double* value, const char* format, ImGuiInputTextFlags flags) {
    return inTheMiddle(id, [&] {
        const bool changed = ImGui::InputDouble(id, value, 0.0, 0.0, format, flags);
        std::array<char, 64> text{};
        ImFormatString(text.data(), text.size(), format, *value);
        return std::pair{changed, std::string(text.data())};
    });
}

bool numbers(const char* id, float* values, int count, float low, float high, const char* format, float speed) {
    const MonoScope mono;
    return ImGui::DragScalarN(id, ImGuiDataType_Float, values, count, speed, &low, &high, format, ImGuiSliderFlags_AlwaysClamp);
}

bool colour(const char* id, float* rgba, bool alpha, float most) {
    const float room = ImGui::CalcItemWidth();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float inner = style.ItemInnerSpacing.x;
    const float square = ImGui::GetFrameHeight();
    const int parts = alpha ? 4 : 3;
    const MonoScope mono;
    // Six digits cannot hold a colour brighter than white: they say its hue, and how many times as bright it is comes after.
    const float times = most > 1.0f ? std::max(1.0f, std::max({rgba[0], rgba[1], rgba[2]})) : 1.0f;
    const float digits = ImGui::CalcTextSize(alpha ? "#00000000" : "#000000").x + 2.0f * style.FramePadding.x;
    const float timesWidth = ImGui::CalcTextSize("x0.00").x + 8.0f;
    const bool showDigits = room >= digits + inner + square;
    const bool showTimes = times > 1.0f && room >= digits + timesWidth + 2.0f * inner + square;
    bool changed = false;
    ImGui::BeginGroup();
    ImGui::PushID(id);
    if (showDigits) {
        std::array<float, 4> hue{0.0f, 0.0f, 0.0f, alpha ? rgba[3] : 1.0f};
        for (std::size_t i = 0; i < 3; ++i) {
            hue[i] = rgba[i] / times;
        }
        const ImGuiColorEditFlags look = ImGuiColorEditFlags_DisplayHex | ImGuiColorEditFlags_NoSmallPreview | ImGuiColorEditFlags_NoPicker |
                                         ImGuiColorEditFlags_NoOptions | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoDragDrop;
        ImGui::SetNextItemWidth(room - square - inner - (showTimes ? timesWidth + inner : 0.0f));
        if (alpha ? ImGui::ColorEdit4("##hex", hue.data(), look) : ImGui::ColorEdit3("##hex", hue.data(), look)) {
            for (std::size_t i = 0; i < 3; ++i) {
                rgba[i] = hue[i] * times;
            }
            if (alpha) {
                rgba[3] = hue[3];
            }
            changed = true;
        }
        ImGui::SameLine(0.0f, inner);
    }
    if (showTimes) {
        float now = times;
        ImGui::SetNextItemWidth(timesWidth);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, style.FramePadding.y));
        if (ImGui::DragFloat("##times", &now, 0.01f, 1.0f, most, "x%.3g", ImGuiSliderFlags_AlwaysClamp)) {
            for (std::size_t i = 0; i < 3; ++i) {
                rgba[i] *= now / times;
            }
            changed = true;
        }
        ImGui::PopStyleVar();
        ImGui::SameLine(0.0f, inner);
    }
    const ImGuiColorEditFlags range = most > 1.0f ? ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR : ImGuiColorEditFlags_None;
    std::array<float, 4> shown{rgba[0], rgba[1], rgba[2], alpha ? rgba[3] : 1.0f};
    if (ImGui::ColorButton("##swatch", ImVec4(shown[0], shown[1], shown[2], shown[3]),
                           range | (alpha ? ImGuiColorEditFlags_AlphaPreviewHalf : ImGuiColorEditFlags_NoAlpha), ImVec2(square, square))) {
        ImGui::OpenPopup("picker");
    }
    if (ImGui::BeginPopup("picker")) {
        ImGui::SetNextItemWidth(square * 12.0f);
        if (ImGui::ColorPicker4("##picker", shown.data(), range | (alpha ? ImGuiColorEditFlags_AlphaBar : ImGuiColorEditFlags_NoAlpha))) {
            std::copy_n(shown.begin(), parts, rgba);
            changed = true;
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
    ImGui::EndGroup();
    return changed;
}

namespace {

// A tick box, or a round mark, with its words after it. True when it was pressed.
bool mark(const char* label, bool on, bool round) {
    const Palette& p = palette();
    const float box = 16.0f;
    const float h = ImGui::GetFrameHeight();
    const std::string_view words = shownPart(label);
    const float w = box + (words.empty() ? 0.0f : kInner + textWidth(words));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(label, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    // Words after it on the same line sit on its own words' line.
    ImGuiWindow* line = ImGui::GetCurrentWindow();
    line->DC.PrevLineTextBaseOffset = std::max(line->DC.PrevLineTextBaseOffset, ImGui::GetStyle().FramePadding.y);
    const bool shown = pressed && !round ? !on : on || pressed;
    const ImVec2 a(at.x, std::round(at.y + (h - box) * 0.5f));
    const ImVec2 b(a.x + box, a.y + box);
    const ImVec2 mid((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    const float corner = round ? box * 0.5f : metrics().radiusMark;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, ink(ImGui::IsItemHovered() ? p.hover : p.control), corner);
    dl->AddRect(a, b, ink(p.border), corner);
    ImGui::RenderNavCursor(ImRect(a, b), ImGui::GetItemID());
    if (shown && round) {
        dl->AddCircleFilled(mid, 4.0f, ink(p.accent));
    } else if (shown) {
        markAt(dl, mid, icon::kCheck, ink(p.accent));
    }
    textAt(dl, b.x + kInner, at.y + h * 0.5f, words, ink(p.text));
    [[maybe_unused]] ImGuiContext& g = *GImGui;
    IMGUI_TEST_ENGINE_ITEM_INFO(ImGui::GetItemID(), label,
                                g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Checkable |
                                    (shown ? ImGuiItemStatusFlags_Checked : 0));
    return pressed;
}

} // namespace

bool check(const char* label, bool* on) {
    const bool pressed = mark(label, *on, false);
    if (pressed) {
        *on = !*on;
        ImGui::MarkItemEdited(ImGui::GetItemID());
    }
    return pressed;
}

bool radio(const char* label, bool on) { return mark(label, on, true); }

constexpr float kComboMark = 24.0f; // the arrow's room at the end

float comboWidth(std::span<const char* const> items) {
    float wide = 0.0f;
    for (const char* words : items) {
        wide = std::max(wide, textWidth(words));
    }
    return std::ceil(wide + ImGui::GetStyle().FramePadding.x + kComboMark) + 1.0f;
}

bool beginCombo(const char* id, std::string_view preview, ImGuiComboFlags flags) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::CalcItemWidth();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 mark = ink(palette().textMuted);
    const float h = ImGui::GetFrameHeight();
    const std::string shown = ellipsize(preview, std::max(1.0f, width - ImGui::GetStyle().FramePadding.x - kComboMark), textWidth);
    [[maybe_unused]] ImGuiContext& g = *GImGui;
    [[maybe_unused]] const ImGuiID item = ImGui::GetID(id);
    const bool open = ImGui::BeginCombo(id, shown.c_str(), flags | ImGuiComboFlags_NoArrowButton);
    // BeginCombo gives the tests its place and no name.
    IMGUI_TEST_ENGINE_ITEM_INFO(item, id, open ? ImGuiItemStatusFlags_Openable | ImGuiItemStatusFlags_Opened : ImGuiItemStatusFlags_Openable);
    markAt(dl, ImVec2(at.x + width - 13.0f, at.y + h * 0.5f), icon::kChevronDown, mark);
    return open;
}

namespace {

// The line and the handle of a slider, `track` wide.
bool sliderTrack(const char* id, float* value, float low, float high, const char* format, ImGuiSliderFlags flags, float track) {
    const Palette& p = palette();
    ImGuiContext& g = *GImGui;
    bool changed = false;
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    const ImGuiID item = w->GetID(id);
    const ImRect box(w->DC.CursorPos, ImVec2(w->DC.CursorPos.x + track, w->DC.CursorPos.y + ImGui::GetFrameHeight()));
    ImGui::ItemSize(box, ImGui::GetStyle().FramePadding.y);
    if (!ImGui::ItemAdd(box, item)) {
        return false;
    }
    const bool hot = ImGui::ItemHoverable(box, item, g.LastItemData.ItemFlags);
    const bool clicked = hot && ImGui::IsMouseClicked(ImGuiMouseButton_Left, ImGuiInputFlags_None, item);
    if (clicked || g.NavActivateId == item) {
        if (clicked) {
            ImGui::SetKeyOwner(ImGuiKey_MouseLeft, item);
        }
        ImGui::SetActiveID(item, w);
        ImGui::SetFocusID(item, w);
        ImGui::FocusWindow(w);
        g.ActiveIdUsingNavDirMask |= (1U << ImGuiDir_Left) | (1U << ImGuiDir_Right);
    }
    ImRect grab;
    ImGui::RenderNavCursor(box, item);
    changed = ImGui::SliderBehavior(box, item, ImGuiDataType_Float, value, &low, &high, format, flags, &grab);
    if (changed) {
        ImGui::MarkItemEdited(item);
    }
    const float midY = (box.Min.y + box.Max.y) * 0.5f;
    w->DrawList->AddRectFilled(ImVec2(box.Min.x, midY - 2.0f), ImVec2(box.Max.x, midY + 2.0f), ink(p.track), 2.0f);
    const float x = std::round(std::clamp((grab.Min.x + grab.Max.x) * 0.5f, box.Min.x + 4.0f, box.Max.x - 4.0f));
    w->DrawList->AddRectFilled(ImVec2(x - 4.0f, midY - 8.0f), ImVec2(x + 4.0f, midY + 8.0f),
                               ink(hot && g.ActiveId != item ? p.focus : p.accent), metrics().radiusMark);
    IMGUI_TEST_ENGINE_ITEM_INFO(item, id, g.LastItemData.StatusFlags);
    return changed;
}

} // namespace

bool slider(const char* id, float* value, float low, float high, const char* format, ImGuiSliderFlags flags, Reach reach, float numberWidth) {
    const Metrics& m = metrics();
    const float spacing = numberWidth > 0.0f ? m.itemInnerX : m.itemSpacingX;
    const float width = ImGui::CalcItemWidth();
    const float number = std::min(numberWidth > 0.0f ? numberWidth : m.numberField, width * 0.5f);
    ImGui::BeginGroup();
    bool changed = sliderTrack(id, value, low, high, format, flags, std::max(16.0f, width - number - spacing));
    ImGui::SameLine(0.0f, spacing);
    ImGui::PushID(id);
    {
        MonoScope mono;
        ImGui::SetNextItemWidth(number);
        const bool further = reach.high > reach.low;
        changed = ImGui::DragFloat("##number", value, (high - low) / 300.0f, further ? reach.low : low, further ? reach.high : high, format,
                                   flags | ImGuiSliderFlags_AlwaysClamp) || changed;
    }
    ImGui::PopID();
    ImGui::EndGroup();
    return changed;
}

bool stops(const char* id, int* value, std::span<const char* const> names) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::CalcItemWidth();
    const float last = static_cast<float>(names.size() - 1);
    float v = static_cast<float>(*value);
    ImGui::BeginGroup();
    bool changed = sliderTrack(id, &v, 0.0f, last, "%.0f", ImGuiSliderFlags_NoInput, width);
    const int now = std::clamp(static_cast<int>(std::lround(v)), 0, static_cast<int>(names.size()) - 1);
    changed = changed && now != *value;
    *value = now;
    ImGui::PushFont(uiFont(), metrics().fontCaption);
    const float line = ImGui::GetTextLineHeight();
    const float midY = at.y + ImGui::GetFrameHeight() + line * 0.5f;
    for (std::size_t i = 0; i < names.size(); ++i) { // the first at the left end, the last at the right, the others in the middle
        const float part = last > 0.0f ? static_cast<float>(i) / last : 0.0f;
        textAt(ImGui::GetWindowDrawList(), at.x + width * part - textWidth(names[i]) * part, midY, names[i], ink(palette().textMuted));
    }
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(at.x, midY - line * 0.5f));
    ImGui::Dummy(ImVec2(width, line));
    ImGui::EndGroup();
    return changed;
}

void meter(float fraction, std::string_view number, ImU32 colour) {
    const ReadingScope reading;
    const Metrics& m = metrics();
    const Palette& p = palette();
    const float width = ImGui::CalcItemWidth();
    const float h = ImGui::GetFrameHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float room = number.empty() ? 0.0f : m.numberField + m.itemSpacingX;
    const float bar = std::max(16.0f, width - room);
    ImGui::Dummy(ImVec2(width, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float top = at.y + (h - 8.0f) * 0.5f;
    dl->AddRectFilled(ImVec2(at.x, top), ImVec2(at.x + bar, top + 8.0f), ink(p.track), m.radiusMark);
    const float filled = std::clamp(fraction, 0.0f, 1.0f) * bar;
    if (filled >= 0.5f) {
        dl->AddRectFilled(ImVec2(at.x, top), ImVec2(at.x + filled, top + 8.0f), ink(colour != 0 ? colour : p.accentMuted),
                          m.radiusMark);
    }
    if (!number.empty()) {
        MonoScope mono;
        textAt(dl, at.x + width - textWidth(number), at.y + h * 0.5f, number, ink(p.text));
    }
}

int listRow(const char* id, const ListRow& row, std::span<const RowMark> marks) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = std::max(40.0f, ImGui::GetContentRegionAvail().x);
    const float side = m.valueAction;
    const float gapX = 4.0f;
    float markRoom = 0.0f;
    for (const RowMark& k : marks) {
        markRoom += k.gate.visible() ? side + gapX : 0.0f;
    }
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!row.first) {
        dl->AddLine(at, ImVec2(at.x + width, at.y), ink(p.line));
    }
    int out = -1;
    ImGui::PushID(id);
    const float body = std::max(20.0f, width - markRoom);
    const float tick = row.ticked != nullptr ? 16.0f + 8.0f : 0.0f;
    if (tick > 0.0f) { // behind the row's own ground, drawn after it
        ImGui::SetCursorScreenPos(ImVec2(at.x + tick, at.y));
    }
    const std::string named = std::string(row.name) + "###row"; // its name, for what asks for a row by it; the id is the same
    if (ImGui::InvisibleButton(named.c_str(), ImVec2(std::max(20.0f, body - tick), m.listRow), ImGuiButtonFlags_EnableNav)) {
        out = kRowPressed;
    }
    const ImGuiLastItemData line = GImGui->LastItemData;
    const bool hot = ImGui::IsItemHovered();
    if (row.tooltip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", row.tooltip);
    }
    if (row.chosen || hot) {
        dl->AddRectFilled(ImVec2(at.x - 6.0f, at.y + 1.0f), ImVec2(at.x + width + 6.0f, at.y + m.listRow),
                          ink(row.chosen ? p.selected : p.raised), m.radiusMark);
    }
    ImGui::RenderNavCursor(ImRect(at, ImVec2(at.x + body, at.y + m.listRow)), ImGui::GetItemID());
    const float midY = at.y + m.listRow * 0.5f;
    float x = at.x + tick;
    if (row.ticked != nullptr) {
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + (m.listRow - ImGui::GetFrameHeight()) * 0.5f));
        if (check("##ticked", row.ticked)) {
            out = kRowTicked;
        }
    }
    std::optional<ReadingScope> reading(std::in_place);
    if (row.icon != nullptr) {
        markAt(dl, ImVec2(x + kMark * 0.5f, midY), row.icon, ink(p.textMuted));
        x += kMark + 8.0f;
    }
    if (row.number > 0) {
        MonoScope mono;
        textAt(dl, x, midY, std::to_string(row.number), ink(p.textMuted));
        x += 20.0f;
    }
    float right = at.x + body - (markRoom > 0.0f ? 6.0f : 0.0f);
    if (!row.detail.empty() && right - x > 120.0f) {
        const bool alarm = row.detailTone == Tone::Warning || row.detailTone == Tone::Bad;
        const ImU32 colour = ink(toneColour(row.detailTone == Tone::Plain ? Tone::Muted : row.detailTone));
        const std::string shown = ellipsize(row.detail, std::max(1.0f, (right - x) * 0.6f), textWidth);
        right -= textWidth(shown);
        textAt(dl, right, midY, shown, colour);
        if (alarm) {
            right -= kMark + 6.0f;
            markAt(dl, ImVec2(right + kMark * 0.5f, midY), icon::kWarning, colour, 14.0f);
        }
        right -= 8.0f;
    }
    textAt(dl, x, midY, ellipsize(row.name, std::max(1.0f, right - x), textWidth), ink(toneColour(row.tone)));
    reading.reset(); // its buttons are as faint as the card's lock makes them
    float markX = at.x + body + gapX;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        const RowMark& k = marks[i];
        if (!k.gate.visible()) {
            continue;
        }
        ImGui::SetCursorScreenPos(ImVec2(markX, at.y + (m.listRow - side) * 0.5f));
        if (iconButton(k.id, k.glyph, k.tooltip, k.gate, k.ink != 0 ? k.ink : p.textMuted)) {
            out = static_cast<int>(i);
        }
        markX += side + gapX;
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(width, std::max(1.0f, m.listRow - spacing)));
    GImGui->LastItemData = line;
    return out;
}

bool beginRows(const char* id, float most) {
    const float out = 6.0f; // the ground of a chosen row goes this far past the row
    const float width = ImGui::GetContentRegionAvail().x + 2.0f * out;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() - out);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(out, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(std::numeric_limits<float>::max(), most));
    const bool open = ImGui::BeginChild(id, ImVec2(width, 0.0f), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    return open;
}

void headersRow() {
    ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TableHeadersRow();
    ImGui::PopStyleColor(2);
    // No lines between the names, but while the pointer is on a column's edge or moves it.
    if (ImGuiTable* table = ImGui::GetCurrentTable(); table->HoveredColumnBorder == -1 && table->ResizedColumn == -1) {
        table->Flags &= ~ImGuiTableFlags_BordersInnerV;
    }
}

} // namespace avgen::ui::kit
