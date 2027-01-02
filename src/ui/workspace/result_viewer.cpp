#include "ui/workspace/result_viewer.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_compose_logic.hpp"
#include "ui/workspace/notes_overlay.hpp"
#include "ui/workspace/result_card.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <set>

namespace avgen::ui::workspace {

namespace {

ImVec2 toIm(float x, float y) { return ImVec2(x, y); }

// The screen's pixels per point (2 on a Retina screen).
float pixelScale() { return std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f); }

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

ViewRect lastItem() {
    const ImVec2 lo = ImGui::GetItemRectMin();
    const ImVec2 hi = ImGui::GetItemRectMax();
    return {lo.x, lo.y, hi.x - lo.x, hi.y - lo.y};
}

std::string shortHash(const std::string& sha) { return sha.size() > 8 ? sha.substr(0, 8) : sha; }

// A caption chip drawn on the image: a translucent plate with text; `rightAlign` anchors it to the pane's right edge.
// `below` moves it that far from its edge, for a second one there. `role`: the letter A or B before the words. Returns where it was drawn.
ViewRect caption(ImDrawList& dl, const ViewRect& pane, const std::string& text, ImU32 colour, bool top, bool rightAlign,
                 float inset, float below = 0.0f, char role = 0) {
    const Palette& p = palette();
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    const float padX = 8.0f;
    const float letter = role != 0 ? ImGui::CalcTextSize("A").x + 7.0f : 0.0f;
    const float w = sz.x + letter + padX * 2.0f;
    const float h = ImGui::GetTextLineHeight() + 8.0f;
    const float x = rightAlign ? pane.x + pane.w - w - inset : pane.x + inset;
    const float y = top ? pane.y + inset + below : pane.y + pane.h - h - inset - below;
    dl.AddRectFilled(toIm(x, y), toIm(x + w, y + h), withAlpha(p.ground, 0.92f), 4.0f);
    if (role != 0) {
        const kit::StrongScope strong;
        kit::textAt(&dl, x + padX, y + h * 0.5f, std::string_view(&role, 1), role == 'A' ? p.accent : p.agent);
    }
    kit::textAt(&dl, x + padX + letter, y + h * 0.5f, text, colour);
    return {x, y, w, h};
}

// The button on the picture's corner that turns drawing on, and how wide it is with the ground under it.
kit::ButtonLook pencilLook(bool on) {
    return {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .icon = kit::icon::kEdit,
            .tooltip = "Draw on the picture (or hold D). Shift draws an arrow.", .wordless = true, .on = on, .ink = palette().text};
}
float pencilWidth(const kit::ButtonLook& look) {
    const ImVec2 box = kit::buttonSize("Draw", look);
    return box.x + kit::overHeight() - box.y;
}
bool pencilShown(ViewMode mode) { return mode == ViewMode::Single || mode == ViewMode::Flip; }

// The pencil where the pointer is while D is held over the picture: its tip at the pointer, drawn over everything (a
// slanted body in the pen's red with a dark outline); an arrow's pencil carries a small arrowhead at its foot.
void drawPencilCursor(ImDrawList& dl, ImVec2 tip, bool arrow) {
    const ImU32 dark = palette().penOutline;
    const ImU32 red = palette().pen;
    const ImVec2 a(tip.x + 2.0f, tip.y - 2.0f);
    const ImVec2 b(tip.x + 15.0f, tip.y - 15.0f);
    dl.AddLine(a, b, dark, 8.0f);
    dl.AddLine(a, b, red, 5.0f);
    dl.AddCircleFilled(tip, 2.5f, dark);
    dl.AddCircleFilled(tip, 1.5f, red);
    if (arrow) {
        const ImVec2 c(tip.x + 7.0f, tip.y + 9.0f);
        dl.AddTriangleFilled(ImVec2(c.x - 5.0f, c.y - 5.0f), ImVec2(c.x + 5.0f, c.y - 5.0f), ImVec2(c.x, c.y + 3.0f), dark);
    }
}

bool isClipCard(const ResultCard& c) { return c.kind == ResultKind::Clip && !c.video.empty() && c.present; }

// "0:03.20": minutes, then seconds to the hundredth.
std::string clockText(double seconds) {
    const double s = std::max(0.0, seconds);
    const int minutes = static_cast<int>(s / 60.0);
    return fmt::format("{}:{:05.2f}", minutes, s - minutes * 60.0);
}

} // namespace

kit::ClipPlayer* ResultViewer::playerFor(const ResultCard& card) {
    if (!clipSink || !isClipCard(card)) {
        return nullptr;
    }
    auto it = players_.find(card.video);
    if (it == players_.end()) {
        it = players_.emplace(card.video, std::make_unique<kit::ClipPlayer>(card.video, clipSink)).first;
    }
    return it->second.get();
}

kit::ClipPlayer* ResultViewer::clip() const {
    if (clipVideo_.empty()) {
        return nullptr;
    }
    const auto it = players_.find(clipVideo_);
    return it == players_.end() ? nullptr : it->second.get();
}

