#include "scene/camera_path.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <functional>

namespace avgen::scene::camerapath {

namespace {

constexpr int kSub = 128; // table entries per control span
constexpr double kEps = 1e-9;

// ---- the spatial spline -------------------------------------------------------------------------------------------

class Spline {
public:
    explicit Spline(std::span<const PathPoint> points) {
        const std::size_t n = points.size();
        p_.reserve(n + 2);
        p_.push_back(points[0].position * 2.0f - points[1].position);
        for (const PathPoint& p : points) {
            p_.push_back(p.position);
        }
        p_.push_back(points[n - 1].position * 2.0f - points[n - 2].position);
        spans_ = n - 1;
        // Cumulative arc at every table entry; entry k of span i is at u = i + k / kSub.
        arc_.assign(spans_ * kSub + 1, 0.0);
        glm::vec3 prev = position(0.0);
        for (std::size_t i = 0; i < spans_; ++i) {
            for (int k = 1; k <= kSub; ++k) {
                const glm::vec3 cur = position(static_cast<double>(i) + static_cast<double>(k) / kSub);
                arc_[i * kSub + static_cast<std::size_t>(k)] = arc_[i * kSub + static_cast<std::size_t>(k) - 1] + static_cast<double>(glm::length(cur - prev));
                prev = cur;
            }
        }
    }

    [[nodiscard]] double length() const { return arc_.back(); }
    [[nodiscard]] double arcAtPoint(std::size_t i) const { return arc_[i * kSub]; }

    // Centripetal Catmull-Rom (Barry-Goldman) through the points; `u` is the control-span coordinate.
    [[nodiscard]] glm::vec3 position(double u) const {
        u = std::clamp(u, 0.0, static_cast<double>(spans_));
        std::size_t i = static_cast<std::size_t>(u);
        if (i >= spans_) {
            i = spans_ - 1;
        }
        const double s = u - static_cast<double>(i);
        const glm::dvec3 p0 = p_[i], p1 = p_[i + 1], p2 = p_[i + 2], p3 = p_[i + 3];
        const auto knot = [](const glm::dvec3& a, const glm::dvec3& b) { return std::max(std::sqrt(glm::length(b - a)), 1e-4); };
        const double t0 = 0.0, t1 = t0 + knot(p0, p1), t2 = t1 + knot(p1, p2), t3 = t2 + knot(p2, p3);
        const double t = t1 + s * (t2 - t1);
        const glm::dvec3 a1 = (t1 - t) / (t1 - t0) * p0 + (t - t0) / (t1 - t0) * p1;
        const glm::dvec3 a2 = (t2 - t) / (t2 - t1) * p1 + (t - t1) / (t2 - t1) * p2;
        const glm::dvec3 a3 = (t3 - t) / (t3 - t2) * p2 + (t - t2) / (t3 - t2) * p3;
        const glm::dvec3 b1 = (t2 - t) / (t2 - t0) * a1 + (t - t0) / (t2 - t0) * a2;
        const glm::dvec3 b2 = (t3 - t) / (t3 - t1) * a2 + (t - t1) / (t3 - t1) * a3;
        return glm::vec3((t2 - t) / (t2 - t1) * b1 + (t - t1) / (t2 - t1) * b2);
    }

    [[nodiscard]] double uAtArc(double arc) const {
        if (arc <= 0.0) {
            return 0.0;
        }
        if (arc >= length()) {
            return static_cast<double>(spans_);
        }
        const auto it = std::upper_bound(arc_.begin(), arc_.end(), arc);
        const std::size_t hi = static_cast<std::size_t>(it - arc_.begin());
        const std::size_t lo = hi - 1;
        const double span = arc_[hi] - arc_[lo];
        const double f = span > kEps ? (arc - arc_[lo]) / span : 0.0;
        return (static_cast<double>(lo) + f) / kSub;
    }

    [[nodiscard]] double arcAtU(double u) const {
        u = std::clamp(u, 0.0, static_cast<double>(spans_));
        const double k = u * kSub;
        std::size_t lo = static_cast<std::size_t>(k);
        if (lo >= arc_.size() - 1) {
            return length();
        }
        const double f = k - static_cast<double>(lo);
        return arc_[lo] + f * (arc_[lo + 1] - arc_[lo]);
    }

    [[nodiscard]] glm::vec3 tangentAtU(double u) const {
        const double n = static_cast<double>(spans_);
        const double h = 0.01;
        const double a = std::max(u - h, 0.0);
        const double b = std::min(u + h, n);
        const glm::vec3 d = position(b) - position(a);
        const float len = glm::length(d);
        return len > 1e-9f ? d / len : glm::vec3(1.0f, 0.0f, 0.0f);
    }

