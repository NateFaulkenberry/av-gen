#include "ui/kit/kit_logic.hpp"

#include "ui/kit/tokens.hpp"

#include <algorithm>
#include <numeric>

namespace avgen::ui::kit {

SizeClass sizeClassFor(float w) {
    if (w < 1600.0f) {
        return SizeClass::Compact;
    }
    return w <= 2200.0f ? SizeClass::Regular : SizeClass::Wide;
}

const char* sizeClassName(SizeClass c) {
    switch (c) {
    case SizeClass::Compact: return "compact";
    case SizeClass::Regular: return "regular";
    case SizeClass::Wide: return "wide";
    }
    return "compact";
}

RegionPlan regionPlan(float w, float h, bool hasCanvas) {
    RegionPlan p;
    p.sizeClass = sizeClassFor(w);
    float bottomFrac = 0.30f;
    switch (p.sizeClass) {
    case SizeClass::Compact: p.left = 264.0f; p.right = 304.0f; break;
    case SizeClass::Regular: p.left = 288.0f; p.right = 344.0f; break;
    case SizeClass::Wide: p.left = 320.0f; p.right = 380.0f; bottomFrac = 0.28f; break;
    }
    p.bottom = std::max(220.0f, h * bottomFrac);
    const float minCanvas = metrics().minCanvasWidth;
    if (hasCanvas) {
        if (w - p.left - p.right < minCanvas) {
            p.left = kRailWidth;
            p.leftCollapsed = true;
        }
        if (w - p.left - p.right < minCanvas) {
            p.right = kRailWidth;
            p.rightCollapsed = true;
        }
    }
    p.canvasWidth = std::max(0.0f, w - p.left - p.right);
    p.canvasHeight = std::max(0.0f, h - p.bottom);
    return p;
}

RegionFractions regionFractions(const RegionPlan& plan, float w, float h) {
    constexpr float kDockedMinimum = 220.0f;
    RegionFractions f;
    if (w <= 0.0f || h <= 0.0f) {
        return f;
    }
    float left = plan.leftCollapsed ? kDockedMinimum : plan.left;
    float right = plan.rightCollapsed ? kDockedMinimum : plan.right;
    // Never more than 45% a side, whatever the window.
    left = std::min(left, w * 0.45f);
    right = std::min(right, w * 0.45f);
    f.left = left / w;
    f.right = right / w;
    f.bottom = std::clamp(plan.bottom / h, 0.15f, 0.45f);
    return f;
}

std::vector<bool> fitStatusItems(const std::vector<StatusItemSize>& items, float available, float spacing) {
    std::vector<bool> shown(items.size(), false);
    std::vector<std::size_t> order(items.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return items[a].priority < items[b].priority; });
    float used = 0.0f;
    std::size_t count = 0;
    for (const std::size_t i : order) {
        if (!items[i].present) {
            continue;
        }
        const float need = items[i].width + (count > 0 ? spacing : 0.0f);
        if (used + need > available) {
            break; // everything less important drops too, so the bar never shows a minor item over a major one
        }
        used += need;
        ++count;
        shown[i] = true;
    }
    return shown;
}

float toastAlpha(float ageMs, float lifeMs) {
    if (ageMs < 0.0f || ageMs >= lifeMs) {
        return 0.0f;
    }
    const float in = std::min(1.0f, ageMs / kToastFadeMs);
    const float out = std::min(1.0f, (lifeMs - ageMs) / kToastFadeMs);
    return std::min(in, out);
}

bool ModalPolicy::request(const std::string& id) {
    if (perform_) {
        return false;
    }
    if (active_.empty()) {
        active_ = id;
        return true;
    }
    return active_ == id;
}

void ModalPolicy::release(const std::string& id) {
    if (active_ == id) {
        active_.clear();
    }
}

} // namespace avgen::ui::kit