void ResultViewer::beginFrame() {
    if (!drawn_) {
        // Not on screen: nothing plays that is not seen.
        for (auto& [file, player] : players_) {
            player->pause();
        }
        scrubbing_ = false;
        sound_.stop();
        hush(false);
    }
    drawn_ = false;
}

void ResultViewer::serviceSound(kit::ClipPlayer* active) {
    // Of the song and a clip, the one started last is heard: a clip started over the song silences the song's output
    // while it sounds; the song started over a sounding clip pauses the clip.
    const bool song = songPlaying && songPlaying();
    if (song && !songWasPlaying_ && hushing_ && active != nullptr) {
        active->pause();
    }
    songWasPlaying_ = song;
    const bool audible = soundOn && (!mayBeHeard || mayBeHeard());
    sound_.sync(active, audible, ImGui::GetTime());
    hush(audible && active != nullptr && active->playing() && sound_.makeOutput && sound_.track(active->file()) != nullptr);
}

void ResultViewer::seekClip(const std::string& job, std::uint64_t frame) {
    if (state_.a != job) {
        pickA(state_, job);
    }
    pendingSeek_[job] = frame;
}

const ResultCard* ResultViewer::activeClipCard(const ResultCard* a, const ResultCard* b, ViewMode mode) const {
    if (mode == ViewMode::Flip) {
        const ResultCard* shown = state_.flipB ? b : a;
        return shown != nullptr && isClipCard(*shown) ? shown : nullptr;
    }
    if (a != nullptr && isClipCard(*a)) {
        return a;
    }
    if (mode != ViewMode::Single && b != nullptr && isClipCard(*b)) {
        return b;
    }
    return nullptr;
}

void ResultViewer::picker(const char* id, char role, const std::vector<ResultGroup>& groups, const std::string& current,
                          float width) {
    const bool isA = role == 'A';
    const ResultCard* now = findCard(groups, current);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemWidth(width);
    // The letter leads the preview, in its colour: the spaces are its room.
    const std::string preview = fmt::format("     {}", now != nullptr ? cardLabel(*now) : std::string("Pick a result"));
    const bool open = kit::beginCombo(id, preview);
    {
        ImGuiWindow* under = open ? ImGui::GetCurrentWindow()->ParentWindow : ImGui::GetCurrentWindow();
        const kit::StrongScope strong;
        kit::textAt(under->DrawList, at.x + 9.0f, at.y + ImGui::GetFrameHeight() * 0.5f, std::string_view(&role, 1), isA ? palette().accent : palette().agent);
    }
    if (open) {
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
    if (ImGui::IsItemHovered()) {
        ui::tooltip("%s", isA ? "The result shown as A. Clicking a result below also shows it as A."
                                    : "The result compared against A. Shift-clicking a result below also picks it.");
    }
}

bool ResultViewer::atWork() const {
    if (holds && (holds(state_.a) || holds(state_.b))) {
        return true;
    }
    if (state_.view != ViewTransform{} || personComparing(state_)) {
        return true;
    }
    if (spaceHeld(space_) || spaceHeld(pencil_) || pencilOn_ || drag_ != Drag::None || markLatched_ || drawLatched_ || scrubbing_) {
        return true;
    }
    return std::any_of(players_.begin(), players_.end(), [](const auto& p) {
        return p.second->playing() || (p.second->opened() && p.second->frame() > 0);
    });
}

void ResultViewer::drawControls(const std::vector<ResultGroup>& groups) {
    // One row with the panel's title: how many are shown, and the zoom at its end. While comparing, A and B share the row
    // under it.
    const float high = kit::metrics().pageButton;
    const ImVec2 row = ImGui::GetCursorScreenPos();
    const float lineEnd = ImGui::GetCurrentWindow()->WorkRect.Max.x;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, (high - ImGui::GetFontSize()) * 0.5f));
    static const char* tips[] = {"Show A alone",
                                 "A left of the divider, B right of it: drag the divider",
                                 "A and B next to each other",
                                 "A and B in place: Space flips between them"};
    const kit::Segment segments[] = {
        {"Single", true, true, nullptr, tips[0]},
        {"Wipe", true, true, nullptr, tips[1]},
        {"Side", true, true, nullptr, tips[2]},
        {"Flip", true, true, nullptr, tips[3]},
    };
    const ViewMode stored = state_.mode;
    const int clicked = kit::segmented("##mode", segments, 4, static_cast<int>(stored));
    if (clicked >= 0) {
        if (clicked == static_cast<int>(ViewMode::Flip) && effectiveMode(state_) == ViewMode::Flip) {
            toggleFlip(state_);
        } else {
            setMode(state_, static_cast<ViewMode>(clicked));
        }
    }
    compareRects_ = {};
    // The zoom: a reading that is also the button for Fit and 1:1 (F and 1 on the picture).
    const bool fits = state_.view == ViewTransform{};
    const std::string zoom = fits ? std::string("Fit###zoom") : fmt::format("{:.0f}%###zoom", state_.view.zoom * 100.0f);
    const kit::ButtonLook zoomLook{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::Page, .after = kit::icon::kChevronDown,
                                   .tooltip = "Zoom. The wheel zooms at the pointer, a drag pans; F fits and 1 is 1:1.",
                                   .width = kit::buttonSize("1000%", {.size = kit::ButtonSize::Page, .after = kit::icon::kChevronDown}).x};
    const ImVec2 zoomSize = kit::buttonSize(zoom.c_str(), zoomLook);
    ImGui::SetCursorScreenPos(ImVec2(lineEnd - reserveRight - zoomSize.x, row.y + (high - zoomSize.y) * 0.5f));
    if (kit::button(zoom.c_str(), zoomLook)) {
        ImGui::OpenPopup("##zoom-menu");
    }
    compareRects_.zoom = lastItem();
    if (ImGui::BeginPopup("##zoom-menu")) {
        if (ImGui::MenuItem("Fit", "F")) {
            state_.view = {};
        }
        if (ImGui::MenuItem("1:1", "1")) {
            oneToOneView();
        }
        ImGui::EndPopup();
    }
    const float left = ImGui::GetCurrentWindow()->WorkRect.Min.x; // the pair has the whole width, under the title too
    ImGui::SetCursorScreenPos(ImVec2(left, row.y + high + ImGui::GetStyle().ItemSpacing.y));
    if (state_.mode != ViewMode::Single) {
        ImGui::SetCursorScreenPos(ImVec2(left, row.y + high + kit::metrics().cardGap));
        const float gap = kit::metrics().gapGroup; // on both sides of the swap button
        const kit::ButtonLook swap{.kind = kit::ButtonKind::Quiet, .icon = kit::icon::kSwap, .tooltip = "Swap A and B", .wordless = true};
        const ImVec2 swapSize = kit::buttonSize("##swap", swap);
        const float each = std::max(60.0f, std::floor((lineEnd - left - swapSize.x - gap * 2.0f) * 0.5f));
        picker("##a", 'A', groups, state_.a, each);
        compareRects_.a = lastItem();
        ImGui::SetCursorScreenPos(ImVec2(compareRects_.a.x + compareRects_.a.w + gap, compareRects_.a.y + (high - swapSize.y) * 0.5f));
        const bool hasB = !state_.b.empty() && !state_.a.empty();
        if (kit::button("##swap", swap, hasB ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "Pick a result as B first", {}})) {
            swapAB(state_);
        }
        compareRects_.swap = lastItem();
        ImGui::SetCursorScreenPos(ImVec2(compareRects_.swap.x + compareRects_.swap.w + gap, compareRects_.a.y));
        picker("##b", 'B', groups, state_.b, each);
        compareRects_.b = lastItem();
        ImGui::SetCursorScreenPos(ImVec2(left, compareRects_.a.y + high + ImGui::GetStyle().ItemSpacing.y));
    }
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::PopStyleVar();
}

