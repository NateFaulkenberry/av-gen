#include "ui/kit/page_parts.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::kit {

namespace {

// The height of a line of text, and the least of it.
float lineHigh() { return std::max(18.0f, ImGui::GetFontSize() + 2.0f); }
constexpr float kLineGap = 2.0f;
constexpr float kRowPad = 8.0f;
constexpr float kMark = 16.0f;
constexpr ImVec2 kThumb{112.0f, 63.0f};

ImU32 ink(ImU32 colour) { return ImGui::GetColorU32(colour); }

float textWidth(std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }

// The words on a line, cut when there is no room. True when they were cut.
bool lineAt(ImDrawList* dl, float x, float right, float midY, std::string_view text, ImU32 colour) {
    if (text.empty()) {
        return false;
    }
    const std::string shown = ellipsize(text, std::max(1.0f, right - x), textWidth);
    textAt(dl, x, midY, shown, colour);
    return shown.size() != text.size();
}

ButtonLook rowButton(const PageAction& a, ButtonSize size) {
    return {.kind = a.kind, .size = size, .icon = a.icon, .tooltip = a.tooltip, .on = a.on, .width = a.width};
}

float buttonsWidth(std::span<const PageAction> buttons, ButtonSize size, float gapX) {
    float w = 0.0f;
    for (const PageAction& a : buttons) {
        if (a.gate.visible()) {
            w += buttonSize(a.label, rowButton(a, size)).x + (w > 0.0f ? gapX : 0.0f);
        }
    }
    return w;
}

int buttonsAt(float x, float midY, std::span<const PageAction> buttons, ButtonSize size, float gapX) {
    int pressed = -1;
    for (std::size_t i = 0; i < buttons.size(); ++i) {
        const PageAction& a = buttons[i];
        if (!a.gate.visible()) {
            continue;
        }
        const ButtonLook look = rowButton(a, size);
        const ImVec2 box = buttonSize(a.label, look);
        ImGui::SetCursorScreenPos(ImVec2(x, std::round(midY - box.y * 0.5f)));
        if (button(a.label, look, a.gate)) {
            pressed = static_cast<int>(i);
        }
        x += box.x + gapX;
    }
    return pressed;
}

} // namespace

// ---- pictures ----------------------------------------------------------------------------------------------------------

Picture pictureOf(const ImageCache::Image& image, const char* mark) {
    Picture out;
    if (image.ready()) {
        out.texture = static_cast<ImTextureID>(image.texture);
        out.uv0 = ImVec2(image.u0, image.v0);
        out.uv1 = ImVec2(image.u1, image.v1);
        out.aspect = static_cast<float>(image.width) / static_cast<float>(image.height);
    } else if (!image.pending) {
        out.mark = mark;
    }
    return out;
}

