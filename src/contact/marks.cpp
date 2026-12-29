#include "contact/marks.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

namespace {

constexpr double kArrives = 0.12;  // seconds a print takes to be there: a foot is on it meanwhile
constexpr float kLiesDown = 1.1f;  // seconds the grass about a step takes to go down: over two steps of a walk, or it would go down by steps.
                                  // Where the walker is, their own push has it down already (press.cpp), and this is what keeps it there
constexpr float kLiesUnder = 0.3f; // and under a thing that was put or fell there, which pushes nothing else
constexpr double kWears = 2.5;     // and worn ground to be a step deeper
constexpr double kTakesPlace = 1.0; // a newer mark takes its place over this long, so the oldest never goes at once

float ramp(double age, double over) { return glm::smoothstep(0.0f, 1.0f, static_cast<float>(age / over)); }

// 1 until the last quarter of its time, then smoothly nothing.
float left(double age, double lasts) {
    return lasts >= kOpen ? 1.0f : 1.0f - glm::smoothstep(0.75f, 1.0f, static_cast<float>(age / lasts));
}
// Water leaves quickly at first.
float falling(double age, double over) {
    const float part = std::clamp(1.0f - static_cast<float>(age / over), 0.0f, 1.0f);
    return part * part;
}

Mark markOf(const Answer& a) {
    const Response& r = a.what;
    const Cause& c = a.cause;
    Mark m;
    m.at = c.at;
    m.point = c.point;
    m.drift = c.drift;
    m.normal = c.normal;
    m.direction = c.direction;
    m.shape = static_cast<MarkShape>(static_cast<int>(r.number("shape")));
    const bool thing = c.kind == Kind::Landing || c.kind == Kind::Object;
    if (thing) {
        m.shape = MarkShape::Round;
    }
    const bool foot = c.sole.x > 0.0f && !thing && m.shape != MarkShape::Trail; // as the one that made it (ADR-3252)
    float size = r.number("size");
    if (size <= 0.0f) {
        size = m.shape == MarkShape::Trail || thing ? c.size : foot ? c.sole.x : (m.shape == MarkShape::Hoof ? 0.08f : 0.155f) * c.size;
    }
    m.length = std::clamp(size, 0.03f, 40.0f);
    m.width = m.length * (foot && m.shape != MarkShape::Round ? c.sole.y / c.sole.x : m.shape == MarkShape::Foot ? 0.4f : m.shape == MarkShape::Hoof ? 0.8f : 1.0f);
    const float hard = m.shape == MarkShape::Trail ? 1.0f : 0.7f + 0.3f * c.intensity;
    m.depth = r.number("depth") * hard;
    m.rim = r.number("rim") * hard;
    m.wet = r.number("wet");
    m.stain = r.number("stain");
    m.glow = r.number("glow") * hard;
    m.flatten = r.number("flatten");
    m.lies = thing ? kLiesUnder : kLiesDown;
    m.color = r.color("color");
    m.lasts = r.seconds();
    m.dries = r.number("dries");
    m.dims = r.number("dims");
    return m;
}

// How many places the newer ones have taken of one with `newer` of them after it, the newest of which may still be arriving.
template <typename List, typename At>
float arriving(const List& list, std::size_t end, double now, At at) {
    float sum = 0.0f;
    for (std::size_t i = end; i-- > 0 && now - at(list[i]) < kTakesPlace;) {
        sum += 1.0f - ramp(now - at(list[i]), kTakesPlace);
    }
    return sum;
}

float place(float taken, std::uint32_t budget) {
    const auto most = static_cast<float>(budget);
    return std::clamp((most - taken) / std::max(0.25f * most, 1.0f), 0.0f, 1.0f);
}

} // namespace

void Marks::clear() {
    lead_.clear();
    crowd_.clear();
    worn_.clear();
    printed_ = 0;
    cells_.clear();
    storeys_.clear();
}