void ResultViewer::oneToOneView() {
    if (panes_.empty() || panes_.front().sourceWidth == 0) {
        return;
    }
    const ViewerPane& a = panes_.front();
    state_.view = oneToOne(a.frame, a.layout.w, a.layout.h, static_cast<float>(a.sourceWidth), pixelScale());
}

PictureSize ResultViewer::pictureSize(const ResultCard* card) {
    if (card != nullptr && isClipCard(*card)) {
        // Known as soon as the file is open, before its first frame: nothing changes size when the frame arrives.
        if (const auto it = players_.find(card->video); it != players_.end() && it->second->opened()) {
            return {static_cast<float>(it->second->width()), static_cast<float>(it->second->height())};
        }
        return {};
    }
    if (images != nullptr && card != nullptr && !card->image.empty() && card->present) {
        // The file's own size, not the size of the cache's copy of it.
        const kit::ImageCache::Image i = images->get(card->image, card->imageHash);
        return {static_cast<float>(i.sourceWidth), static_cast<float>(i.sourceHeight)};
    }
    return {};
}

PictureSize ResultViewer::layoutFor(const ResultCard* card, const ResultCard* other) {
    const bool comparing = effectiveMode(state_) != ViewMode::Single;
    return layoutSize(pictureSize(card), comparing ? pictureSize(other) : PictureSize{});
}

// Where a picture's name goes: over the picture when the bar above it is high enough for it, else on the picture, never across
// its edge.
ViewRect ResultViewer::captionArea(const ViewRect& pane, const ViewRect& image) {
    const float above = image.y - pane.y;
    if (image.h <= 0.0f || above <= 0.0f || above >= 62.0f) {
        return pane;
    }
    return {pane.x, image.y, pane.w, pane.h - above};
}