void picture(ImDrawList* dl, ImVec2 min, ImVec2 max, const Picture& picture, float rounding, ImDrawFlags corners) {
    const Palette& p = palette();
    dl->AddRectFilled(min, max, ink(p.track), rounding, corners);
    const ImVec2 mid((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
    if (picture.texture == 0) {
        if (picture.mark != nullptr) {
            markAt(dl, mid, picture.mark, ink(p.textDisabled), max.x - min.x > 200.0f ? 26.0f : 18.0f);
        }
        return;
    }
    const float w = max.x - min.x;
    const float h = max.y - min.y;
    const float aspect = picture.aspect > 0.0f ? picture.aspect : w / std::max(h, 1.0f);
    float shownW = std::min(w, h * aspect);
    float shownH = shownW / aspect;
    if (w - shownW < 2.0f && h - shownH < 2.0f) { // a rounding of the same shape: no sliver of ground beside it
        shownW = w;
        shownH = h;
    }
    const ImVec2 a(mid.x - shownW * 0.5f, mid.y - shownH * 0.5f);
    const ImVec2 b(mid.x + shownW * 0.5f, mid.y + shownH * 0.5f);
    dl->AddImageRounded(picture.texture, a, b, picture.uv0, picture.uv1, ink(IM_COL32_WHITE), rounding, corners);
}

// ---- a tall row --------------------------------------------------------------------------------------------------------

int tallRow(const char* id, const TallRow& row, std::span<const RowMark> marks, std::span<const PageAction> buttons) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = std::max(60.0f, ImGui::GetContentRegionAvail().x);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!row.first) {
        dl->AddLine(at, ImVec2(at.x + width, at.y), ink(p.line));
    }
    const float top = at.y + (row.first ? 2.0f : kRowPad);
    const float gapX = 4.0f;
    float marksW = 0.0f;
    for (const RowMark& k : marks) {
        marksW += k.gate.visible() ? m.valueAction + gapX : 0.0f;
    }
    const float buttonsW = buttonsWidth(buttons, ButtonSize::Row, m.gapGroup);
    const float endW = marksW + (buttonsW > 0.0f ? buttonsW + m.gapGroup : 0.0f) + (marksW > 0.0f ? 4.0f : 0.0f);
    const float lead = row.picture != nullptr ? kThumb.x + 12.0f : row.icon != nullptr ? kMark + 10.0f : 0.0f;
    const float x = at.x + lead;
    const float right = at.x + width - endW;
    // Marks sit on the first line over a row's meter, and in the middle of a row that has none.
    const bool central = buttonsW > 0.0f || row.picture != nullptr || row.wraps;
    const float lineRight = central ? right : at.x + width;

    const bool second = !row.under.empty() || row.progress >= 0.0f;
    const float wrap = std::max(40.0f, lineRight - x);
    const float underH = row.wraps && !row.under.empty()
                             ? std::max(lineHigh(), ImGui::CalcTextSize(row.under.data(), row.under.data() + row.under.size(), false, wrap).y)
                             : lineHigh();
    float words = lineHigh() + (second ? kLineGap + underH : 0.0f) + (row.third.empty() && row.thirdEnd.empty() ? 0.0f : kLineGap + lineHigh());
    const float high = std::max({words, row.picture != nullptr ? kThumb.y : 0.0f, buttonsW > 0.0f ? m.fieldHeight : 0.0f});
    const float textTop = top + (high - words) * 0.5f;
    const float midY = top + high * 0.5f;

    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(ImVec2(at.x, top));
    ImGui::Dummy(ImVec2(std::max(1.0f, right - at.x), high));
    const ImGuiLastItemData item = GImGui->LastItemData;
    const bool over = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);

    if (row.picture != nullptr) {
        const ImVec2 a(at.x, std::round(midY - kThumb.y * 0.5f));
        picture(dl, a, ImVec2(a.x + kThumb.x, a.y + kThumb.y), *row.picture, 3.0f);
    } else if (row.icon != nullptr) {
        markAt(dl, ImVec2(at.x + kMark * 0.5f, buttonsW > 0.0f ? midY : textTop + lineHigh() * 0.5f), row.icon, ink(toneColour(row.iconTone)), 15.0f);
    }
    float y = textTop + lineHigh() * 0.5f;
    bool cut = lineAt(dl, x, right, y, row.name, ink(p.text));
    if (second) {
        y += lineHigh() * 0.5f + kLineGap;
        float ux = x;
        if (row.progress >= 0.0f) {
            const float lineY = y + lineHigh() * 0.5f;
            const std::string percent = fmt::format("{}%", static_cast<int>(std::lround(std::clamp(row.progress, 0.0f, 1.0f) * 100.0f)));
            const float percentW = 36.0f;
            const float gap = 10.0f;
            const float said = row.under.empty() ? 0.0f : std::min(textWidth(row.under) + gap, std::max(0.0f, lineRight - x - 60.0f - gap - percentW));
            const float bar = std::max(20.0f, lineRight - x - gap - percentW - said);
            dl->AddRectFilled(ImVec2(x, lineY - 4.0f), ImVec2(x + bar, lineY + 4.0f), ink(p.track), m.radiusMark);
            if (const float filled = std::clamp(row.progress, 0.0f, 1.0f) * bar; filled >= 0.5f) {
                dl->AddRectFilled(ImVec2(x, lineY - 4.0f), ImVec2(x + filled, lineY + 4.0f), ink(p.accentMuted), m.radiusMark);
            }
            {
                const MonoScope mono;
                textAt(dl, x + bar + gap + percentW - textWidth(percent), lineY, percent, ink(p.textMuted));
            }
            ux = x + bar + gap + percentW + gap;
        }
        if (row.wraps && row.progress < 0.0f) {
            const ImVec2 to(ux, y + (lineHigh() - ImGui::GetTextLineHeight()) * 0.5f);
            dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), to, ink(toneColour(row.underTone)), row.under.data(),
                        row.under.data() + row.under.size(), wrap);
            if (GImGui->LogEnabled) {
                ImGui::LogRenderedText(&to, row.under.data(), row.under.data() + row.under.size());
            }
        } else {
            cut = lineAt(dl, ux, lineRight, y + lineHigh() * 0.5f, row.under, ink(toneColour(row.underTone))) || cut;
        }
        y += underH;
    } else {
        y += lineHigh() * 0.5f;
    }
    if (!row.third.empty() || !row.thirdEnd.empty()) {
        y += kLineGap + lineHigh() * 0.5f;
        cut = lineAt(dl, x, lineRight, y, row.third, ink(toneColour(row.thirdTone))) || cut;
        const float from = x + (row.third.empty() ? 0.0f : textWidth(row.third) + 10.0f);
        if (from < lineRight - 12.0f) {
            cut = lineAt(dl, from, lineRight, y, row.thirdEnd, ink(toneColour(row.thirdEndTone))) || cut;
        }
    }
    if (over) {
        if (row.tooltip != nullptr && row.tooltip[0] != '\0') {
            ui::tooltip("%s", row.tooltip);
        } else if (cut) {
            std::string all(row.name);
            for (const std::string_view more : {row.under, row.third, row.thirdEnd}) {
                if (!more.empty()) {
                    all += "\n";
                    all += more;
                }
            }
            ui::tooltipUnformatted(all.c_str());
        }
    }

    int out = -1;
    float ex = right + (marksW > 0.0f ? 4.0f + gapX : m.gapGroup);
    const float marksY = central || !second ? midY : textTop + lineHigh() * 0.5f;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        const RowMark& k = marks[i];
        if (!k.gate.visible()) {
            continue;
        }
        ImGui::SetCursorScreenPos(ImVec2(ex, std::round(marksY - m.valueAction * 0.5f)));
        if (iconButton(k.id, k.glyph, k.tooltip, k.gate, k.ink != 0 ? k.ink : p.textMuted)) {
            out = static_cast<int>(i);
        }
        ex += m.valueAction + gapX;
    }
    if (const int b = buttonsAt(at.x + width - buttonsW, midY, buttons, ButtonSize::Row, m.gapGroup); b >= 0) {
        out = static_cast<int>(marks.size()) + b;
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(width, std::max(1.0f, top - at.y + high + kRowPad - ImGui::GetStyle().ItemSpacing.y)));
    GImGui->LastItemData = item;
    return out;
}

