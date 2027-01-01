#include "ui/workspace/notes_overlay.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/page.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

ImVec2 at(const CanvasRect& r, double x, double y) {
    return ImVec2(r.x + static_cast<float>(x) * r.width, r.y + static_cast<float>(y) * r.height);
}

void numberDisc(ImDrawList* list, ImVec2 c, float radius, int number, ImU32 fill, ImU32 ring, ImU32 text, bool hollow) {
    if (hollow) {
        list->AddCircle(c, radius, ring, 0, 2.0f);
    } else {
        list->AddCircleFilled(c, radius, fill);
        list->AddCircle(c, radius, ring, 0, 1.5f);
    }
    const kit::StrongScope strong;
    const std::string s = std::to_string(number);
    const ImVec2 sz = ImGui::CalcTextSize(s.c_str());
    kit::textAt(list, c.x - sz.x * 0.5f, c.y, s, hollow ? ring : text);
}

void tag(ImDrawList* list, ImVec2 p, const std::string& text, ImU32 text_colour, ImU32 fill) {
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    list->AddRectFilled(ImVec2(p.x - 4.0f, p.y - 2.0f), ImVec2(p.x + sz.x + 4.0f, p.y + sz.y + 2.0f), fill, 3.0f);
    list->AddText(p, text_colour, text.c_str());
}

} // namespace

NotesOverlayResult drawNotesOverlay(ImDrawList* list, const CanvasRect& image, const std::vector<const Note*>& notes,
                                    const NotesModel& model, const NotesOverlayOptions& o) {
    NotesOverlayResult out;
    if (list == nullptr || !image.valid()) {
        return out;
    }
    const OverPicture dark; // on a picture, in both themes
    const Palette& p = palette();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const ViewRect whole{image.x, image.y, image.width, image.height};
    const ViewRect shows = o.visibleW > 0.0f ? ViewRect{o.visibleX, o.visibleY, o.visibleW, o.visibleH} : whole;
    const bool pointerIn = o.interactive && pointerOnPicture(shows, whole, mouse.x, mouse.y);
    list->PushClipRect(ImVec2(image.x, image.y), ImVec2(image.x + image.width, image.y + image.height), true);
    if (o.visibleW > 0.0f) {
        list->PushClipRect(ImVec2(shows.x, shows.y), ImVec2(shows.x + shows.w, shows.y + shows.h), true);
    }
    float chipX = image.x + 8.0f;
    // Hit-testing wants the topmost (last drawn) note: remember the last one the pointer is on.
    for (const Note* n : notes) {
        if (n == nullptr || !visibleAt(*n, o.time, o.window)) {
            continue;
        }
        const int number = model.numberOf(n->id);
        const bool selected = n->id == o.selectedId;
        const bool dim = n->status == "resolved" || n->status == "sent";
        const NodeLink link = nodeLink(*n, o.nodeExists);
        const float a = dim ? 0.55f : 1.0f;
        const ImU32 fill = withAlpha(n->author == "person" ? p.warning : p.agent, a);
        const ImU32 ring = withAlpha(selected ? p.text : p.ground, selected ? 1.0f : 0.9f);
        const ImU32 textColour = p.ground;
        bool hit = false;
        if (n->kind == "region") {
            const ImVec2 a0 = at(image, n->x, n->y);
            const ImVec2 b0 = at(image, n->x2, n->y2);
            list->AddRectFilled(a0, b0, withAlpha(fill, 0.12f));
            list->AddRect(a0, b0, fill, 0.0f, 0, selected ? 3.0f : 2.0f);
            numberDisc(list, ImVec2(a0.x + o.pinRadius * 0.5f, a0.y - o.pinRadius * 0.2f), o.pinRadius * 0.85f, number, fill,
                       ring, textColour, link == NodeLink::Removed);
            hit = pointerIn && regionHit(whole, *n, o.pinRadius, mouse.x, mouse.y);
            if (selected && link == NodeLink::Snapped) {
                tag(list, ImVec2(a0.x + 4.0f, b0.y + 4.0f), n->node, p.text, withAlpha(p.ground, 0.85f));
            }
        } else if (n->kind == "pin") {
            const ImVec2 c = at(image, n->x, n->y);
            // A stalk to the point, the disc above it: the point itself is the tip.
            list->AddLine(c, ImVec2(c.x, c.y - o.pinRadius), fill, 2.0f);
            list->AddCircleFilled(c, 2.5f, fill);
            numberDisc(list, ImVec2(c.x, c.y - o.pinRadius * 1.6f), o.pinRadius, number, fill, ring, textColour,
                       link == NodeLink::Removed);
            hit = pointerIn && pinHit(whole, *n, o.pinRadius, mouse.x, mouse.y);
            if (selected && link != NodeLink::None) {
                tag(list, ImVec2(c.x + o.pinRadius + 4.0f, c.y - o.pinRadius * 2.4f),
                    link == NodeLink::Snapped ? n->node : std::string("node removed"),
                    link == NodeLink::Snapped ? p.text : p.warning, withAlpha(p.ground, 0.85f));
            }
        } else { // time: a chip on the bottom edge
            const std::string label = fmt::format("{}  {}", number, momentLabel(*n));
            const ImVec2 sz = ImGui::CalcTextSize(label.c_str());
            const ImVec2 a0(chipX, image.y + image.height - sz.y - 12.0f);
            const ImVec2 b0(chipX + sz.x + 12.0f, image.y + image.height - 6.0f);
            list->AddRectFilled(a0, b0, withAlpha(fill, 0.9f), 8.0f);
            list->AddText(ImVec2(a0.x + 6.0f, a0.y + 2.0f), textColour, label.c_str());
            if (selected) {
                list->AddRect(a0, b0, p.text, 8.0f, 0, 1.5f);
            }
            hit = pointerIn && mouse.x >= a0.x && mouse.x <= b0.x && mouse.y >= a0.y && mouse.y <= b0.y;
            chipX = b0.x + 6.0f;
        }
        if (hit) {
            out.hovered = n->id;
        }
    }
    if (o.visibleW > 0.0f) {
        list->PopClipRect();
    }
    list->PopClipRect();
    if (!out.hovered.empty() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        out.clicked = out.hovered;
    }
    if (!out.hovered.empty()) {
        if (const Note* n = model.find(out.hovered)) {
            ui::tooltip("%d  %s\n%s  %s  %s", model.numberOf(n->id), n->text.c_str(), kindLabel(n->kind),
                              nodeLabel(*n, o.nodeExists).c_str(), momentLabel(*n).c_str());
        }
    }
    return out;
}