void ResultViewer::drawPane(ImDrawList& dl, const ViewRect& pane, const ViewRect& visible, const ResultCard* card,
                            const ResultCard* other, char role, bool rightAlign) {
    const Palette& p = palette();
    ViewerPane info;
    info.role = role;
    info.card = card;
    info.pane = visible;
    info.marking = marking_;
    info.drawing = drawing_;
    info.drawArrow = arrow_;
    if (panes_.empty()) {
        shownJob_ = card != nullptr ? card->job : std::string();
    }
    info.hovered = hovered_;
    if (card == nullptr) {
        panes_.push_back(info);
        return;
    }
    kit::ImageCache::Image img;
    kit::ClipPlayer* player = playerFor(*card);
    if (player != nullptr) {
        // A clip: its one texture holds the playhead's frame (ADR-2730).
        img.sourceWidth = player->width();
        img.sourceHeight = player->height();
        img.error = player->error();
        if (player->hasPicture()) {
            img.texture = player->texture();
            img.u0 = 0.0f;
            img.v0 = 0.0f;
            img.u1 = 1.0f;
            img.v1 = 1.0f;
            img.width = player->width();
            img.height = player->height();
        }
        info.clip = true;
        info.clipFrame = player->hasPicture() ? player->shownFrame() : player->frame();
        info.clipFrames = player->frames();
        info.clipFps = player->fps();
    } else if (images != nullptr && !card->image.empty() && card->present && card->kind == ResultKind::Still) {
        img = images->get(card->image, card->imageHash);
    }
    info.sourceWidth = img.sourceWidth;
    info.sourceHeight = img.sourceHeight;
    info.frame = pane;
    info.layout = layoutFor(card, other);
    std::string message;
    if (!card->present) {
        message = "The file was moved or deleted.";
    } else if (!img.error.empty()) {
        message = img.error;
    } else if (!img.ready()) {
        message = isClipCard(*card) && player == nullptr ? "This clip cannot be played here." : "Loading...";
    }
    if (img.ready()) {
        info.ready = true;
        info.image = imageRect(pane, info.layout.w, info.layout.h, state_.view);
        // On a whole screen pixel: a picture at its own size is not softened by a half-pixel offset.
        const float scale = pixelScale();
        info.image.x = std::round(info.image.x * scale) / scale;
        info.image.y = std::round(info.image.y * scale) / scale;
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
        info.image = fitRect(pane, info.layout.w, info.layout.h);
        const ImVec2 sz = ImGui::CalcTextSize(message.c_str());
        dl.AddText(toIm(info.pane.x + (info.pane.w - sz.x) * 0.5f, info.pane.y + (info.pane.h - sz.y) * 0.5f),
                   card->present ? p.textMuted : p.warning, message.c_str());
    }
    // Captions: which result this is, and where it came from; always on the pane's visible part, and on dark in both themes.
    const OverPicture dark;
    const bool right = rightAlign;
    const ImVec2 lo(info.pane.x, info.pane.y);
    const ImVec2 hi(info.pane.x + info.pane.w, info.pane.y + info.pane.h);
    dl.PushClipRect(lo, hi, true);
    const ViewRect area = captionArea(info.pane, info.image);
    std::string head = cardLabel(*card);
    if (const std::string note = cardNote(*card); !note.empty()) {
        head += ", " + note;
    }
    // A long name ends before the pencil, or before the pane's edge.
    const ViewMode mode = effectiveMode(state_);
    const char letter = mode == ViewMode::Single ? char(0) : role;
    const float taken = 20.0f + 16.0f + (letter != 0 ? ImGui::CalcTextSize("A").x + 7.0f : 0.0f) +
                        (pencilShown(mode) ? pencilWidth(pencilLook(pencilOn_)) + 6.0f : 0.0f);
    head = fitLine(head, std::max(info.pane.w - taken, 40.0f));
    const ViewRect name = caption(dl, area, head, card->older || !card->present ? p.warning : p.text, true, right, 10.0f, 0.0f, letter);
    info.nameRect = name;
    if (info.label = finalLabel(*card); !info.label.empty()) { // ADR-3448: always here, over any picture
        const std::string shown = fitLine(info.label, std::max(info.pane.w - 28.0f, 40.0f));
        info.labelRect = caption(dl, area, shown, card->isFinal.value_or(false) ? p.text : p.warning, true, right, 10.0f,
                                 name.h + 5.0f);
    }
    // Its size, speed and history are in the picture's menu (the right button).
    for (const std::string& f : {img.sourceWidth > 0 ? fmt::format("{} x {}", img.sourceWidth, img.sourceHeight) : std::string(),
                                 info.clip && info.clipFps > 0.0 ? fmt::format("{:.3g} fps", info.clipFps) : std::string(),
                                 card->review() ? fmt::format("moment {}", card->moment) : std::string(), card->tier, card->history, shortHash(card->imageHash)}) {
        if (!f.empty()) {
            info.facts += (info.facts.empty() ? "" : ", ") + f;
        }
    }
    dl.PopClipRect();
    panes_.push_back(info);
}