// ---- the wordmark ------------------------------------------------------------------------------------------------------

namespace {

struct Letter {
    int width;
    std::array<const char*, 5> rows;
};
constexpr Letter kA{7, {".XXXXX.", "XX...XX", "XXXXXXX", "XX...XX", "XX...XX"}};
constexpr Letter kV{8, {"XX....XX", "XX....XX", "XX....XX", ".XX..XX.", "..XXXX.."}};
constexpr Letter kG{8, {".XXXXXX.", "XX......", "XX..XXXX", "XX....XX", ".XXXXXX."}};
constexpr Letter kE{7, {"XXXXXXX", "XX.....", "XXXXX..", "XX.....", "XXXXXXX"}};
constexpr Letter kN{8, {"XXX...XX", "XXXX..XX", "XX.XX.XX", "XX..XXXX", "XX...XXX"}};

// The letters' squares, one unit wide and two high, and the edges round them.
struct Shape {
    struct Edge {
        ImVec2 a, b;
    };
    std::vector<ImVec2> cells;
    std::vector<Edge> edges;
    float width = 0.0f;
};

Shape makeShape() {
    std::set<std::pair<int, int>> on;
    int x = 0;
    const auto add = [&](const Letter& l) {
        for (int r = 0; r < 5; ++r) {
            for (int c = 0; c < l.width; ++c) {
                if (l.rows[static_cast<std::size_t>(r)][c] == 'X') {
                    on.insert({x + c, 2 * r});
                    on.insert({x + c, 2 * r + 1});
                }
            }
        }
        x += l.width + 1;
    };
    add(kA);
    add(kV);
    x += 4; // between the two words
    add(kG);
    add(kE);
    add(kN);
    Shape s;
    s.width = static_cast<float>(x - 1);
    for (const auto& [cx, cy] : on) {
        const ImVec2 a(static_cast<float>(cx), static_cast<float>(cy));
        s.cells.push_back(a);
        if (!on.contains({cx, cy - 1})) s.edges.push_back({a, ImVec2(a.x + 1.0f, a.y)});
        if (!on.contains({cx, cy + 1})) s.edges.push_back({ImVec2(a.x, a.y + 1.0f), ImVec2(a.x + 1.0f, a.y + 1.0f)});
        if (!on.contains({cx - 1, cy})) s.edges.push_back({a, ImVec2(a.x, a.y + 1.0f)});
        if (!on.contains({cx + 1, cy})) s.edges.push_back({ImVec2(a.x + 1.0f, a.y), ImVec2(a.x + 1.0f, a.y + 1.0f)});
    }
    return s;
}

struct Stop {
    float at;
    ImVec4 colour;
};
constexpr ImVec4 rgb(int r, int g, int b) {
    return {static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, 1.0f};
}
// The name's own colours, which are no theme's. On a light page its two ends are darker, or they would be lost there.
constexpr std::array<Stop, 6> kOnDark{{{0.0f, rgb(0x00, 0xf0, 0xff)}, {0.2f, rgb(0x00, 0xa8, 0xff)}, {0.38f, rgb(0x6a, 0x5c, 0xff)},
                                       {0.6f, rgb(0xff, 0x5c, 0xff)}, {0.82f, rgb(0xff, 0x9a, 0xb0)}, {1.0f, rgb(0xff, 0xef, 0x80)}}};
constexpr std::array<Stop, 6> kOnLight{{{0.0f, rgb(0x00, 0xa8, 0xc8)}, {0.2f, rgb(0x00, 0x8c, 0xe0)}, {0.38f, rgb(0x5a, 0x4c, 0xf0)},
                                        {0.6f, rgb(0xd8, 0x3c, 0xd8)}, {0.82f, rgb(0xe8, 0x5c, 0x80)}, {1.0f, rgb(0xd0, 0x8c, 0x10)}}};

ImU32 along(const std::array<Stop, 6>& stops, float t, float alpha) {
    t = std::clamp(t, 0.0f, 1.0f);
    std::size_t i = 1;
    while (i + 1 < stops.size() && t > stops[i].at) {
        ++i;
    }
    const float part = (t - stops[i - 1].at) / (stops[i].at - stops[i - 1].at);
    ImVec4 c = ImLerp(stops[i - 1].colour, stops[i].colour, std::clamp(part, 0.0f, 1.0f));
    c.w = alpha;
    return ImGui::GetColorU32(c);
}

} // namespace