void drawDraftMark(ImDrawList* list, const CanvasRect& image, const NoteDraft& d, const ViewRect& visible) {
    if (list == nullptr || !image.valid() || (d.kind != "region" && d.kind != "pin")) {
        return;
    }
    const OverPicture dark; // on a picture, in both themes
    const Palette& p = palette();
    list->PushClipRect(ImVec2(image.x, image.y), ImVec2(image.x + image.width, image.y + image.height), true);
    if (visible.w > 0.0f) {
        list->PushClipRect(ImVec2(visible.x, visible.y), ImVec2(visible.x + visible.w, visible.y + visible.h), true);
    }
    if (d.kind == "region") {
        const ImVec2 a0 = at(image, d.x, d.y);
        const ImVec2 b0 = at(image, d.x2, d.y2);
        list->AddRectFilled(a0, b0, withAlpha(p.warning, 0.12f));
        list->AddRect(a0, b0, p.warning, 0.0f, 0, 2.0f);
    } else {
        const ImVec2 c = at(image, d.x, d.y);
        list->AddCircleFilled(c, 3.5f, p.warning);
        list->AddCircle(c, 8.0f, p.warning, 0, 2.0f);
    }
    if (visible.w > 0.0f) {
        list->PopClipRect();
    }
    list->PopClipRect();
}

std::optional<NoteDraft> NoteTool::update(const CanvasRect& image, bool hovered, const std::string& source,
                                          std::optional<double> time) {
    if (!active || !image.valid()) {
        dragging_ = false;
        return std::nullopt;
    }
    if (!dragging_ && hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            dragging_ = true;
            start_ = ImGui::GetIO().MousePos;
        }
    }
    if (!dragging_) {
        return std::nullopt;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        dragging_ = false;
        return std::nullopt;
    }
    const ImVec2 m = ImGui::GetIO().MousePos;
    const OverPicture dark; // on a picture, in both themes
    const Palette& p = palette();
    ImDrawList* list = ImGui::GetWindowDrawList();
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (std::abs(m.x - start_.x) > 5.0f || std::abs(m.y - start_.y) > 5.0f) {
            list->AddRectFilled(start_, m, withAlpha(p.warning, 0.12f));
            list->AddRect(start_, m, p.warning, 0.0f, 0, 2.0f);
        }
        return std::nullopt;
    }
    dragging_ = false;
    const auto u = [&](float x) { return static_cast<double>((x - image.x) / image.width); };
    const auto v = [&](float y) { return static_cast<double>((y - image.y) / image.height); };
    const double minSpan = 6.0 / std::max(1.0f, std::min(image.width, image.height));
    return draftFromGesture(u(start_.x), v(start_.y), u(m.x), v(m.y), minSpan, source, time);
}

} // namespace avgen::ui::workspace
