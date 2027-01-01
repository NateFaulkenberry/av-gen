#include "ui/workspace/result_viewer_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

const char* modeLabel(ViewMode mode) {
    switch (mode) {
    case ViewMode::Single: return "Single";
    case ViewMode::Wipe: return "A|B wipe";
    case ViewMode::SideBySide: return "Side by side";
    case ViewMode::Flip: return "Flip";
    }
    return "Single";
}

const char* modeName(ViewMode mode) {
    switch (mode) {
    case ViewMode::Single: return "single";
    case ViewMode::Wipe: return "wipe";
    case ViewMode::SideBySide: return "side";
    case ViewMode::Flip: return "flip";
    }
    return "single";
}

std::optional<ViewMode> modeFromName(std::string_view name) {
    if (name == "single") return ViewMode::Single;
    if (name == "wipe") return ViewMode::Wipe;
    if (name == "side") return ViewMode::SideBySide;
    if (name == "flip") return ViewMode::Flip;
    return std::nullopt;
}

// ---- the transform -----------------------------------------------------------------------------------------------

PictureSize layoutSize(PictureSize own, PictureSize other) {
    if (!own.known()) {
        return kUnknownPicture;
    }
    // One shape: the aspects within a percent of each other (854 x 480 is 1920 x 1080).
    const bool sameShape = other.known() && std::abs(own.w * other.h - other.w * own.h) <= 0.01f * own.w * other.h;
    return sameShape && other.w > own.w ? other : own;
}

ViewRect fitRect(const ViewRect& pane, float imageW, float imageH) {
    if (imageW <= 0.0f || imageH <= 0.0f || pane.w <= 0.0f || pane.h <= 0.0f) {
        return {pane.x, pane.y, 0.0f, 0.0f};
    }
    const float scale = std::min({1.0f, pane.w / imageW, pane.h / imageH});
    const float w = imageW * scale;
    const float h = imageH * scale;
    return {pane.x + (pane.w - w) * 0.5f, pane.y + (pane.h - h) * 0.5f, w, h};
}

ViewRect imageRect(const ViewRect& pane, float imageW, float imageH, const ViewTransform& t) {
    const ViewRect fit = fitRect(pane, imageW, imageH);
    const float w = fit.w * t.zoom;
    const float h = fit.h * t.zoom;
    return {pane.x + pane.w * 0.5f - t.cx * w, pane.y + pane.h * 0.5f - t.cy * h, w, h};
}

namespace {

// `floor`: the least zoom, under 1 only for a small picture at 1:1.
ViewTransform clamped(ViewTransform t, float floor) {
    t.zoom = std::clamp(t.zoom, std::min(floor, 1.0f), kMaxZoom);
    t.cx = std::clamp(t.cx, 0.0f, 1.0f);
    t.cy = std::clamp(t.cy, 0.0f, 1.0f);
    if (t.zoom <= 1.0f) {
        t.cx = t.cy = 0.5f; // fitted: centred
    }
    return t;
}

} // namespace

ViewTransform zoomAt(const ViewTransform& t, const ViewRect& pane, float imageW, float imageH, float px, float py,
                     float factor) {
    const ViewRect before = imageRect(pane, imageW, imageH, t);
    if (before.w <= 0.0f || before.h <= 0.0f) {
        return t;
    }
    const float u = (px - before.x) / before.w; // the image point under the cursor
    const float v = (py - before.y) / before.h;
    ViewTransform next = t;
    next.zoom = std::clamp(t.zoom * factor, std::min(t.zoom, 1.0f), kMaxZoom);
    const ViewRect fit = fitRect(pane, imageW, imageH);
    const float w = fit.w * next.zoom;
    const float h = fit.h * next.zoom;
    // Choose the centre so that (u, v) lands on (px, py): px = pane.centre - cx*w + u*w.
    next.cx = u - (px - (pane.x + pane.w * 0.5f)) / w;
    next.cy = v - (py - (pane.y + pane.h * 0.5f)) / h;
    return clamped(next, t.zoom);
}

ViewTransform panBy(const ViewTransform& t, const ViewRect& pane, float imageW, float imageH, float dx, float dy) {
    const ViewRect r = imageRect(pane, imageW, imageH, t);
    if (r.w <= 0.0f || r.h <= 0.0f) {
        return t;
    }
    ViewTransform next = t;
    next.cx -= dx / r.w;
    next.cy -= dy / r.h;
    return clamped(next, t.zoom);
}