void wordmark(float width) {
    static const Shape shape = makeShape();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float unit = width / (shape.width + 1.2f); // the outlines stand out past the letters
    const float pixel = 1.0f / std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f);
    const auto snap = [pixel](float v) { return std::round(v / pixel) * pixel; };
    const ImVec4 ground = ImGui::ColorConvertU32ToFloat4(palette().panel);
    const std::array<Stop, 6>& stops = ground.x + ground.y + ground.z > 1.5f ? kOnLight : kOnDark;
    // The colours run from the top left to the end, 6 units down.
    const float length = shape.width * shape.width + 36.0f;
    const auto colour = [&](float x, float y, float alpha) { return along(stops, (x * shape.width + y * 6.0f) / length, alpha); };
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float stroke = std::max(pixel, 0.18f * unit);
    // Mixed with the page here and drawn solid: the pieces overlap at their ends, and two see-through ones leave dots.
    const auto outline = [&](float x, float y) {
        const ImVec4 full = ImGui::ColorConvertU32ToFloat4(colour(x, y, 1.0f));
        const ImVec4 mixed = ImLerp(ground, full, 0.6f);
        return ImGui::ColorConvertFloat4ToU32(ImVec4(mixed.x, mixed.y, mixed.z, full.w));
    };
    for (const ImVec2 off : {ImVec2(0.8f, 1.2f), ImVec2(0.4f, 0.6f)}) {
        for (const Shape::Edge& e : shape.edges) {
            const ImVec2 a(at.x + (e.a.x + off.x) * unit, at.y + (e.a.y + off.y) * unit);
            const ImVec2 b(at.x + (e.b.x + off.x) * unit, at.y + (e.b.y + off.y) * unit);
            const float half = stroke * 0.5f;
            dl->AddRectFilled(ImVec2(a.x - half, a.y - half), ImVec2(b.x + half, b.y + half), outline(e.a.x, e.a.y));
        }
    }
    for (const ImVec2& c : shape.cells) {
        const ImVec2 a(snap(at.x + c.x * unit), snap(at.y + c.y * unit));
        const ImVec2 b(snap(at.x + (c.x + 1.0f) * unit), snap(at.y + (c.y + 1.0f) * unit));
        dl->AddRectFilledMultiColor(a, b, colour(c.x, c.y, 1.0f), colour(c.x + 1.0f, c.y, 1.0f), colour(c.x + 1.0f, c.y + 1.0f, 1.0f),
                                    colour(c.x, c.y + 1.0f, 1.0f));
    }
    ImGui::Dummy(ImVec2(width, wordmarkHeight(width)));
}

