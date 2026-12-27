#include "contact/flight.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>

namespace avgen::contact {

namespace {

constexpr double kStep = 1.0 / 480.0;
constexpr double kLongest = 12.0;   // seconds; what has not come to rest by then is left where it is
constexpr float kSkin = 0.0005f;    // metres it may be into a surface
constexpr float kNear = 0.002f;     // and how near counts as on it
constexpr float kBounces = 0.25f;   // metres a second; slower than this it does not bounce
constexpr double kStill = 0.15;     // seconds it has to be still
constexpr double kRolls = 1.0;      // seconds it goes down a slope as it likes
constexpr float kSlope = 0.5f;      // upwards part of a surface that a thing can lie on
constexpr double kApart = 0.1;       // seconds in the air between two landings; less is one
constexpr float kFarDown = 200.0f;  // metres

// The compiler works out some sines by itself and leaves others to the library, whose last digit is another. A flight has to
// be the same from every build, so this is only sums and products.
void sineOf(double x, double& sine, double& cosine) {
    constexpr double kRound = 6.283185307179586;
    const double q = 0.25 * (x - kRound * std::floor(x / kRound + 0.5));
    const double qq = q * q;
    double s = q * (1.0 - qq / 6.0 * (1.0 - qq / 20.0 * (1.0 - qq / 42.0 * (1.0 - qq / 72.0 * (1.0 - qq / 110.0 * (1.0 - qq / 156.0))))));
    double c = 1.0 - qq / 2.0 * (1.0 - qq / 12.0 * (1.0 - qq / 30.0 * (1.0 - qq / 56.0 * (1.0 - qq / 90.0 * (1.0 - qq / 132.0)))));
    for (int twice = 0; twice < 2; ++twice) {
        const double both = 2.0 * s * c;
        c = c * c - s * s;
        s = both;
    }
    sine = s;
    cosine = c;
}

glm::quat turned(const glm::quat& q, const glm::vec3& spin, float t) {
    const float rate = glm::length(spin);
    if (rate * t < 1e-9f) {
        return q;
    }
    double s = 0.0;
    double c = 1.0;
    sineOf(0.5 * static_cast<double>(rate) * static_cast<double>(t), s, c);
    return glm::normalize(glm::quat(static_cast<float>(c), spin * (static_cast<float>(s) / rate)) * q);
}

struct State {
    glm::vec3 x{0.0f};
    glm::quat q{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 v{0.0f};
    glm::vec3 w{0.0f};
};

State after(const State& s, const glm::vec3& pull, float t) {
    return {s.x + s.v * t + 0.5f * pull * t * t, turned(s.q, s.w, t), s.v + pull * t, s.w};
}

struct Touch {
    glm::vec3 arm{0.0f}; // from the middle
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    float in = 0.0f;      // metres; under 0: that far from it
    float leave = 0.0f;   // the speed it is to leave with
    float pushed = 0.0f;
    glm::vec3 rubbed{0.0f};
};

} // namespace

Outline outlineOf(std::span<const glm::vec3> vertices) {
    Outline out;
    if (vertices.empty()) {
        return out;
    }
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    for (const glm::vec3& v : vertices) {
        lo = glm::min(lo, v);
        hi = glm::max(hi, v);
    }
    out.middle = 0.5f * (lo + hi);
    const glm::vec3 size = hi - lo;
    const glm::vec3 inside = glm::max(size, glm::vec3(0.02f * std::max({size.x, size.y, size.z}))); // a sheet still has a thickness to turn about
    out.inertia = glm::vec3(inside.y * inside.y + inside.z * inside.z, inside.x * inside.x + inside.z * inside.z, inside.x * inside.x + inside.y * inside.y) / 12.0f;
    // Of a model with very many points, the furthest out in each direction is enough to look among.
    const glm::vec3 even = 1.0f / glm::max(size, glm::vec3(1e-3f));
    std::vector<std::size_t> among(vertices.size());
    std::iota(among.begin(), among.end(), std::size_t{0});
    constexpr std::size_t kMany = 4000;
    if (vertices.size() > kMany) {
        constexpr int kAcross = 24; // of each side of a cube around it
        struct Cell {
            float far = -1.0f;
            std::size_t vertex = 0;
        };
        std::vector<Cell> cells(6 * kAcross * kAcross);
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            const glm::vec3 p = (vertices[i] - out.middle) * even;
            const glm::vec3 a = glm::abs(p);
            const int axis = a.x >= a.y && a.x >= a.z ? 0 : a.y >= a.z ? 1 : 2;
            if (a[axis] < 1e-6f) {
                continue;
            }
            const auto part = [&](int k) { return std::clamp(static_cast<int>((p[(axis + k) % 3] / a[axis] + 1.0f) * 0.5f * kAcross), 0, kAcross - 1); };
            Cell& cell = cells[static_cast<std::size_t>(((axis * 2 + (p[axis] > 0.0f ? 1 : 0)) * kAcross + part(1)) * kAcross + part(2))];
            if (const float far = glm::dot(p, p); far > cell.far) {
                cell = {far, i};
            }
        }
        among.clear();
        for (const Cell& cell : cells) {
            if (cell.far >= 0.0f) {
                among.push_back(cell.vertex);
            }
        }
    }
    std::vector<std::size_t> kept;
    const auto furthest = [&](const glm::vec3& way) {
        std::size_t best = vertices.size();
        float most = std::numeric_limits<float>::lowest();
        for (const std::size_t i : among) {
            const float d = glm::dot(vertices[i] - out.middle, way);
            if (d > most + 1e-5f) {
                most = d;
                best = i;
            }
        }
        if (best < vertices.size() && std::none_of(kept.begin(), kept.end(), [&](std::size_t k) { return glm::length(vertices[k] - vertices[best]) < 1e-4f; })) {
            kept.push_back(best);
        }
    };
    constexpr int kWays = 640;
    for (int i = 0; i < kWays; ++i) { // evenly over a sphere
        const float y = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / kWays;
        const float r = std::sqrt(std::max(0.0f, 1.0f - y * y));
        const float a = 2.39996323f * static_cast<float>(i);
        double sine = 0.0;
        double cosine = 1.0;
        sineOf(static_cast<double>(a), sine, cosine);
        furthest({r * static_cast<float>(cosine), y, r * static_cast<float>(sine)});
    }
    for (int k = 0; k < 8; ++k) { // the corners a box has
        furthest(glm::vec3((k & 1) != 0 ? 1.0f : -1.0f, (k & 2) != 0 ? 1.0f : -1.0f, (k & 4) != 0 ? 1.0f : -1.0f) * even);
    }
    for (const std::size_t i : kept) {
        out.points.push_back(vertices[i]);
    }
    // A long thing touches between its ends too, where a model has few points or none: a straight line from one to the next.
    const int along = size.x >= size.y && size.x >= size.z ? 0 : size.y >= size.z ? 1 : 2;
    const float across = std::max(size[(along + 1) % 3], size[(along + 2) % 3]);
    out.slender = size[along] > 4.0f * across;
    if (out.slender) {
        constexpr int kSlabs = 9;
        const float length = size[along] / kSlabs;
        for (int side = 0; side < 4; ++side) {
            glm::vec3 way(0.0f);
            way[(along + 1 + side / 2) % 3] = side % 2 != 0 ? 1.0f : -1.0f;
            std::array<std::optional<glm::vec3>, kSlabs> edge;
            for (const glm::vec3& v : vertices) {
                std::optional<glm::vec3>& at = edge[static_cast<std::size_t>(std::clamp(static_cast<int>((v[along] - lo[along]) / length), 0, kSlabs - 1))];
                if (!at || glm::dot(v - *at, way) > 1e-5f) {
                    at = v;
                }
            }
            for (int k = 1; k + 1 < kSlabs; ++k) {
                if (edge[static_cast<std::size_t>(k)]) {
                    out.points.push_back(*edge[static_cast<std::size_t>(k)]);
                    continue;
                }
                int before = k - 1;
                int after = k + 1;
                while (!edge[static_cast<std::size_t>(before)]) { // both ends have some: the box is of these points
                    --before;
                }
                while (!edge[static_cast<std::size_t>(after)]) {
                    ++after;
                }
                const glm::vec3 a = *edge[static_cast<std::size_t>(before)];
                const glm::vec3 b = *edge[static_cast<std::size_t>(after)];
                const float t = (lo[along] + (static_cast<float>(k) + 0.5f) * length - a[along]) / (b[along] - a[along]);
                out.points.push_back(a + t * (b - a));
            }
        }
    }
    for (const glm::vec3& p : out.points) {
        out.reach = std::max(out.reach, glm::length(p - out.middle));
    }
    return out;
}

Flight::Pose Flight::at(double seconds) const {
    if (pieces_.empty()) {
        return {};
    }
    const auto next = std::upper_bound(pieces_.begin(), pieces_.end(), seconds, [](double t, const Piece& p) { return t < p.at; });
    const Piece& p = next == pieces_.begin() ? pieces_.front() : *(next - 1);
    const auto t = static_cast<float>(std::max(0.0, seconds - p.at));
    const State s = after({p.middle, p.rotation, p.velocity, p.spin}, p.pull, t);
    return {s.x - s.q * middle_, s.q};
}

Flight fly(const Outline& outline, const Release& release, const Surroundings& around, bool untilStruck) {
    Flight out;
    out.middle_ = outline.middle;
    if (!outline.valid()) {
        return out;
    }
    std::vector<glm::vec3> arms;
    for (const glm::vec3& p : outline.points) {
        arms.push_back(p - outline.middle);
    }
    State s{release.position + release.rotation * outline.middle, glm::normalize(release.rotation), release.velocity, release.spin};
    const float lowest = s.x.y - kFarDown;
    const auto pullAt = [&](const State& at) {
        const glm::vec3 down(0.0f, -release.gravity, 0.0f);
        const float under = around.depth ? around.depth(at.x) : 0.0f;
        out.sank_ = out.sank_ || under > 0.0f;
        return under > 0.0f ? 0.35f * down - 3.0f * at.v : down; // it sinks
    };
    // Where it is into something, or as good as on it.
    std::vector<Touch> touches;
    const auto look = [&](const State& at, float near) {
        touches.clear();
        if (around.clear && around.clear(at.x, outline.reach + 4.0f * near)) {
            return std::numeric_limits<float>::lowest();
        }
        float most = std::numeric_limits<float>::lowest();
        for (const glm::vec3& a : arms) {
            const glm::vec3 arm = at.q * a;
            const float length = glm::length(arm);
            if (length < 1e-5f) {
                continue;
            }
            const std::optional<Struck> hit = around.strike(at.x, at.x + arm * ((length + 4.0f * near) / length));
            if (!hit) {
                continue;
            }
            const float in = glm::dot(hit->point - (at.x + arm), hit->normal);
            if (in < -near) {
                continue;
            }
            touches.push_back({.arm = arm, .normal = hit->normal, .in = in});
            most = std::max(most, in);
        }
        return most;
    };
    const auto turnedBy = [&](const State& at, const glm::vec3& push) { // the change of spin a push gives
        return at.q * ((glm::inverse(at.q) * push) / outline.inertia);
    };
    const auto weight = [&](const State& at, const Touch& c, const glm::vec3& way) {
        return 1.0f + glm::dot(glm::cross(turnedBy(at, glm::cross(c.arm, way)), c.arm), way);
    };
    const auto keep = [&](double t, const State& at, const glm::vec3& pull) { out.pieces_.push_back({t, at.x, at.q, at.v, at.w, pull}); };

    double now = 0.0;
    double still = 0.0;
    glm::vec3 pull = pullAt(s);
    keep(now, s, pull);
    double began = now; // of the piece that is under way
    State start = s;
    bool lost = false;
    bool lying = false;
    const auto under = [&](const State& at) { // how far its lowest point is under water, and where that is
        std::pair<float, glm::vec3> found{0.0f, at.x};
        if (!around.depth || around.depth(at.x - glm::vec3(0.0f, outline.reach, 0.0f)) <= 0.0f) {
            return found;
        }
        for (const glm::vec3& a : arms) {
            const glm::vec3 p = at.x + at.q * a;
            found.second = p.y < found.second.y ? p : found.second;
        }
        found.first = std::max(around.depth(found.second), 0.0f);
        return found;
    };
    double down = -1.0; // when it was last on something
    std::size_t came = 0;  // the landing that it is on
    bool wet = under(s).first > 0.0f;
    const auto stays = [&] {
        if (down >= 0.0 && now - down <= kApart) {
            out.landings_[came].left = std::numeric_limits<double>::infinity();
        }
    };
    while (now < kLongest) {
        State then = after(start, pull, static_cast<float>(now + kStep - began));
        // Far from everything there is nothing to look for.
        double step = kStep;
        const float speed = glm::length(then.v) + glm::length(then.w) * outline.reach;
        // On the ground already, a corner that swings down is met before it is in it.
        float in = look(then, lying ? std::max(kNear, speed * static_cast<float>(kStep)) : kNear);
        if (in > kSkin && !lying && speed * static_cast<float>(kStep) > kSkin) { // it met something on the way
            double lo = 0.0;
            double hi = kStep;
            for (int k = 0; k < 6; ++k) {
                const double mid = 0.5 * (lo + hi);
                (look(after(start, pull, static_cast<float>(now + mid - began)), kNear) > kSkin ? hi : lo) = mid;
            }
            step = hi;
            then = after(start, pull, static_cast<float>(now + step - began));
            in = look(then, kNear);
        }
        s = then;
        now += step;
        if (s.x.y < lowest) {
            lost = true;
            break;
        }
        lying = !touches.empty();
        if (!wet) {
            if (const auto [deep, low] = under(s); deep > 0.0f) {
                wet = true;
                out.landings_.push_back({.at = now, .left = now + kApart, .point = low + glm::vec3(0.0f, deep, 0.0f), .speed = std::max(-s.v.y, 0.0f), .water = true});
            }
        }
        if (touches.empty()) {
            still = 0.0;
            if (around.depth && (out.sank_ || around.depth(s.x) > 0.0f)) {
                pull = pullAt(s);
                if (untilStruck) {
                    out.struck_ = now;
                    out.struckAt_ = s.x;
                    keep(now, s, glm::vec3(0.0f));
                    return out;
                }
                keep(now, s, pull);
                began = now;
                start = s;
            }
            continue;
        }
        if (out.struck_ < 0.0) {
            out.struck_ = now;
            glm::vec3 low = s.x;
            float most = std::numeric_limits<float>::lowest();
            for (const Touch& c : touches) {
                if (c.in > most) {
                    most = c.in;
                    low = s.x + c.arm;
                }
            }
            out.struckAt_ = low;
            if (untilStruck) {
                keep(now, s, glm::vec3(0.0f));
                return out;
            }
            // What is slender does not stay on its end: nothing is let go that true.
            const float up = glm::dot(s.x - low, glm::vec3(0.0f, 1.0f, 0.0f));
            const glm::vec3 lean = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), s.x - low);
            if (up > 0.95f * outline.reach && outline.slender && glm::length(lean) < 0.1f * up && glm::length(s.w) < 0.3f) {
                const glm::vec3 way = glm::length(lean) > 0.01f * up ? glm::normalize(lean) : s.q * glm::vec3(outline.inertia.x > outline.inertia.z ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 0.0f, 1.0f));
                s.w += 0.3f * way;
            }
        }
        const Touch* on = nullptr; // what it comes down on: the hardest
        float hardest = 0.0f;
        for (const Touch& c : touches) {
            const float towards = std::max(-glm::dot(s.v + glm::cross(s.w, c.arm), c.normal), 0.0f);
            if (c.normal.y > kSlope && c.in > -kNear && (on == nullptr || towards > hardest)) {
                on = &c;
                hardest = towards;
            }
        }
        if (on != nullptr) {
            if (down < 0.0 || now - down > kApart) {
                out.landings_.push_back({.at = now, .point = s.x + on->arm + on->in * on->normal, .normal = on->normal, .speed = hardest});
                came = out.landings_.size() - 1;
            }
            down = now;
            out.landings_[came].left = now;
        }
        for (Touch& c : touches) {
            const float towards = -glm::dot(s.v + glm::cross(s.w, c.arm), c.normal);
            c.leave = towards > kBounces && c.in > -kNear ? release.bounce * towards : 0.0f;
        }
        for (int round = 0; round < 24; ++round) {
            for (Touch& c : touches) {
                const glm::vec3 moves = s.v + glm::cross(s.w, c.arm);
                const float w = weight(s, c, c.normal);
                const float room = c.in < 0.0f ? -c.in / static_cast<float>(kStep) : 0.0f; // it may still come that far
                const float push = std::max(c.pushed + (c.leave - room - glm::dot(moves, c.normal)) / w, 0.0f) - c.pushed;
                c.pushed += push;
                s.v += push * c.normal;
                s.w += turnedBy(s, glm::cross(c.arm, push * c.normal));
                const glm::vec3 slides = s.v + glm::cross(s.w, c.arm);
                const glm::vec3 side = slides - glm::dot(slides, c.normal) * c.normal;
                const float slip = glm::length(side);
                if (slip > 1e-6f) {
                    const glm::vec3 way = side / slip;
                    glm::vec3 rub = c.rubbed - way * (slip / weight(s, c, way));
                    const float most = release.friction * c.pushed;
                    if (glm::length(rub) > most) {
                        rub *= most / std::max(glm::length(rub), 1e-9f);
                    }
                    const glm::vec3 more = rub - c.rubbed;
                    c.rubbed = rub;
                    s.v += more;
                    s.w += turnedBy(s, glm::cross(c.arm, more));
                }
            }
        }
        // What lies on something loses its turning: nothing rolls for ever.
        s.w /= 1.0f + 2.0f * static_cast<float>(step);
        // Out of what it is into, a little at a time so that nothing is seen to jump.
        if (in > kSkin) {
            glm::vec3 out1(0.0f);
            for (const Touch& c : touches) {
                const float want = c.in - kSkin - glm::dot(out1, c.normal);
                if (want > 0.0f) {
                    out1 += want * c.normal;
                }
            }
            const float far = glm::length(out1);
            s.x += far > 0.0005f ? out1 * (0.0005f / far) : out1;
        }
        const bool quiet = glm::length(s.v) < 0.04f && glm::length(s.w) * outline.reach < 0.06f;
        still = quiet ? still + step : 0.0;
        if (still >= kStill) {
            s.v = glm::vec3(0.0f);
            s.w = glm::vec3(0.0f);
            keep(now, s, glm::vec3(0.0f));
            stays();
            return out;
        }
        pull = pullAt(s);
        // Nothing rolls down a slope to the end of the show: the slope lets go of it little by little, and it settles as on a floor.
        glm::vec3 lies(0.0f);
        for (const Touch& c : touches) {
            lies += c.normal.y > kSlope ? c.normal : glm::vec3(0.0f);
        }
        if (glm::length(lies) > 1e-3f) {
            lies = glm::normalize(lies);
            const float held = glm::smoothstep(0.0f, 1.5f, static_cast<float>(now - out.struck_ - kRolls));
            out.held_ = out.held_ || (held > 0.0f && lies.y < 0.99f);
            pull -= held * (pull - glm::dot(pull, lies) * lies);
        }
        keep(now, s, pull);
        began = now;
        start = s;
    }
    if (!lost) {
        stays();
    }
    out.ends_ = lost ? Flight::Ends::Lost : Flight::Ends::StillMoving;
    s.v = glm::vec3(0.0f);
    s.w = glm::vec3(0.0f);
    keep(now, s, glm::vec3(0.0f));
    return out;
}

} // namespace avgen::contact