ViewTransform oneToOne(const ViewRect& pane, float imageW, float imageH, float sourceW, float pixelScale) {
    const ViewRect fit = fitRect(pane, imageW, imageH);
    ViewTransform t;
    if (fit.w <= 0.0f || sourceW <= 0.0f || pixelScale <= 0.0f) {
        return t;
    }
    t.zoom = sourceW / pixelScale / fit.w;
    return clamped(t, t.zoom);
}

std::pair<float, float> toImagePoint(const ViewRect& image, float px, float py) {
    if (image.w <= 0.0f || image.h <= 0.0f) {
        return {0.0f, 0.0f};
    }
    return {std::clamp((px - image.x) / image.w, 0.0f, 1.0f), std::clamp((py - image.y) / image.h, 0.0f, 1.0f)};
}

std::pair<float, float> fromImagePoint(const ViewRect& image, float u, float v) {
    return {image.x + u * image.w, image.y + v * image.h};
}

// ---- the pair ----------------------------------------------------------------------------------------------------

std::vector<const ResultCard*> pickable(const std::vector<ResultGroup>& groups) {
    std::vector<const ResultCard*> out;
    for (const ResultGroup& g : groups) {
        for (const ResultCard& c : g.cards) {
            if ((c.kind == ResultKind::Still && !c.image.empty() && c.present) ||
                (c.kind == ResultKind::Clip && !c.video.empty() && c.present)) { // ADR-2730: a clip plays in the viewer
                out.push_back(&c);
            }
        }
    }
    return out;
}

const ResultCard* findCard(const std::vector<ResultGroup>& groups, std::string_view job) {
    if (job.empty()) {
        return nullptr;
    }
    for (const ResultGroup& g : groups) {
        for (const ResultCard& c : g.cards) {
            if (c.job == job) {
                return &c;
            }
        }
    }
    return nullptr;
}

namespace {

std::vector<const ResultCard*> stillsIn(const ResultGroup& g) {
    std::vector<const ResultCard*> out;
    for (const ResultCard& c : g.cards) {
        if (c.kind == ResultKind::Still && !c.image.empty() && c.present) {
            out.push_back(&c);
        }
    }
    return out;
}

// The card in `stills` for the moment (or, for a card with none, the first without one), else the first.
const ResultCard* counterpart(const std::vector<const ResultCard*>& stills, const ResultCard& of) {
    for (const ResultCard* c : stills) {
        if (c->review() == of.review() && c->moment == of.moment) {
            return c;
        }
    }
    return stills.empty() ? nullptr : stills.front();
}

} // namespace

PairChoice defaultPair(const std::vector<ResultGroup>& groups, std::string_view moment) {
    PairChoice out;
    std::vector<const ResultGroup*> withStills;
    for (const ResultGroup& g : groups) {
        if (!g.iteration.empty() && !stillsIn(g).empty()) {
            withStills.push_back(&g);
        }
    }
    if (withStills.empty()) {
        // Only hand-made renders: the newest two.
        std::vector<const ResultCard*> all = pickable(groups);
        if (!all.empty()) {
            out.a = all[0]->job;
        }
        if (all.size() > 1) {
            out.b = all[1]->job;
        }
        return out;
    }
    const ResultGroup& newest = *withStills[0];
    const std::vector<const ResultCard*> mine = stillsIn(newest);
    out.iteration = newest.iteration;
    const ResultCard* a = mine.front();
    if (!moment.empty()) {
        for (const ResultCard* c : mine) {
            if (c->moment == moment) {
                a = c;
                break;
            }
        }
    } else {
        for (const ResultCard* c : mine) {
            if (c->review()) { // the first review moment (they come in time order)
                a = c;
                break;
            }
        }
    }
    out.a = a->job;
    if (withStills.size() > 1) {
        if (const ResultCard* b = counterpart(stillsIn(*withStills[1]), *a)) {
            out.b = b->job;
        }
    }
    return out;
}