    // The point `arc` metres along, extended past the end along the last tangent.
    [[nodiscard]] glm::vec3 pointAtArc(double arc) const {
        if (arc > length()) {
            return position(static_cast<double>(spans_)) + tangentAtU(static_cast<double>(spans_)) * static_cast<float>(arc - length());
        }
        return position(uAtArc(arc));
    }

private:
    std::vector<glm::vec3> p_;
    std::size_t spans_ = 0;
    std::vector<double> arc_;
};

// ---- the motion along one stretch --------------------------------------------------------------------------------

// Arc travelled `t` seconds into a trapezoid profile: ramp up over rIn, cruise at v, ramp down over rOut, ending at
// `duration`. The ramps are linear in speed, so the speed is continuous.
double trapezoidArc(double t, double duration, double v, double rIn, double rOut) {
    t = std::clamp(t, 0.0, duration);
    const double up = rIn > kEps ? v * rIn / 2.0 : 0.0;
    if (rIn > kEps && t < rIn) {
        return v * t * t / (2.0 * rIn);
    }
    const double tc = duration - rOut;
    if (t <= tc) {
        return up + v * (t - rIn);
    }
    const double into = t - tc; // seconds into the ramp down
    const double base = up + v * (tc - rIn);
    return rOut > kEps ? base + v * into - v * into * into / (2.0 * rOut) : base;
}

struct Stretch {
    std::size_t first = 0, last = 0;
    double t0 = 0.0, t1 = 0.0;
    // Eased: arc at time. Otherwise piecewise linear through (time, metric) anchors.
    bool eased = false;
    double duration = 0.0, v = 0.0, rIn = 0.0, rOut = 0.0, arc0 = 0.0;
    std::vector<std::pair<double, double>> anchors; // (time, metric); metric = arc, or control-span u
    bool byArc = true;
};

} // namespace

const char* easeName(Ease ease) {
    switch (ease) {
    case Ease::In: return "in";
    case Ease::Out: return "out";
    case Ease::InOut: return "inout";
    case Ease::None: break;
    }
    return "none";
}

std::optional<Ease> easeFromName(const std::string& name) {
    if (name == "none") return Ease::None;
    if (name == "in") return Ease::In;
    if (name == "out") return Ease::Out;
    if (name == "inout") return Ease::InOut;
    return std::nullopt;
}

PathResult buildPath(std::span<const PathPoint> points, const PathSettings& settings) {
    const auto fail = [](std::string message, std::string field = {}) {
        return PathResult{std::nullopt, std::move(message), std::move(field)};
    };
    const std::size_t n = points.size();
    if (n < 2) {
        return fail("a path needs at least two points", "points");
    }
    if (!(settings.speed > 0.0)) {
        return fail("speed must be above 0", "speed");
    }
    if (!(settings.keyIntervalSeconds >= 0.02)) {
        return fail("keyIntervalSeconds must be at least 0.02", "keyIntervalSeconds");
    }
    for (std::size_t i = 0; i < n; ++i) {
        const PathPoint& p = points[i];
        if (!std::isfinite(p.position.x) || !std::isfinite(p.position.y) || !std::isfinite(p.position.z)) {
            return fail("a position is not a finite number", fmt::format("points[{}].position", i));
        }
        if (p.hold < 0.0) {
            return fail("hold cannot be negative", fmt::format("points[{}].hold", i));
        }
    }
    const bool eased = settings.ease != Ease::None;
    if (eased && !settings.constantSpeed) {
        return fail("ease needs constantSpeed", "ease");
    }

    const Spline spline(points);
    const double L = spline.length();
    bool anyHold = false;
    for (const PathPoint& p : points) {
        anyHold = anyHold || p.hold > 0.0;
    }
    if (L < 1e-6 && !anyHold) {
        return fail("the points are all in one place", "points");
    }

    std::vector<double> s(n); // arc at each point
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = spline.arcAtPoint(i);
    }

    // ---- timing --------------------------------------------------------------------------------------------------
    std::vector<PathStop> stops(n);
    std::vector<Stretch> stretches;
    stops[0].arc = s[0];
    stops[0].arrive = points[0].time.value_or(settings.startTime);
    stops[0].depart = stops[0].arrive + points[0].hold;

