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
        nested_.clear();
    }
}

bool ModalPolicy::nest(const std::string& id, std::function<void()> draw) {
    if (active_.empty() || id == active_) {
        return false;
    }
    for (auto& [name, fn] : nested_) {
        if (name == id) {
            fn = std::move(draw);
            return true;
        }
    }
    nested_.emplace_back(id, std::move(draw));
    return true;
}

void ModalPolicy::unnest(const std::string& id) {
    std::erase_if(nested_, [&](const auto& n) { return n.first == id; });
}

bool ModalPolicy::nested(const std::string& id) const {
    return std::any_of(nested_.begin(), nested_.end(), [&](const auto& n) { return n.first == id; });
}

void ModalPolicy::drawNested() {
    // A copy: a nested dialog that closes unnests itself while it draws.
    const auto now = nested_;
    for (const auto& [name, draw] : now) {
        if (draw) {
            draw();
        }
    }
}

// ---- dialog buttons ----

namespace {
int footerRank(ButtonRole r) {
    switch (r) {
    case ButtonRole::Auxiliary: return 0;
    case ButtonRole::Secondary: return 1;
    case ButtonRole::Cancel: return 2;
    case ButtonRole::Destructive: return 3;
    case ButtonRole::Primary: return 4;
    }
    return 1;
}
} // namespace

std::vector<std::size_t> footerOrder(const std::vector<ButtonRole>& roles) {
    std::vector<std::size_t> order(roles.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return footerRank(roles[a]) < footerRank(roles[b]); });
    return order;
}

FooterPlacement footerLayout(const std::vector<ButtonRole>& roles, const std::vector<float>& natural, float available,
                             float gap, float minWidth) {
    FooterPlacement out;
    const std::size_t n = roles.size();
    out.x.assign(n, 0.0f);
    out.width.assign(n, 0.0f);
    float auxWidth = 0.0f;
    float restWidth = 0.0f;
    std::size_t aux = 0;
    std::size_t rest = 0;
    for (std::size_t i = 0; i < n; ++i) {
        out.width[i] = std::max(minWidth, i < natural.size() ? natural[i] : 0.0f);
        if (roles[i] == ButtonRole::Auxiliary) {
            auxWidth += out.width[i];
            ++aux;
        } else {
            restWidth += out.width[i];
            ++rest;
        }
    }
    const float auxRow = auxWidth + gap * static_cast<float>(aux > 0 ? aux - 1 : 0);
    const float restRow = restWidth + gap * static_cast<float>(rest > 0 ? rest - 1 : 0);
    const bool fits = auxRow + (aux > 0 && rest > 0 ? gap : 0.0f) + restRow <= available;
    float x = 0.0f;
    float right = fits ? available - restRow : auxRow + (aux > 0 && rest > 0 ? gap : 0.0f);
    for (const std::size_t i : footerOrder(roles)) {
        if (roles[i] == ButtonRole::Auxiliary) {
            out.x[i] = x;
            x += out.width[i] + gap;
        } else {
            out.x[i] = right;
            right += out.width[i] + gap;
        }
    }
    return out;
}


// ---- responsive form rows (ADR-2672) --------------------------------------------------------------------------------

FormRowLayout formRowLayout(float available, float column, float labelText, float want, float minControl, float spacing) {
    FormRowLayout out;
    available = std::max(available, 1.0f);
    out.stacked = available < column + spacing + minControl;
    if (out.stacked) {
        out.labelWidth = available;
        out.controlX = 0.0f;
    } else {
        out.labelWidth = column;
        out.controlX = column + spacing;
    }
    const float room = std::max(available - out.controlX, 1.0f);
    out.controlWidth = std::max(1.0f, want >= 0.0f ? std::min(want, room) : want >= -1.0f ? room : room + want);
    out.labelClipped = labelText > out.labelWidth + 0.5f;
    return out;
}

std::string ellipsize(std::string_view text, float maxWidth, const std::function<float(std::string_view)>& measure) {
    if (measure(text) <= maxWidth) {
        return std::string(text);
    }
    static constexpr std::string_view kDots = "...";
    const float dots = measure(kDots);
    std::size_t n = text.size();
    while (n > 0) {
        // Step back one UTF-8 character: past any continuation bytes, then the lead byte.
        --n;
        while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) {
            --n;
        }
        if (measure(text.substr(0, n)) + dots <= maxWidth) {
            break;
        }
    }
    std::string out(text.substr(0, n));
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out + std::string(kDots);
}

bool fitsOnLine(float lastEnd, float spacing, float width, float lineEnd) {
    return lastEnd + spacing + width <= lineEnd + 0.5f;
}

} // namespace avgen::ui::kit