void ResultViewer::draw(const std::vector<ResultGroup>& groups, ImVec2 size) {
    const Palette& p = palette();
    hovered_ = false;
    marking_ = false;
    clipKeys_ = false;
    clipCard_ = nullptr;
    transportRects_ = {};
    reconcile(state_, groups, atWork());
    if (!ImGui::BeginChild("##viewer", size, ImGuiChildFlags_None,
                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::EndChild();
        return;
    }
    drawn_ = true;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const ResultCard* a = findCard(groups, state_.a);
    const ResultCard* b = findCard(groups, state_.b);
    // ADR-2730: a clip shown: its players run (one pump a frame), and its transport takes a bar under the stage.
    clipCard_ = a == nullptr ? nullptr : activeClipCard(a, b, effectiveMode(state_));
    clipVideo_ = clipCard_ != nullptr ? clipCard_->video : std::string();
    kit::ClipPlayer* active = nullptr;
    for (const ResultCard* c : {a, b}) {
        if (c == nullptr) {
            continue;
        }
        if (kit::ClipPlayer* pl = playerFor(*c)) {
            pl->pump(ImGui::GetTime());
            if (const auto it = pendingSeek_.find(c->job); it != pendingSeek_.end() && pl->opened()) {
                pl->pause(); // a go-to leaves the clip paused on the note's frame
                pl->seek(it->second);
                pendingSeek_.erase(it);
            }
            if (c == clipCard_) {
                active = pl;
            } else if (active != nullptr && pl->opened() && pl->frame() != active->frame()) {
                pl->seek(active->frame()); // a second clip follows the first's frame
            }
        }
    }
    // The player of a clip no longer in the pair is let go (its decode thread and queue with it).
    for (auto it = players_.begin(); it != players_.end();) {
        const bool used = (a != nullptr && a->video == it->first) || (b != nullptr && b->video == it->first);
        if (!used) {
            sound_.forget(it->second->file());
        }
        it = used ? std::next(it) : players_.erase(it);
    }
    if (active == nullptr && clipCard_ != nullptr) {
        active = clip();
    }
    // The transport's bar: its buttons' full height, the item spacing above and below the row (the stage, the spacer, the
    // row), and a gap before whatever is under the viewer (the Notes row).
    const float barH = active != nullptr ? kit::metrics().fieldHeight + 2.0f + ImGui::GetStyle().ItemSpacing.y * 2.0f + 8.0f : 0.0f;
    avail.y = std::max(avail.y - barH, 8.0f);
    ImGui::SetNextItemAllowOverlap(); // the pencil's button is on it
    ImGui::InvisibleButton("##stage", ImVec2(std::max(avail.x, 8.0f), std::max(avail.y, 8.0f)),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    hovered_ = hovered;
    ImDrawList& dl = *ImGui::GetWindowDrawList();
    const ViewRect stage{at.x, at.y, std::max(avail.x, 8.0f), std::max(avail.y, 8.0f)};
    dl.AddRectFilled(toIm(stage.x, stage.y), toIm(stage.x + stage.w, stage.y + stage.h), p.ground, 4.0f);

    shownJob_.clear();
    if (a == nullptr) {
        panes_.clear();
        pencilOn_ = false;
        const char* text = "No stills yet. Review frames and renders appear here as they finish.";
        const ImVec2 sz = ImGui::CalcTextSize(text);
        dl.AddText(toIm(stage.x + (stage.w - sz.x) * 0.5f, stage.y + (stage.h - sz.y) * 0.5f), p.textMuted, text);
        serviceSound(nullptr);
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
    const auto paneAt = [&](float mx, float my, const ResultCard*& card) -> ViewRect {
        if (mode == ViewMode::SideBySide && right.contains(mx, my)) {
            card = b;
            return right;
        }
        card = mode == ViewMode::Flip && state_.flipB ? b : a;
        return mode == ViewMode::SideBySide ? left : stage;
    };
    const auto sizeAt = [&](const ResultCard* card) { return layoutFor(card, card == a ? b : a); };
    // The 1:1 view of the picture under (x, y): one source pixel is one screen pixel. (`panes_` is rebuilt later in the
    // frame, so this works from the geometry here.)
    const auto oneToOneAt = [&](float mx, float my) {
        const ResultCard* card = nullptr;
        const ViewRect pane = paneAt(mx, my, card);
        if (mode == ViewMode::Wipe && mx >= divX) {
            card = b; // right of the divider the picture under the pointer is B
        }
        const PictureSize size = sizeAt(card);
        state_.view = oneToOne(pane, size.w, size.h, pictureSize(card).w, pixelScale());
    };
    // The left button pans the picture, except on the wipe's divider (it moves that). With Cmd held it marks instead
    // (the notes'): a click pins, a drag boxes. The right and middle buttons pan. A Space tap, with no press between,
    // flips, or plays and pauses, done on the release.
    const bool wipe = mode == ViewMode::Wipe;
    const bool keysScope = (hovered || ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) ||
                            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) &&
                           !io.WantTextInput;
    const bool spaceScope = keysScope && !io.KeyCtrl && !io.KeySuper && !io.KeyAlt;
    // Cmd on the picture marks even while a text field has the keyboard (the message box after a note): a click with Cmd
    // types nothing.
    const bool markHeld = (keysScope || hovered) && noteModifierHeld(io);
    const bool pencilScope = spaceScope;
    const bool spaceTap = spaceStep(space_, spaceScope && ImGui::IsKeyDown(ImGuiKey_Space), spaceScope,
                                    ImGui::IsMouseDown(ImGuiMouseButton_Left));
    if (spaceScope && ImGui::IsKeyDown(ImGuiKey_Space)) {
        // Space belongs to the viewer while it is held here: keyboard navigation must not press the button it last
        // focused.
        ImGuiContext& g = *ImGui::GetCurrentContext();
        g.NavActivateId = g.NavActivateDownId = g.NavActivatePressedId = 0;
    }
    // ADR-3271: D is the pencil, held over the viewer, never while typing or with Cmd, Ctrl or Alt; a tap does nothing.
    (void)spaceStep(pencil_, pencilScope && ImGui::IsKeyDown(ImGuiKey_D), pencilScope,
                    ImGui::IsMouseDown(ImGuiMouseButton_Left));
    if (pencilOn_ && keysScope && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        pencilOn_ = false;
    }
    const bool pencilNow = spaceHeld(pencil_) || pencilOn_;
    pencilHeld_ = pencilNow;
    if (!drawLatched_) {
        arrow_ = io.KeyShift;
    }
    const auto leftPress = [&]() {
        return viewerPress(PointerButton::Left, wipe, io.MousePos.x, divX, false, markHeld, 8.0f, pencilNow);
    };
    if (hovered) {
        if (leftPress() == ViewerPress::Pan) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        } else if (wipe && leftPress() == ViewerPress::Divider) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (io.MouseWheel != 0.0f) {
            const ResultCard* card = nullptr;
            const ViewRect pane = paneAt(io.MousePos.x, io.MousePos.y, card);
            const PictureSize sz = sizeAt(card);
            state_.view = zoomAt(state_.view, pane, sz.w, sz.h, io.MousePos.x, io.MousePos.y,
                                 std::pow(1.15f, io.MouseWheel));
        }
        if (!io.WantTextInput && !io.KeyCtrl && !io.KeySuper && !io.KeyAlt) {
            if (ImGui::IsKeyPressed(ImGuiKey_F, false) && viewerKey(NoteKey::F, false, false) == KeyAction::Fit) {
                state_.view = {};
            }
            if (ImGui::IsKeyPressed(ImGuiKey_1, false) && viewerKey(NoteKey::One, false, false) == KeyAction::OneToOne) {
                oneToOneAt(io.MousePos.x, io.MousePos.y);
            }
        }
    }
    bool markStarts = false;
    bool drawStarts = false;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        const ViewerPress press = leftPress();
        drawStarts = press == ViewerPress::Draw;
        drag_ = press == ViewerPress::Divider ? Drag::Divider : press == ViewerPress::Pan ? Drag::Pan : Drag::None;
        dragButton_ = ImGuiMouseButton_Left;
        markStarts = press == ViewerPress::Mark;
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        // The right button opens the menu on the pane under the pointer.
        const ResultCard* card = nullptr;
        (void)paneAt(io.MousePos.x, io.MousePos.y, card);
        menuJob_ = card != nullptr ? card->job : std::string();
        menuFile_ = card == nullptr ? std::filesystem::path() : std::filesystem::path(card->image.empty() ? card->video : card->image);
        menuAt_ = io.MousePos;
        menuFacts_.clear();
        for (const ViewerPane& was : panes_) {
            menuFacts_ = was.card != nullptr && was.card->job == menuJob_ ? was.facts : menuFacts_;
        }
        ImGui::OpenPopup("##viewer-menu");
    }
    if (ImGui::BeginPopup("##viewer-menu")) {
        if (!menuFacts_.empty()) {
            kit::caption(menuFacts_);
            ImGui::Separator();
        }
        if (ImGui::MenuItem("Add note here", "Cmd+Click", false, !menuJob_.empty() && static_cast<bool>(addNote))) {
            addNote(menuJob_, menuAt_.x, menuAt_.y);
        }
        if (ImGui::MenuItem("Fit", "F")) {
            state_.view = {};
        }
        if (ImGui::MenuItem("Actual size", "1")) {
            oneToOneAt(menuAt_.x, menuAt_.y);
        }
        if (ImGui::MenuItem("Erase drawings", nullptr, false,
                            !menuJob_.empty() && hasDrawings && eraseDrawings && hasDrawings(menuJob_))) {
            eraseDrawings(menuJob_);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Reveal in Finder", nullptr, false, !menuFile_.empty() && static_cast<bool>(reveal))) {
            reveal(menuFile_);
        }
        ImGui::EndPopup();
    }
    if (drawStarts) {
        drawLatched_ = true; // a stroke that began with D stays a stroke to its end, even if D is let go first
        arrow_ = io.KeyShift;
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        drawLatched_ = false;
    }
    if (markStarts) {
        markLatched_ = true; // the mark belongs to the notes until the button comes up, even if Cmd is let go first
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        markLatched_ = false;
    }
    if (drag_ != Drag::None && !ImGui::IsMouseDown(dragButton_)) {
        drag_ = Drag::None;
    }
    if (drag_ == Drag::Divider) {
        state_.wipe = std::clamp((io.MousePos.x - stage.x) / stage.w, 0.02f, 0.98f);
    } else if (drag_ == Drag::Pan && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
        const ResultCard* card = nullptr;
        const ViewRect pane = paneAt(io.MousePos.x, io.MousePos.y, card);
        const PictureSize sz = sizeAt(card);
        state_.view = panBy(state_.view, pane, sz.w, sz.h, io.MouseDelta.x, io.MouseDelta.y);
    }
    if (drag_ == Drag::Pan) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    // The notes may take a left press this frame when it is a mark's: Cmd held, and not on the divider.
    marking_ = hovered && drag_ == Drag::None && (markLatched_ || leftPress() == ViewerPress::Mark);
    // A stroke is the pencil's while it lasts: not the notes', not a pan. The pencil replaces the pointer over the picture.
    drawing_ = hovered && drag_ == Drag::None && (drawLatched_ || leftPress() == ViewerPress::Draw);
    if (drawing_ || drawLatched_) {
        marking_ = false;
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        drawPencilCursor(*ImGui::GetForegroundDrawList(), io.MousePos, arrow_);
    }
    if (mode == ViewMode::Flip && spaceTap) {
        toggleFlip(state_);
    }

    // ---- drawing ----
    panes_.clear();
    const float wipeX = stage.x + stage.w * state_.wipe;
    switch (mode) {
    case ViewMode::Single:
        drawPane(dl, stage, stage, a, b, 'A', false);
        break;
    case ViewMode::Flip:
        drawPane(dl, stage, stage, state_.flipB ? b : a, state_.flipB ? a : b, state_.flipB ? 'B' : 'A', false);
        break;
    case ViewMode::SideBySide:
        drawPane(dl, left, left, a, b, 'A', false);
        drawPane(dl, right, right, b, a, 'B', false);
        dl.AddRect(toIm(left.x, left.y), toIm(left.x + left.w, left.y + left.h), p.border, 2.0f);
        dl.AddRect(toIm(right.x, right.y), toIm(right.x + right.w, right.y + right.h), p.border, 2.0f);
        break;
    case ViewMode::Wipe: {
        // A shows left of the divider and B right of it; each is the same transform over the whole stage.
        drawPane(dl, stage, ViewRect{stage.x, stage.y, wipeX - stage.x, stage.h}, a, b, 'A', false);
        drawPane(dl, stage, ViewRect{wipeX, stage.y, stage.x + stage.w - wipeX, stage.h}, b, a, 'B', true);
        const ImU32 line = withAlpha(0xFFFFFFFF, 0.9f);
        dl.AddLine(toIm(wipeX, stage.y), toIm(wipeX, stage.y + stage.h), line, 2.0f);
        const float cy = stage.y + stage.h * 0.5f;
        dl.AddCircleFilled(toIm(wipeX, cy), 14.0f, withAlpha(line, 2.0f), 28);
        kit::markAt(&dl, toIm(wipeX, cy), kit::icon::kSwap, p.penOutline);
        break;
    }
    }
    // The pencil, on the picture's corner: on, a drag draws (as it does while D is held), until it is pressed again or Escape.
    // While two are side by side or wiped the corner is B's name, and D draws.
    if (pencilShown(mode)) {
        const ImVec2 after = ImGui::GetCursorScreenPos();
        const OverPicture dark;
        const kit::ButtonLook look = pencilLook(pencilOn_);
        const ViewRect area = panes_.empty() ? stage : captionArea(stage, panes_.front().image);
        kit::Over over(ImVec2(stage.x + stage.w - 10.0f - pencilWidth(look), area.y + 10.0f));
        if (kit::button("Draw", look)) {
            pencilOn_ = !pencilOn_;
        }
        pencilRect_ = lastItem();
        (void)over.end();
        ImGui::SetCursorScreenPos(after);
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    } else {
        pencilOn_ = false;
        pencilRect_ = {};
    }
    // ---- the clip's transport (ADR-2730) ----
    if (active != nullptr && clipCard_ != nullptr) {
        drawTransport(*active, *clipCard_, stage.w);
        // Keys: while the pointer is over the viewer (the stage or its bar), or the panel has the keyboard. The app's
        // own transport leaves Space and the arrows to the clip then (`clipKeys`).
        const bool overViewer = hovered || ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        clipKeys_ = (overViewer || ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) && !io.WantTextInput &&
                    !io.KeyCtrl && !io.KeySuper && !io.KeyAlt && active->opened();
        if (clipKeys_) {
            const int jump = io.KeyShift ? 10 : 1;
            if (spaceTap && mode != ViewMode::Flip) {
                active->toggle();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)) {
                active->step(-jump);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true)) {
                active->step(jump);
            }
        }
    }
    serviceSound(clipCard_ != nullptr ? active : nullptr);
    ImGui::EndChild();
}

} // namespace avgen::ui::workspace