float wordmarkHeight(float width) {
    static const float units = makeShape().width + 1.2f;
    return width / units * 11.4f;
}

// ---- a project's card --------------------------------------------------------------------------------------------------

bool pictureButton(const char* id, float width, const Picture& shown, const char* tooltip) {
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(width, std::round(width * 9.0f / 16.0f));
    const bool pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
    const bool hot = ImGui::IsItemHovered();
    const ImVec2 end(at.x + size.x, at.y + size.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    picture(dl, at, end, shown, 3.0f);
    if (hot) {
        dl->AddRect(at, end, p.accent, 3.0f);
    }
    ImGui::RenderNavCursor(ImRect(at, end), ImGui::GetItemID());
    if (tooltip != nullptr && tooltip[0] != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", tooltip);
    }
    return pressed;
}

float pictureCardHeight(float width) { return std::round(width * 9.0f / 16.0f) + 10.0f + 20.0f + 20.0f + 12.0f; }

int pictureCard(const char* id, float width, const PictureCard& card, std::span<const PageAction> buttons, const session::Gate& gate) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float pictureH = std::round(width * 9.0f / 16.0f);
    const float height = pictureCardHeight(width);
    const ImVec2 end(at.x + width, at.y + height);
    const float pad = 14.0f;
    int out = -1;
    ImGui::SetNextItemAllowOverlap();
    ImGui::BeginDisabled(!gate.enabled());
    if (ImGui::InvisibleButton(id, ImVec2(width, height), ImGuiButtonFlags_EnableNav)) {
        out = kRowPressed;
    }
    ImGui::EndDisabled();
    const ImGuiLastItemData item = GImGui->LastItemData;
    const bool hot = gate.enabled() && ImGui::IsItemHovered();
    if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        gateTooltip(gate);
    } else if (card.tooltip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", card.tooltip);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(at, end, ink(p.card), m.radiusBar);
    picture(dl, at, ImVec2(end.x, at.y + pictureH), card.picture, m.radiusBar, ImDrawFlags_RoundCornersTop);
    dl->AddRect(at, end, ink(hot ? p.accent : p.line), m.radiusBar);
    ImGui::RenderNavCursor(ImRect(at, end), item.ID);

    const float left = at.x + pad;
    const float right = end.x - pad;
    ImGui::PushFont(strongFont(), m.fontHeading + 1.0f);
    lineAt(dl, left, right, at.y + pictureH + 10.0f + 10.0f, card.name, ink(gate.enabled() ? p.text : p.textDisabled));
    ImGui::PopFont();
    const float midY = at.y + pictureH + 30.0f + 10.0f;
    const float gapX = 6.0f;
    const float want = buttonsWidth(buttons, ButtonSize::Foot, gapX);
    const float endW = want + (card.end.empty() ? 0.0f : textWidth(card.end));
    lineAt(dl, left, right - (endW > 0.0f ? endW + 10.0f : 0.0f), midY, card.under, ink(toneColour(card.underTone)));
    textAt(dl, right - endW, midY, card.end, ink(p.textMuted));
    if (!buttons.empty()) {
        if (const int pressed = buttonsAt(right - want, midY, buttons, ButtonSize::Foot, gapX); pressed >= 0) {
            out = pressed;
        }
    }
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(width, height));
    GImGui->LastItemData = item;
    return out;
}

} // namespace avgen::ui::kit