    std::vector<std::size_t> stopIdx;
    for (std::size_t i = 0; i < n; ++i) {
        if (i == 0 || i == n - 1 || points[i].hold > 0.0) {
            stopIdx.push_back(i);
        }
    }
    for (std::size_t k = 0; k + 1 < stopIdx.size(); ++k) {
        const std::size_t a = stopIdx[k], b = stopIdx[k + 1];
        const double depart = stops[a].depart;
        const double stretchLen = s[b] - s[a];
        Stretch st;
        st.first = a;
        st.last = b;
        st.t0 = depart;
        st.arc0 = s[a];
        const bool first = a == 0, last = b == n - 1;
        double rIn = 0.0, rOut = 0.0;
        if (eased) {
            rIn = (first ? (settings.ease == Ease::In || settings.ease == Ease::InOut) : true) ? settings.easeSeconds : 0.0;
            rOut = (last ? (settings.ease == Ease::Out || settings.ease == Ease::InOut) : true) ? settings.easeSeconds : 0.0;
        }
        const auto interiorPinned = [&]() -> std::optional<std::size_t> {
            for (std::size_t i = a + 1; i < b; ++i) {
                if (points[i].time) {
                    return i;
                }
            }
            return std::nullopt;
        };
        if (rIn > 0.0 || rOut > 0.0) {
            if (const auto pin = interiorPinned()) {
                return fail("a point inside an eased run cannot have its own time; give the run's ends the times, or use ease none",
                            fmt::format("points[{}].time", *pin));
            }
            double duration;
            double v;
            if (points[b].time) {
                duration = *points[b].time - depart;
                if (!(duration > 1e-3)) {
                    return fail("times must increase along the path", fmt::format("points[{}].time", b));
                }
                double r = rIn + rOut;
                if (r > duration) {
                    rIn *= duration / r;
                    rOut *= duration / r;
                }
                v = stretchLen > kEps ? stretchLen / (duration - (rIn + rOut) / 2.0) : 0.0;
            } else {
                v = settings.speed;
                const double need = (rIn + rOut) / 2.0 * v; // arc the ramps use
                if (need > stretchLen && need > kEps) {
                    const double f = stretchLen / need;
                    rIn *= f;
                    rOut *= f;
                }
                duration = stretchLen > kEps ? stretchLen / v + (rIn + rOut) / 2.0 : 0.0;
            }
            st.eased = true;
            st.duration = duration;
            st.v = v;
            st.rIn = rIn;
            st.rOut = rOut;
            st.t1 = depart + duration;
            for (std::size_t i = a + 1; i <= b; ++i) {
                // Invert the profile for the arrival at point i by bisection: monotone in t.
                const double target = s[i] - s[a];
                double lo = 0.0, hi = duration;
                for (int it = 0; it < 60; ++it) {
                    const double mid = (lo + hi) / 2.0;
                    (trapezoidArc(mid, duration, v, rIn, rOut) < target ? lo : hi) = mid;
                }
                stops[i].arrive = depart + (i == b ? duration : (lo + hi) / 2.0);
            }
        } else {
            // Anchors: the stretch's points, each with a time when pinned.
            std::vector<std::optional<double>> when(b - a + 1);
            when[0] = depart;
            for (std::size_t i = a + 1; i < b; ++i) {
                when[i - a] = points[i].time;
            }
            when[b - a] = points[b].time;
            // The end, when unpinned, follows the last pinned point at the cruise speed.
            if (!when[b - a]) {
                std::size_t lastPinned = 0;
                for (std::size_t i = 0; i < b - a; ++i) {
                    if (when[i]) {
                        lastPinned = i;
                    }
                }
                when[b - a] = *when[lastPinned] + (s[b] - s[a + lastPinned]) / settings.speed;
            }
            // Pinned times must climb.
            double prev = depart;
            for (std::size_t i = 1; i <= b - a; ++i) {
                if (points[a + i].time) {
                    if (!(*points[a + i].time > prev)) {
                        return fail("times must increase along the path", fmt::format("points[{}].time", a + i));
                    }
                    prev = *points[a + i].time;
                }
            }
            // Fill the unpinned between pinned ones by arc (constant speed) or by control span (equal time per span).
            const auto metric = [&](std::size_t i) { return settings.constantSpeed ? s[a + i] : static_cast<double>(a + i); };
            std::size_t from = 0;
            for (std::size_t i = 1; i <= b - a; ++i) {
                if (!when[i]) {
                    continue;
                }
                const double m0 = metric(from), m1 = metric(i);
                for (std::size_t j = from + 1; j < i; ++j) {
                    const double f = m1 - m0 > kEps ? (metric(j) - m0) / (m1 - m0) : 0.0;
                    when[j] = *when[from] + f * (*when[i] - *when[from]);
                }
                from = i;
            }
            st.byArc = settings.constantSpeed;
            for (std::size_t i = 0; i <= b - a; ++i) {
                st.anchors.emplace_back(*when[i], metric(i));
                if (i > 0) {
                    stops[a + i].arrive = *when[i];
                }
            }
            st.t1 = *when[b - a];
        }
        for (std::size_t i = a + 1; i < b; ++i) {
            stops[i].depart = stops[i].arrive; // interior points have no hold
        }
        stops[b].depart = stops[b].arrive + points[b].hold;
        stops[b].arc = s[b];
        for (std::size_t i = a + 1; i < b; ++i) {
            stops[i].arc = s[i];
        }
        stretches.push_back(std::move(st));
    }