namespace avgen::ui::workspace {

void ResultViewer::drawTransport(kit::ClipPlayer& pl, const ResultCard& card, float width) {
    const Palette& p = palette();
    ImDrawList& dl = *ImGui::GetWindowDrawList();
    const float h = kit::metrics().fieldHeight;
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    const bool ready = pl.opened();
    const session::Gate opening = ready ? session::Gate::ok() : session::Gate{session::GateState::Busy, "The clip is opening", {}};
    const auto button = [&](const char* id, const char* icon, const char* tip, ViewRect& where, const session::Gate& gate) {
        const bool clicked = kit::button(id, {.kind = kit::ButtonKind::Quiet, .icon = icon, .tooltip = tip, .wordless = true}, gate);
        where = lastItem();
        ImGui::SameLine(0.0f, 4.0f);
        return clicked;
    };
    if (button("##clip-back", kit::icon::kStepBack, "Back one frame (Left; Shift: ten)", transportRects_.back, opening)) {
        pl.step(-1);
    }
    if (button("##clip-play", pl.playing() ? kit::icon::kPause : kit::icon::kPlay, "Play or pause (Space)", transportRects_.play, opening)) {
        pl.toggle();
    }
    if (button("##clip-forward", kit::icon::kStepForward, "Forward one frame (Right; Shift: ten)", transportRects_.forward, opening)) {
        pl.step(1);
    }
    const bool hasSound = ready && pl.hasAudio();
    if (button("##clip-sound", soundOn && (hasSound || !ready) ? kit::icon::kSound : kit::icon::kSoundOff, soundOn ? "Turn sound off" : "Turn sound on",
               transportRects_.speaker, !ready ? opening : hasSound ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "This clip has no sound", {}})) {
        soundOn = !soundOn;
        if (soundChanged) {
            soundChanged(soundOn);
        }
    }
    ImGui::SameLine(0.0f, 10.0f);
    const std::string label =
        ready ? fmt::format("{} / {}", clockText(pl.seconds()), clockText(pl.durationSeconds()))
              : std::string("Opening...");
    const auto monoWidth = [](const std::string& words) {
        const kit::MonoScope mono;
        return ImGui::CalcTextSize(words.c_str()).x;
    };
    const float labelW = std::max(monoWidth(label), monoWidth("0:00.00 / 0:00.00"));
    kit::ButtonLook noteLook{.kind = kit::ButtonKind::Quiet, .icon = kit::icon::kTimeNote, .tooltip = "A note on this moment"};
    bool noteShown = static_cast<bool>(timeNote);
    const auto room = [&] { // what the slider gets
        return ImGui::GetContentRegionAvail().x - labelW - 14.0f - (noteShown ? kit::buttonSize("Time note", noteLook).x + 8.0f : 0.0f);
    };
    constexpr float kLeast = 40.0f;
    if (noteShown && room() < kLeast) {
        noteLook.wordless = true; // a narrow panel: its mark alone, whole, with the words in its tooltip
        noteLook.tooltip = "Time note: a note on this moment";
        noteShown = room() >= kLeast; // narrower still: the panel's menu has it
    }
    const float trackW = std::max(kLeast, room());
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##clip-scrub", ImVec2(trackW, h));
    transportRects_.scrub = ViewRect{at.x, at.y, trackW, h};
    const std::uint64_t last = pl.frames() > 0 ? pl.frames() - 1 : 0;
    if (ready && ImGui::IsItemActivated()) {
        scrubbing_ = true;
        scrubResume_ = pl.playing();
        pl.pause();
    }
    if (ready && scrubbing_ && ImGui::IsItemActive()) {
        const float u = std::clamp((ImGui::GetIO().MousePos.x - at.x) / trackW, 0.0f, 1.0f);
        const auto frame = static_cast<std::uint64_t>(std::llround(u * static_cast<float>(last)));
        if (frame != pl.frame()) {
            pl.seek(frame);
        }
    }
    if (scrubbing_ && !ImGui::IsItemActive()) {
        scrubbing_ = false;
        if (scrubResume_) {
            pl.play();
        }
    }
    const float cy = at.y + h * 0.5f;
    dl.AddRectFilled(ImVec2(at.x, cy - 2.0f), ImVec2(at.x + trackW, cy + 2.0f), p.track, 2.0f);
    const float frac = last > 0 ? static_cast<float>(pl.frame()) / static_cast<float>(last) : 0.0f;
    const float tx = at.x + trackW * frac;
    dl.AddRectFilled(ImVec2(at.x, cy - 2.0f), ImVec2(tx, cy + 2.0f), p.accent, 2.0f);
    if (noteFrames && last > 0) {
        for (const std::uint64_t f : noteFrames(card)) {
            const float nx = at.x + trackW * static_cast<float>(f) / static_cast<float>(last);
            dl.AddRectFilled(ImVec2(nx - 1.0f, at.y + 2.0f), ImVec2(nx + 1.0f, at.y + h - 2.0f), p.warning);
        }
    }
    dl.AddCircleFilled(ImVec2(tx, cy), ImGui::IsItemActive() ? 7.0f : 6.0f, p.text);
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ui::tooltip("Drag to scrub through the clip");
    }
    ImGui::SameLine(0.0f, 14.0f);
    {
        const kit::MonoScope mono;
        const ImVec2 where = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(labelW, h));
        kit::textAt(&dl, where.x, cy, label, ready ? p.text : p.textMuted);
    }
    if (ready && ImGui::IsItemHovered()) {
        ui::tooltip("Frame %llu of %llu", static_cast<unsigned long long>(pl.frame() + 1), static_cast<unsigned long long>(pl.frames()));
    }
    if (noteShown) {
        // A note on the moment under the playhead, in the row that shows it.
        ImGui::SameLine(0.0f, 8.0f);
        if (kit::button("Time note", noteLook)) {
            timeNote();
        }
    }
    (void)width;
}

} // namespace avgen::ui::workspace
