#include "ui/kit/text_flow.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <unordered_map>

namespace avgen::ui::kit {

namespace {

float measureFace(FlowFace face, std::string_view s) {
    if (s.empty()) {
        return 0.0f;
    }
    switch (face) {
    case FlowFace::Body: break;
    case FlowFace::Strong: {
        StrongScope strong;
        return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x;
    }
    case FlowFace::Mono: {
        MonoScope mono;
        return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x;
    }
    }
    return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x;
}

const FlowMeasure& measure() {
    static const FlowMeasure m = measureFace;
    return m;
}

FlowMetrics flowMetrics() {
    FlowMetrics m;
    m.lineHeight = ImGui::GetTextLineHeight();
    m.lineGap = 3.0f;
    m.blockGap = metrics().gapGroup - 2.0f;
    m.bulletIndent = ImGui::CalcTextSize("\xe2\x80\xa2 ").x + 6.0f;
    m.codePad = 6.0f;
    return m;
}

std::size_t hashBlocks(const std::vector<FlowBlock>& blocks) {
    std::size_t h = blocks.size();
    const std::hash<std::string> hs;
    for (const FlowBlock& b : blocks) {
        h = h * 131 + static_cast<std::size_t>(b.kind);
        for (const FlowSpan& s : b.spans) {
            h = h * 1000003u ^ hs(s.text);
            h = h * 31 + (s.code ? 1u : 0u) + (s.strong ? 2u : 0u) + (s.gone ? 4u : 0u);
            h = h * 1000003u ^ hs(s.link);
        }
    }
    return h;
}

struct Cached {
    std::size_t hash = 0;
    float width = -1.0f;
    float lineHeight = 0.0f;
    FlowLayout layout;
    int lastFrame = 0;
};
std::unordered_map<std::string, Cached>& cache() {
    static std::unordered_map<std::string, Cached> c;
    return c;
}

const FlowLayout& layoutFor(const std::string& id, const std::vector<FlowBlock>& blocks, float width) {
    auto& map = cache();
    // Drop entries not drawn for a minute of frames, so a long session does not keep every reply's layout.
    const int frame = ImGui::GetFrameCount();
    if (frame % 600 == 0) {
        for (auto it = map.begin(); it != map.end();) {
            it = frame - it->second.lastFrame > 3600 ? map.erase(it) : std::next(it);
        }
    }
    Cached& c = map[id];
    const std::size_t h = hashBlocks(blocks);
    const float lineH = ImGui::GetTextLineHeight();
    if (c.hash != h || c.width != width || c.lineHeight != lineH) {
        c.layout = layoutFlow(blocks, width, flowMetrics(), measure());
        c.hash = h;
        c.width = width;
        c.lineHeight = lineH;
    }
    c.lastFrame = frame;
    return c.layout;
}

struct Selection {
    std::string id;
    std::size_t anchor = 0;
    std::size_t focus = 0;
    std::string text; // the selected text, refreshed while the flow draws (copy works after it scrolls away)
    bool empty() const { return id.empty() || anchor == focus; }
};
Selection& selection() {
    static Selection s;
    return s;
}

std::vector<FlowBlock> paragraph(const std::string& text) {
    FlowBlock b;
    b.spans.push_back({text, false, false});
    return {b};
}

// A linked word (the accent colour, underlined) or a crossed-out one (dimmed, a line through the middle of its
// lower-case letters).
void drawMarked(const FlowLayout& L, std::size_t index, const ImVec2& at, const char* s, const char* e,
                std::vector<FlowDrawnWord>* drawn) {
    const FlowRun& r = L.runs[index];
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = palette();
    const auto draw = [&] {
        const float size = ImGui::GetFontSize();
        const ImU32 ink = r.gone ? p.textMuted : p.accent;
        if (r.code) {
            const float w = ImGui::CalcTextSize(s, e).x;
            dl->AddRectFilled(ImVec2(at.x - 2.0f, at.y - 1.0f), ImVec2(at.x + w + 2.0f, at.y + L.lineHeight + 1.0f),
                              p.raised, 3.0f);
        }
        dl->AddText(at, ink, s, e);
        // The line runs on over the spaces to the next word of the same name on this row.
        const bool more = index + 1 < L.runs.size() && L.runs[index + 1].y == r.y && L.runs[index + 1].link == r.link &&
                          L.runs[index + 1].gone == r.gone;
        const float x1 = at.x + (more ? r.width : ImGui::CalcTextSize(s, e).x);
        const float thick = std::max(1.0f, std::floor(size / 13.0f + 0.5f));
        ImFontBaked* baked = ImGui::GetFontBaked();
        const ImFontGlyph* x = baked->FindGlyph('x');
        const float strikeY = std::floor(at.y + (x != nullptr ? (x->Y0 + x->Y1) * 0.5f : size * 0.55f));
        const float lineY = r.gone ? strikeY : std::floor(at.y + baked->Ascent + thick + 1.0f);
        dl->AddRectFilled(ImVec2(at.x, lineY), ImVec2(x1, lineY + thick), ink);
        if (drawn != nullptr) {
            drawn->push_back({r.link >= 0 ? L.links[static_cast<std::size_t>(r.link)] : std::string(), r.gone, at.x, at.y,
                              at.x + ImGui::CalcTextSize(s, e).x, at.y + L.lineHeight, r.gone ? strikeY : 0.0f});
        }
    };
    if (r.face == FlowFace::Mono) {
        MonoScope mono;
        draw();
    } else if (r.face == FlowFace::Strong) {
        StrongScope strong;
        draw();
    } else {
        draw();
    }
}

} // namespace

bool textFlowHasSelection() { return !selection().empty(); }
void clearTextFlowSelection() { selection() = {}; }

float textFlowHeight(const std::string& id, const std::vector<FlowBlock>& blocks, float width) {
    return layoutFor(id, blocks, width).height;
}

void textFlow(const std::string& id, const std::string& text, float width, ImU32 colour, const std::string* whole) {
    textFlow(id, paragraph(text), width, colour, whole);
}

std::string textFlow(const std::string& id, const std::vector<FlowBlock>& blocks, float width, ImU32 colour,
                     const std::string* whole, std::vector<FlowDrawnWord>* drawn) {
    std::string clicked;
    if (blocks.empty()) {
        return clicked;
    }
    const FlowLayout& L = layoutFor(id, blocks, width);
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float h = std::max(L.height, ImGui::GetTextLineHeight());

    // The hit area. An invisible button takes the press and the drag; the wheel still reaches the parent.
    ImGui::PushID(id.c_str());
    ImGui::InvisibleButton("##flow", ImVec2(std::max(1.0f, width), h), ImGuiButtonFlags_MouseButtonLeft);
    const bool hovered = ImGui::IsItemHovered();
    // The link under a point, if any.
    const auto linkAt = [&](const ImVec2& at) {
        for (const FlowRun& r : L.runs) {
            const float x = at.x - origin.x;
            const float y = at.y - origin.y;
            if (r.link >= 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + L.lineHeight) {
                return r.link;
            }
        }
        return -1;
    };
    const int over = hovered ? linkAt(ImGui::GetMousePos()) : -1;
    if (hovered) {
        ImGui::SetMouseCursor(over >= 0 ? ImGuiMouseCursor_Hand : ImGuiMouseCursor_TextInput);
    }
    Selection& sel = selection();
    const ImGuiIO& io = ImGui::GetIO();
    const auto hit = [&] {
        const ImVec2 m = ImGui::GetMousePos();
        return hitTest(L, m.x - origin.x, m.y - origin.y, measure());
    };
    if (ImGui::IsItemActivated()) {
        const std::size_t at = hit();
        const int clicks = io.MouseClickedCount[ImGuiMouseButton_Left];
        if (clicks >= 3) {
            const auto [a, b] = blockAt(L, at);
            sel = {id, a, b, {}};
        } else if (clicks == 2) {
            const auto [a, b] = wordAt(L, at);
            sel = {id, a, b, {}};
        } else if (io.KeyShift && sel.id == id) {
            sel.focus = at;
        } else {
            sel = {id, at, at, {}};
        }
    } else if (ImGui::IsItemActive() && sel.id == id && io.MouseClickedCount[ImGuiMouseButton_Left] <= 1 &&
               ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
        sel.focus = hit();
        // Auto-scroll the parent when the drag leaves it.
        const float my = ImGui::GetMousePos().y;
        const float top = ImGui::GetWindowPos().y;
        const float bottom = top + ImGui::GetWindowHeight();
        if (my < top + 8.0f) {
            ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - 12.0f));
        } else if (my > bottom - 8.0f) {
            ImGui::SetScrollY(std::min(ImGui::GetScrollMaxY(), ImGui::GetScrollY() + 12.0f));
        }
    }
    // A click on a link: released where it was pressed, without a drag (a drag selects, as anywhere in the text).
    if (hovered && over >= 0 && ImGui::IsItemDeactivated()) {
        const ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
        if (io.MouseClickedCount[ImGuiMouseButton_Left] <= 1 && std::abs(drag.x) < 4.0f && std::abs(drag.y) < 4.0f &&
            linkAt(io.MouseClickedPos[ImGuiMouseButton_Left]) == over) {
            clicked = L.links[static_cast<std::size_t>(over)];
        }
    }
    // A press anywhere else clears this flow's selection (another flow's press replaces it anyway).
    if (sel.id == id && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !hovered && !ImGui::IsPopupOpen("##flowmenu")) {
        sel = {};
    }
    if (hovered && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_A) && !io.WantTextInput) {
        sel = {id, 0, L.text.size(), {}};
    }
    const bool mine = sel.id == id && !sel.empty();
    if (mine) {
        sel.text = rangeText(L, sel.anchor, sel.focus);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C) && !io.WantTextInput) {
            ImGui::SetClipboardText(sel.text.c_str());
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !io.WantTextInput) {
            sel = {};
        }
    }

    // Draw: code backgrounds, the selection, then the text.
    for (const FlowBox& b : L.boxes) {
        dl->AddRectFilled(ImVec2(origin.x + b.x, origin.y + b.y), ImVec2(origin.x + b.x + b.w, origin.y + b.y + b.h),
                          p.raised, 3.0f);
    }
    if (sel.id == id && !sel.empty()) {
        const std::size_t a = std::min(sel.anchor, sel.focus);
        const std::size_t b = std::max(sel.anchor, sel.focus);
        const ImU32 wash = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
        for (const FlowRun& r : L.runs) {
            if (r.end <= a || r.begin >= b) {
                continue;
            }
            const float x0 = caretX(L, r, std::max(a, r.begin), measure());
            const float x1 = caretX(L, r, std::min(b, r.end), measure());
            dl->AddRectFilled(ImVec2(origin.x + x0, origin.y + r.y - 1.0f),
                              ImVec2(origin.x + x1, origin.y + r.y + L.lineHeight + 1.0f), wash);
        }
    }
    for (const FlowMark& m : L.bullets) {
        dl->AddText(ImVec2(origin.x + m.x + 2.0f, origin.y + m.y), p.textMuted, "\xe2\x80\xa2");
    }
    for (std::size_t ri = 0; ri < L.runs.size(); ++ri) {
        const FlowRun& r = L.runs[ri];
        const char* s = L.text.data() + r.begin;
        const char* e = L.text.data() + r.end;
        while (e > s && e[-1] == ' ') {
            --e;
        }
        if (s == e) {
            continue;
        }
        const ImVec2 at(origin.x + r.x, origin.y + r.y);
        if (r.link >= 0 || r.gone) {
            drawMarked(L, ri, at, s, e, drawn);
            continue;
        }
        if (r.face == FlowFace::Mono) {
            MonoScope mono;
            if (r.code) {
                const float w = ImGui::CalcTextSize(s, e).x;
                dl->AddRectFilled(ImVec2(at.x - 2.0f, at.y - 1.0f), ImVec2(at.x + w + 2.0f, at.y + L.lineHeight + 1.0f),
                                  p.raised, 3.0f);
            }
            dl->AddText(at, p.text, s, e);
        } else if (r.face == FlowFace::Strong) {
            StrongScope strong;
            dl->AddText(at, colour, s, e);
        } else {
            dl->AddText(at, colour, s, e);
        }
    }

    // The right-click menu.
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        ImGui::OpenPopup("##flowmenu");
    }
    if (ImGui::BeginPopup("##flowmenu")) {
        const bool any = sel.id == id && !sel.empty();
        if (ImGui::MenuItem("Copy")) {
            const std::string all = rangeText(L, 0, L.text.size());
            ImGui::SetClipboardText(any ? sel.text.c_str() : whole != nullptr ? whole->c_str() : all.c_str());
        }
        if (ImGui::MenuItem("Select All")) {
            sel = {id, 0, L.text.size(), {}};
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return clicked;
}

} // namespace avgen::ui::kit