// The one its neighbours are on; else the one that nothing near it is on. A ramp is one storey from end to end, since each
// step's neighbours are near its own height, until it is over or under something of that storey: a bridge that is walked up to
// begins on the storey of the ground it crosses.
std::uint32_t Marks::storeyOf(const glm::vec3& p) {
    constexpr float kSquare = 1.0f;
    constexpr float kApart = 0.6f; // metres up or down: further is another floor, or a high step
    constexpr float kOver = 1.0f;  // metres: more than a slope climbs from one side of a square to the other
    constexpr float kReach = 0.7f; // metres: as far as a print or a worn patch goes from its middle
    const auto square = [](float v) { return static_cast<std::int32_t>(std::floor(v / kSquare)); };
    const auto key = [](std::int32_t x, std::int32_t z) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
    };
    const std::int32_t x = square(p.x), z = square(p.z);
    float nearest = kApart;
    std::uint32_t storey = 0;
    std::array<bool, 2> taken{};
    std::array<bool, 2> over{}; // that storey has another floor here
    for (std::int32_t dx = -1; dx <= 1; ++dx) {
        for (std::int32_t dz = -1; dz <= 1; ++dz) {
            const auto it = storeys_.find(key(x + dx, z + dz));
            if (it == storeys_.end()) {
                continue;
            }
            const bool touched = x + dx >= square(p.x - kReach) && x + dx <= square(p.x + kReach) && z + dz >= square(p.z - kReach) &&
                                 z + dz <= square(p.z + kReach);
            for (const auto& [height, on] : it->second) {
                taken[on] = true;
                over[on] = over[on] || (touched && std::abs(height - p.y) >= kOver);
                if (std::abs(height - p.y) < nearest) {
                    nearest = std::abs(height - p.y);
                    storey = on;
                }
            }
        }
    }
    if (nearest >= kApart) {
        storey = taken[0] && !taken[1] ? 1 : 0;
    }
    if (over[storey] && !over[1 - storey]) {
        storey = 1 - storey;
    }
    auto& here = storeys_[key(x, z)];
    if (std::none_of(here.begin(), here.end(), [&](const auto& h) { return h.second == storey && std::abs(h.first - p.y) < 0.25f; })) {
        here.emplace_back(p.y, storey);
    }
    return storey;
}

void Marks::add(const Cause& cause, const Responder& responder) {
    asked_.clear();
    responder.asked(cause, asked_);
    for (const Answer& a : asked_) {
        if (a.what.kind != Do::Mark) {
            continue;
        }
        Mark m = markOf(a);
        m.storey = storeyOf(m.point);
        const bool walked = cause.crowd && cause.kind == Kind::Foot;
        if (!walked || m.shape != MarkShape::Trail) {
            std::vector<Mark>& list = cause.crowd ? crowd_ : lead_;
            list.insert(std::upper_bound(list.begin(), list.end(), m.at, [](double t, const Mark& o) { return t < o.at; }), m);
            const Budget& budget = responder.rules().budgets[static_cast<std::size_t>(Do::Mark)];
            printed_ += cause.crowd ? 1 : 0;
            forget(list, cause.crowd ? crowdPrints(budget.crowd) : budget.featured);
        }
        if (walked) {
            wear(m, a);
        }
    }
}

// Those with so many newer that they have gone, with room for all that may still be arriving.
void Marks::forget(std::vector<Mark>& list, std::uint32_t budget) {
    constexpr std::size_t kArriving = 4096;
    if (list.size() > budget + 3 * kArriving) {
        list.erase(list.begin(), list.end() - static_cast<std::ptrdiff_t>(budget + kArriving));
    }
}