void reconcile(ViewerState& state, const std::vector<ResultGroup>& groups, bool hold) {
    const PairChoice want = defaultPair(groups);
    const bool aGone = !state.a.empty() && findCard(groups, state.a) == nullptr;
    const bool bGone = !state.b.empty() && findCard(groups, state.b) == nullptr;
    const bool another = want.iteration != state.defaultFor;
    const bool completes = !state.picked && state.b.empty() && !want.b.empty() && state.a == want.a;
    const auto jobs = [&groups] {
        std::set<std::string> out;
        for (const ResultGroup& g : groups) {
            for (const ResultCard& c : g.cards) {
                out.insert(c.job);
            }
        }
        return out;
    };
    if (hold && !state.a.empty() && !aGone && !bGone) {
        if (another || completes || state.behind) {
            state.defaultFor = want.iteration;
            state.behind = true;
            state.seen = jobs();
        }
        return;
    }
    const bool caughtUp = state.behind && std::ranges::any_of(jobs(), [&state](const std::string& job) {
                              return !state.seen.contains(job);
                          });
    if (state.a.empty() || aGone || bGone || another || (caughtUp && (want.a != state.a || want.b != state.b))) {
        if (want.a.empty() && state.a.empty()) {
            return; // nothing to show yet
        }
        state.a = want.a;
        state.b = want.b;
        state.picked = false;
        state.behind = false;
        state.defaultFor = want.iteration;
        state.view = {};
        state.flipB = false;
        return;
    }
    if (completes && !state.behind) {
        // The previous iteration's counterpart arrived (a review frame finished): the default completes itself.
        state.b = want.b;
    }
}

bool personComparing(const ViewerState& state) {
    // The mode is not a sign of one: it is how this person looks, and stays through every new result.
    const ViewMode mode = effectiveMode(state);
    return mode != ViewMode::Single && (state.picked || (mode == ViewMode::Wipe && state.wipe != 0.5f) ||
                                        (mode == ViewMode::Flip && state.flipB));
}

void pickA(ViewerState& state, std::string job) {
    state.behind = false;
    state.a = std::move(job);
    state.picked = true;
}

void pickB(ViewerState& state, std::string job) {
    state.behind = false;
    state.b = std::move(job);
    state.picked = true;
    if (state.mode == ViewMode::Single && !state.b.empty()) {
        state.mode = ViewMode::Wipe;
    }
}

void swapAB(ViewerState& state) {
    state.behind = false;
    std::swap(state.a, state.b);
    state.picked = true;
}

void setMode(ViewerState& state, ViewMode mode) {
    state.mode = mode;
    if (mode == ViewMode::Flip) {
        state.flipB = false; // always start from A
    }
}

bool spaceStep(SpaceGesture& g, bool spaceDown, bool inScope, bool leftDown) {
    if (!inScope) {
        g = {};
        return false;
    }
    if (spaceDown) {
        g.held = true;
        g.pressed = g.pressed || leftDown;
        return false;
    }
    const bool tap = g.held && !g.pressed;
    g = {};
    return tap;
}

bool spaceHeld(const SpaceGesture& g) {
    return g.held;
}

void toggleFlip(ViewerState& state) {
    if (effectiveMode(state) == ViewMode::Flip) {
        state.flipB = !state.flipB;
    }
}

void showMoment(ViewerState& state, const std::vector<ResultGroup>& groups, std::string_view moment) {
    const PairChoice want = defaultPair(groups, moment);
    if (want.a.empty()) {
        return;
    }
    state.a = want.a;
    state.b = want.b;
    state.defaultFor = want.iteration;
    state.picked = false;
    state.view = {};
    state.flipB = false;
}

ViewMode effectiveMode(const ViewerState& state) {
    return state.b.empty() || state.a.empty() ? ViewMode::Single : state.mode;
}

std::string cardLabel(const ResultCard& card) {
    const std::string what = card.title.empty() ? card.job : card.title;
    return card.iteration.empty() ? fmt::format("Other: {}", what) : fmt::format("#{} {}", card.n, what);
}

std::string cardNote(const ResultCard& card) {
    if (!card.present) {
        return "file missing";
    }
    if (card.small) {
        return "small copy";
    }
    if (card.draft) {
        return card.older ? "Draft view, older version" : "Draft view, not a final";
    }
    if (card.older) {
        return "older version";
    }
    if (card.reference) {
        return card.source.empty() ? std::string("Reference") : "Reference from " + card.source;
    }
    return {};
}

} // namespace avgen::ui::workspace
