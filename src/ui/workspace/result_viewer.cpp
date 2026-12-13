#include "ui/workspace/result_viewer.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_compose_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

ImVec2 toIm(float x, float y) { return ImVec2(x, y); }

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

std::string shortHash(const std::string& sha) { return sha.size() > 8 ? sha.substr(0, 8) : sha; }

// A caption chip drawn on the image: a translucent plate with text; `rightAlign` anchors it to the pane's right edge.
void caption(ImDrawList& dl, const ViewRect& pane, const std::string& text, ImU32 colour, bool top, bool rightAlign,
             float inset) {
    const Palette& p = palette();
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    const float padX = 6.0f;
    const float padY = 3.0f;
    const float w = sz.x + padX * 2.0f;
    const float h = sz.y + padY * 2.0f;
    const float x = rightAlign ? pane.x + pane.w - w - inset : pane.x + inset;
    const float y = top ? pane.y + inset : pane.y + pane.h - h - inset;
    dl.AddRectFilled(toIm(x, y), toIm(x + w, y + h), withAlpha(p.ground, 0.82f), 3.0f);
    dl.AddText(toIm(x + padX, y + padY), colour, text.c_str());
}

} // namespace

void ResultViewer::picker(const char* id, const char* label, const std::vector<ResultGroup>& groups,
                          const std::string& current, bool isA) {
    const ResultCard* now = findCard(groups, current);
    const std::string preview = now != nullptr ? cardLabel(*now) : std::string("(none)");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(168.0f);
    if (ImGui::BeginCombo(id, preview.c_str())) {
        if (!isA && ImGui::Selectable("(none)", current.empty())) {
            pickB(state_, {});
        }
        for (const ResultCard* c : pickable(groups)) {
            std::string text = cardLabel(*c);
            if (c->older) {
                text += "  (older version)";
            }
            ImGui::PushID(c->job.c_str());
            if (ImGui::Selectable(text.c_str(), c->job == current)) {
                if (isA) {
                    pickA(state_, c->job);
                } else {
                    pickB(state_, c->job);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
}

void ResultViewer::drawToolbar(const std::vector<ResultGroup>& groups, float width) {
    (void)width;
    const bool hasB = !state_.b.empty() && !state_.a.empty();
    const ViewMode now = effectiveMode(state_);
    static const char* tips[] = {"Show A alone", "A on the left of the divider, B on the right; drag the divider",
                                 "A and B next to each other", "A and B in place; Space toggles"};
    const kit::Segment segments[] = {
        {"Single", true, true, nullptr, tips[0]},
        {"A|B wipe", hasB, true, "Pick a B result to compare against.", tips[1]},
        {"Side by side", hasB, true, "Pick a B result to compare against.", tips[2]},
        {"Flip", hasB, true, "Pick a B result to compare against.", tips[3]},
    };
    const int clicked = kit::segmented("##mode", segments, 4, static_cast<int>(now));
    if (clicked >= 0) {
        if (clicked == static_cast<int>(ViewMode::Flip) && now == ViewMode::Flip) {
            toggleFlip(state_);
        } else {
            setMode(state_, static_cast<ViewMode>(clicked));
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Fit")) {
        state_.view = {};
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Fit the picture (F)");
    }
    ImGui::SameLine();
    if (ImGui::Button("1:1")) {
        oneToOneView();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("One picture pixel to one screen pixel (1)");
    }
    ImGui::SameLine();
    // The zoom is a reading, not a value to copy: the body face (R2), on the buttons' baseline (R1).
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(fmt::format("{:.0f}%", state_.view.zoom * 100.0f).c_str());
    ImGui::PopStyleColor();

    picker("##a", "A", groups, state_.a, true);
    ImGui::SameLine();
    ImGui::BeginDisabled(!hasB);
    if (ImGui::Button("Swap")) {
        swapAB(state_);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Swap A and B");
    }
    ImGui::SameLine();
    picker("##b", "B", groups, state_.b, false);
    // ADR-2650: how to note, where the person looks for it (there is no Note button to find).
    const char* hint = "Click to pin a note \xc2\xb7 drag to box \xc2\xb7 right-drag pans";
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(hint).x) {
        ImGui::NewLine();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(hint);
    ImGui::PopStyleColor();
}

void ResultViewer::oneToOneView() {
    if (panes_.empty() || panes_.front().sourceWidth == 0) {
        return;
    }
    const ViewerPane& a = panes_.front();
    state_.view = oneToOne(a.pane, a.image.w / std::max(state_.view.zoom, 0.0001f),
                           a.image.h / std::max(state_.view.zoom, 0.0001f), static_cast<float>(a.sourceWidth));
}

void ResultViewer::drawPane(ImDrawList& dl, const ViewRect& pane, const ViewRect& visible, const ResultCard* card,
                            char role, bool rightAlign) {
    const Palette& p = palette();
    ViewerPane info;
    info.role = role;
    info.card = card;
    info.pane = visible;
    info.marking = marking_;
    info.hovered = hovered_;
    if (card == nullptr) {
        panes_.push_back(info);
        return;
    }
    kit::ImageCache::Image img;
    if (images != nullptr && !card->image.empty() && card->present) {
        img = images->get(card->image, card->imageHash);
    }
    info.sourceWidth = img.sourceWidth;
    info.sourceHeight = img.sourceHeight;
    std::string message;
    if (!card->present) {
        message = "The file was moved or deleted.";
    } else if (!img.error.empty()) {
        message = img.error;
    } else if (!img.ready()) {
        message = "Loading...";
    }
    if (img.ready()) {
        info.ready = true;
        info.image = imageRect(pane, static_cast<float>(img.width), static_cast<float>(img.height), state_.view);
        const ImVec2 lo(info.pane.x, info.pane.y);
        const ImVec2 hi(info.pane.x + info.pane.w, info.pane.y + info.pane.h);
        dl.PushClipRect(lo, hi, true);
        dl.AddImage(static_cast<ImTextureID>(img.texture), toIm(info.image.x, info.image.y),
                    toIm(info.image.x + info.image.w, info.image.y + info.image.h), ImVec2(img.u0, img.v0),
                    ImVec2(img.u1, img.v1));
        if (overlay) {
            overlay(dl, info);
        }
        dl.PopClipRect();
    } else {
        info.image = fitRect(pane, 16.0f, 9.0f);
        const ImVec2 sz = ImGui::CalcTextSize(message.c_str());
        dl.AddText(toIm(info.pane.x + (info.pane.w - sz.x) * 0.5f, info.pane.y + (info.pane.h - sz.y) * 0.5f),
                   card->present ? p.textMuted : p.warning, message.c_str());
    }
    // Captions: which result this is, and where it came from; always on the pane's visible part.
    const bool right = rightAlign;
    const ImVec2 lo(info.pane.x, info.pane.y);
    const ImVec2 hi(info.pane.x + info.pane.w, info.pane.y + info.pane.h);
    dl.PushClipRect(lo, hi, true);
    std::string head = fmt::format("{}  {}", role, cardLabel(*card));
    if (const std::string note = cardNote(*card); !note.empty()) {
        head += "  \xc2\xb7  " + note;
    }
    caption(dl, info.pane, head, card->older || !card->present ? p.warning : p.text, true, right, 8.0f);
    std::string facts;
    if (img.sourceWidth > 0) {
        facts = fmt::format("{}x{}", img.sourceWidth, img.sourceHeight);
    }
    for (const std::string& f : {card->tier, card->history, shortHash(card->imageHash)}) {
        if (!f.empty()) {
            facts += (facts.empty() ? "" : "  \xc2\xb7  ") + f;
        }
    }
    if (card->review()) {
        facts = fmt::format("moment {}  \xc2\xb7  {}", card->moment, facts);
    }
    if (!facts.empty()) {
        caption(dl, info.pane, facts, p.textMuted, false, right, 8.0f);
    }
    dl.PopClipRect();
    panes_.push_back(info);
}

void ResultViewer::draw(const std::vector<ResultGroup>& groups, ImVec2 size, const std::string& note) {
    const Palette& p = palette();
    hovered_ = false;
    marking_ = false;
    reconcile(state_, groups);
    if (!ImGui::BeginChild("##viewer", size, ImGuiChildFlags_None,
                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::EndChild();
        return;
    }
    drawToolbar(groups, size.x);
    if (!note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted(note.c_str());
        ImGui::PopStyleColor();
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::InvisibleButton("##stage", ImVec2(std::max(avail.x, 8.0f), std::max(avail.y, 8.0f)),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
                               ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    hovered_ = hovered;
    ImDrawList& dl = *ImGui::GetWindowDrawList();
    const ViewRect stage{at.x, at.y, std::max(avail.x, 8.0f), std::max(avail.y, 8.0f)};
    dl.AddRectFilled(toIm(stage.x, stage.y), toIm(stage.x + stage.w, stage.y + stage.h), p.ground, 4.0f);

    const ResultCard* a = findCard(groups, state_.a);
    const ResultCard* b = findCard(groups, state_.b);
    panes_.clear();
    if (a == nullptr) {
        const char* text = "No stills yet. Review frames and renders appear here as they finish.";
        const ImVec2 sz = ImGui::CalcTextSize(text);
        dl.AddText(toIm(stage.x + (stage.w - sz.x) * 0.5f, stage.y + (stage.h - sz.y) * 0.5f), p.textMuted, text);
        ImGui::EndChild();
        return;
    }
    const ViewMode mode = effectiveMode(state_);
    ViewRect left = stage;
    ViewRect right = stage;
    if (mode == ViewMode::SideBySide) {
        const float gap = 6.0f;
        left.w = std::floor((stage.w - gap) * 0.5f);
        right.x = stage.x + left.w + gap;
        right.w = stage.w - left.w - gap;
    }
    // ---- input, against the geometry as it stands (the last frame's images' sizes) ----
    const ImGuiIO& io = ImGui::GetIO();
    const float divX = stage.x + stage.w * state_.wipe;
    const auto sizeOf = [&](const ResultCard* c) {
        if (images != nullptr && c != nullptr && !c->image.empty() && c->present) {
            const kit::ImageCache::Image i = images->get(c->image, c->imageHash);
            if (i.ready()) {
                return ImVec2(static_cast<float>(i.width), static_cast<float>(i.height));
            }
        }
        return ImVec2(16.0f, 9.0f);
    };
    const auto paneAt = [&](float mx, float my, const ResultCard*& card) -> ViewRect {
        if (mode == ViewMode::SideBySide && right.contains(mx, my)) {
            card = b;
            return right;
        }
        card = mode == ViewMode::Flip && state_.flipB ? b : a;
        return mode == ViewMode::SideBySide ? left : stage;
    };
    // ADR-2650: the left button marks (the notes'), except on the wipe's divider; the right and middle buttons pan.
    const bool wipe = mode == ViewMode::Wipe;
    if (hovered) {
        if (wipe && viewerPress(PointerButton::Left, true, io.MousePos.x, divX, false) == ViewerPress::Divider) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (io.MouseWheel != 0.0f) {
            const ResultCard* card = nullptr;
            const ViewRect pane = paneAt(io.MousePos.x, io.MousePos.y, card);
            const ImVec2 sz = sizeOf(card);
            state_.view = zoomAt(state_.view, pane, sz.x, sz.y, io.MousePos.x, io.MousePos.y,
                                 std::pow(1.15f, io.MouseWheel));
        }
        if (!io.WantTextInput && !io.KeyCtrl && !io.KeySuper && !io.KeyAlt) {
            if (ImGui::IsKeyPressed(ImGuiKey_F, false) && viewerKey(NoteKey::F, false, false) == KeyAction::Fit) {
                state_.view = {};
            }
            if (ImGui::IsKeyPressed(ImGuiKey_1, false) && viewerKey(NoteKey::One, false, false) == KeyAction::OneToOne) {
                oneToOneView();
            }
        }
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        drag_ = viewerPress(PointerButton::Left, wipe, io.MousePos.x, divX, false) == ViewerPress::Divider ? Drag::Divider
                                                                                                         : Drag::None;
        dragButton_ = ImGuiMouseButton_Left;
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Right) || ImGui::IsItemClicked(ImGuiMouseButton_Middle)) {
        drag_ = Drag::Pan;
        dragButton_ = ImGui::IsItemClicked(ImGuiMouseButton_Right) ? ImGuiMouseButton_Right : ImGuiMouseButton_Middle;
    }
    if (drag_ != Drag::None && !ImGui::IsMouseDown(dragButton_)) {
        drag_ = Drag::None;
    }
    if (drag_ == Drag::Divider) {
        state_.wipe = std::clamp((io.MousePos.x - stage.x) / stage.w, 0.02f, 0.98f);
    } else if (drag_ == Drag::Pan && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
        const ResultCard* card = nullptr;
        const ViewRect pane = paneAt(io.MousePos.x, io.MousePos.y, card);
        const ImVec2 sz = sizeOf(card);
        state_.view = panBy(state_.view, pane, sz.x, sz.y, io.MouseDelta.x, io.MouseDelta.y);
    }
    // The notes may take a left press this frame unless it is the divider's (or a pan is under way).
    marking_ = hovered && drag_ == Drag::None &&
               viewerPress(PointerButton::Left, wipe, io.MousePos.x, divX, false) == ViewerPress::Mark;
    // Space flips (never while typing into a field).
    if (mode == ViewMode::Flip && (hovered || ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) &&
        !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
        toggleFlip(state_);
    }

    // ---- drawing ----
    const float wipeX = stage.x + stage.w * state_.wipe;
    switch (mode) {
    case ViewMode::Single:
        drawPane(dl, stage, stage, a, 'A', false);
        break;
    case ViewMode::Flip:
        drawPane(dl, stage, stage, state_.flipB ? b : a, state_.flipB ? 'B' : 'A', false);
        break;
    case ViewMode::SideBySide:
        drawPane(dl, left, left, a, 'A', false);
        drawPane(dl, right, right, b, 'B', false);
        dl.AddRect(toIm(left.x, left.y), toIm(left.x + left.w, left.y + left.h), p.border, 2.0f);
        dl.AddRect(toIm(right.x, right.y), toIm(right.x + right.w, right.y + right.h), p.border, 2.0f);
        break;
    case ViewMode::Wipe: {
        // A shows left of the divider and B right of it; each is the same transform over the whole stage.
        drawPane(dl, stage, ViewRect{stage.x, stage.y, wipeX - stage.x, stage.h}, a, 'A', false);
        drawPane(dl, stage, ViewRect{wipeX, stage.y, stage.x + stage.w - wipeX, stage.h}, b, 'B', true);
        const ImU32 line = withAlpha(0xFFFFFFFF, 0.9f);
        dl.AddLine(toIm(wipeX, stage.y), toIm(wipeX, stage.y + stage.h), line, 2.0f);
        const float cy = stage.y + stage.h * 0.5f;
        dl.AddCircleFilled(toIm(wipeX, cy), 9.0f, p.panel, 20);
        dl.AddCircle(toIm(wipeX, cy), 9.0f, line, 20, 2.0f);
        dl.AddText(toIm(wipeX - 4.0f, cy - 7.0f), p.text, "\xe2\x86\x94");
        break;
    }
    }
    if (mode == ViewMode::Flip) {
        const char* hint = "Space flips A and B";
        const ImVec2 sz = ImGui::CalcTextSize(hint);
        dl.AddText(toIm(stage.x + stage.w - sz.x - 8.0f, stage.y + stage.h - sz.y - 8.0f), p.textMuted, hint);
    }
    ImGui::EndChild();
}

} // namespace avgen::ui::workspace