void Marks::wear(const Mark& print, const Answer& answer) {
    const auto cell = [](float v) { return static_cast<std::int32_t>(std::floor(v / kWornCell)); };
    const auto [it, fresh] = cells_.try_emplace(Cell{cell(print.point.x), cell(print.point.y), cell(print.point.z), answer.rule, answer.response},
                                                static_cast<std::uint32_t>(worn_.size()));
    if (fresh) {
        Worn& w = worn_.emplace_back();
        w.mark = print;
        w.mark.shape = MarkShape::Worn;
        w.mark.length = w.mark.width = 2.0f * kWornCell; // over the next one's, so that no patch shows as one
        w.mark.tread = print.length;
        // The middle of its square, on the ground as it slopes there: evenly spaced, whoever came first.
        const glm::vec2 to = (glm::vec2(std::floor(print.point.x / kWornCell), std::floor(print.point.z / kWornCell)) + 0.5f) * kWornCell -
                             glm::vec2(print.point.x, print.point.z);
        const float up = std::max(print.normal.y, 0.35f);
        w.mark.point += glm::vec3(to.x, -(print.normal.x * to.x + print.normal.z * to.y) / up, to.y);
        w.at.fill(kOpen);
    }
    Worn& w = worn_[it->second];
    ++w.steps;
    for (std::size_t k = 0; k < kWear.size(); ++k) {
        if (w.steps == kWear[k]) {
            w.at[k] = print.at;
            w.print[k] = print.shape == MarkShape::Trail ? 0 : printed_;
        }
    }
}

void Marks::at(double now, const RuleSet& rules, std::vector<MarkNow>& out) const {
    out.clear();
    const Budget& budget = rules.budgets[static_cast<std::size_t>(Do::Mark)];
    const auto prints = [&](const std::vector<Mark>& list, std::uint32_t most) {
        const std::size_t end = static_cast<std::size_t>(
            std::upper_bound(list.begin(), list.end(), now, [](double t, const Mark& m) { return t < m.at; }) - list.begin());
        const float coming = arriving(list, end, now, [](const Mark& m) { return m.at; });
        for (std::size_t i = end, newer = 0; i-- > 0; ++newer) {
            const float has = place(std::max(static_cast<float>(newer) - coming, 0.0f), most);
            if (has <= 0.0f) {
                break;
            }
            const Mark& m = list[i];
            const double age = now - m.at;
            const float stays = has * left(age, m.lasts);
            const float is = stays * ramp(age, kArrives);
            if (is > 0.0f) {
                out.push_back({&m, m.depth * is, m.rim * is, m.wet * is * falling(age, m.dries), m.stain * is, m.glow * is * falling(age, m.dims),
                               m.flatten * stays * ramp(age, m.lies)});
            }
        }
    };
    prints(lead_, budget.featured);
    const std::uint32_t newest = crowdPrints(budget.crowd);
    prints(crowd_, newest);
    // How far the print that was the `nth` has gone: what `prints` leaves of it, the other way about.
    const std::size_t shown = static_cast<std::size_t>(
        std::upper_bound(crowd_.begin(), crowd_.end(), now, [](double t, const Mark& m) { return t < m.at; }) - crowd_.begin());
    const double made = static_cast<double>(printed_ - (crowd_.size() - shown)) -
                        static_cast<double>(arriving(crowd_, shown, now, [](const Mark& m) { return m.at; }));
    const auto gone = [&](std::uint64_t nth) { return 1.0f - place(static_cast<float>(std::max(made - static_cast<double>(nth), 0.0)), newest); };
    const std::uint32_t most = budget.crowd - newest;
    const std::size_t end = static_cast<std::size_t>(
        std::upper_bound(worn_.begin(), worn_.end(), now, [](double t, const Worn& w) { return t < w.mark.at; }) - worn_.begin());
    const float coming = arriving(worn_, end, now, [](const Worn& w) { return w.mark.at; });
    for (std::size_t i = end, newer = 0; i-- > 0; ++newer) {
        float has = place(std::max(static_cast<float>(newer) - coming, 0.0f), most);
        if (has <= 0.0f) {
            break;
        }
        const Worn& w = worn_[i];
        float is = 0.0f;
        double last = w.mark.at;
        for (std::size_t k = 0; k < w.at.size() && w.at[k] <= now; ++k) {
            is += (w.print[k] == 0 ? ramp(now - w.at[k], kWears) : gone(w.print[k])) * (kCovered[k] - (k > 0 ? kCovered[k - 1] : 0.0f));
            last = w.at[k];
        }
        has *= left(now - last, w.mark.lasts);
        if (is * has > 0.0f) {
            out.push_back({&w.mark, w.mark.depth * has, w.mark.rim * has, 0.0f, w.mark.stain * has, 0.0f, w.mark.flatten * is * has, is});
        }
    }
}

} // namespace avgen::contact