    // ---- the pose at a time --------------------------------------------------------------------------------------
    const double tStart = stops[0].arrive;
    const double tEnd = stops[n - 1].depart;

    // Control-span coordinate at time t.
    const auto uAt = [&](double t) -> double {
        if (t <= stops[0].depart) {
            return 0.0;
        }
        for (const Stretch& st : stretches) {
            if (t < st.t0) {
                return static_cast<double>(st.first); // standing at the stop before this stretch
            }
            if (t > st.t1 + kEps) {
                continue;
            }
            if (st.eased) {
                const double arc = st.arc0 + trapezoidArc(t - st.t0, st.duration, st.v, st.rIn, st.rOut);
                return spline.uAtArc(arc);
            }
            const auto& an = st.anchors;
            for (std::size_t i = 1; i < an.size(); ++i) {
                if (t <= an[i].first + kEps) {
                    const double span = an[i].first - an[i - 1].first;
                    const double f = span > kEps ? std::clamp((t - an[i - 1].first) / span, 0.0, 1.0) : 1.0;
                    const double m = an[i - 1].second + f * (an[i].second - an[i - 1].second);
                    return st.byArc ? spline.uAtArc(m) : m;
                }
            }
            return static_cast<double>(st.last);
        }
        return static_cast<double>(n - 1);
    };

    const auto alongAim = [&](double u) {
        const double arc = spline.arcAtU(u);
        return spline.pointAtArc(arc + settings.lookAheadMetres);
    };
    const auto pointAim = [&](std::size_t i) { return points[i].lookAt ? *points[i].lookAt : alongAim(static_cast<double>(i)); };
    const auto aimAt = [&](double u) -> glm::vec3 {
        std::size_t seg = static_cast<std::size_t>(std::floor(u + 1e-9));
        if (seg >= n - 1) {
            seg = n - 2;
        }
        if (!points[seg].lookAt && !points[seg + 1].lookAt) {
            return alongAim(u);
        }
        const float f = static_cast<float>(std::clamp(u - static_cast<double>(seg), 0.0, 1.0));
        const float w = f * f * (3.0f - 2.0f * f);
        return glm::mix(pointAim(seg), pointAim(seg + 1), w);
    };

    // ---- the keys ------------------------------------------------------------------------------------------------
    std::vector<double> times;
    for (double t = tStart; t < tEnd - 1e-9; t += settings.keyIntervalSeconds) {
        times.push_back(t);
    }
    times.push_back(tEnd);
    for (const PathStop& st : stops) {
        times.push_back(st.arrive);
        times.push_back(st.depart);
    }
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end(), [](double x, double y) { return y - x < 1e-6; }), times.end());

    Path path;
    path.lengthMetres = L;
    path.startTime = tStart;
    path.endTime = tEnd;
    path.stops = stops;
    path.keys.reserve(times.size());
    for (const double t : times) {
        const double u = uAt(t);
        PathKey key;
        key.time = t;
        key.position = spline.position(u);
        key.target = aimAt(u);
        path.keys.push_back(key);
    }
    return PathResult{std::move(path), {}, {}};
}

PathKey sampleKeys(const Path& path, double time) {
    const auto& k = path.keys;
    if (k.empty()) {
        return {};
    }
    if (time <= k.front().time) {
        return k.front();
    }
    if (time >= k.back().time) {
        return k.back();
    }
    const auto it = std::upper_bound(k.begin(), k.end(), time, [](double t, const PathKey& key) { return t < key.time; });
    const PathKey& b = *it;
    const PathKey& a = *(it - 1);
    const float f = static_cast<float>((time - a.time) / (b.time - a.time));
    PathKey out;
    out.time = time;
    out.position = glm::mix(a.position, b.position, f);
    out.target = glm::mix(a.target, b.target, f);
    return out;
}

} // namespace avgen::scene::camerapath
