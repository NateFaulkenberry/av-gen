#include "footage/split.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>

namespace avgen::footage {

namespace {

constexpr double kSeen = 0.2;            // a joint Vision is at least this sure of
constexpr double kShortestMove = 0.5;    // seconds
constexpr double kShortestStill = 1.5;
constexpr double kPause = 0.45;          // calm for this long ends a movement
constexpr double kLong = 12.0;           // a movement longer than this gets places to cut
constexpr double kPassing = 0.35;        // a problem shorter than this is a slip of the finder
constexpr double kCut = 0.9;             // a cut changes the picture more than this, and twice as much as the looks around it
constexpr double kCameraMoves = 0.015;   // of the picture's width, in about a second

double middle(std::vector<double> v, double at = 0.5) {
    if (v.empty()) {
        return 0.0;
    }
    const auto k = static_cast<std::ptrdiff_t>(std::clamp(at, 0.0, 1.0) * static_cast<double>(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[static_cast<std::size_t>(k)];
}

struct Point {
    double x = 0.0, y = 0.0;
};
using Body = std::array<Point, kParts>;

// The joints in body heights, a joint that was not seen where it last was, single wrong readings taken out.
std::vector<Body> bodies(const std::vector<Look>& looks, double aspect, double height) {
    const std::size_t n = looks.size();
    std::vector<Body> out(n);
    for (std::size_t j = 0; j < kParts; ++j) {
        std::vector<Point> raw(n);
        std::ptrdiff_t last = -1;
        for (std::size_t i = 0; i < n; ++i) {
            const Joint& q = looks[i].person.joints[j];
            if (looks[i].person.found && q.confidence >= kSeen) {
                raw[i] = {q.x * aspect / height, q.y / height};
                if (last < 0) {
                    std::fill(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(i), raw[i]);
                }
                last = static_cast<std::ptrdiff_t>(i);
            } else if (last >= 0) {
                raw[i] = raw[static_cast<std::size_t>(last)];
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t a = i == 0 ? 0 : i - 1;
            const std::size_t b = std::min(n - 1, i + 1);
            out[i][j] = {std::max(std::min(raw[a].x, raw[b].x), std::min(std::max(raw[a].x, raw[b].x), raw[i].x)),
                         std::max(std::min(raw[a].y, raw[b].y), std::min(std::max(raw[a].y, raw[b].y), raw[i].y))};
        }
    }
    return out;
}

// How fast the body moves: the mean of its four fastest joints, evened out over a fifth of a second.
std::vector<double> speeds(const std::vector<Body>& b, double rate) {
    const std::size_t n = b.size();
    std::vector<double> raw(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t p = i == 0 ? 0 : i - 1;
        const std::size_t q = std::min(n - 1, i + 1);
        if (q == p) {
            continue;
        }
        std::array<double, kParts> v{};
        for (std::size_t j = 0; j < kParts; ++j) {
            v[j] = std::hypot(b[q][j].x - b[p][j].x, b[q][j].y - b[p][j].y) * rate / static_cast<double>(q - p);
        }
        std::ranges::sort(v, std::greater<>());
        raw[i] = (v[0] + v[1] + v[2] + v[3]) / 4.0;
    }
    const double sigma = 0.2 * rate;
    const int reach = std::max(1, static_cast<int>(std::ceil(2.5 * sigma)));
    std::vector<double> out(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        double sum = 0.0;
        double weight = 0.0;
        for (int k = -reach; k <= reach; ++k) {
            const auto at = static_cast<std::ptrdiff_t>(i) + k;
            if (at < 0 || at >= static_cast<std::ptrdiff_t>(n)) {
                continue;
            }
            const double w = std::exp(-0.5 * (k / sigma) * (k / sigma));
            sum += w * raw[static_cast<std::size_t>(at)];
            weight += w;
        }
        out[i] = sum / weight;
    }
    return out;
}

// The feet are judged by the ankles: a box often touches the edge while both shoes can still be seen.
bool feetOut(const Sighting& s) {
    const Joint& l = s.joints[static_cast<std::size_t>(Part::AnkleL)];
    const Joint& r = s.joints[static_cast<std::size_t>(Part::AnkleR)];
    const double sole = 0.035 * s.box.h; // from the ankle to the ground
    const bool seenL = l.confidence >= 0.3;
    const bool seenR = r.confidence >= 0.3;
    if (!seenL && !seenR) {
        return s.box.y + s.box.h > 0.97;
    }
    return std::max(seenL ? l.y : 0.0, seenR ? r.y : 0.0) + sole > 1.005;
}

// Where the body jumps, from its joints in body heights (y goes down).
std::vector<Jump> jumpsIn(const std::vector<Look>& looks, const std::vector<Body>& b, std::size_t lo, std::size_t hi, double rate) {
    constexpr double kOnToes = 0.045; // the ankles rise this much before the feet leave the floor
    constexpr double kFeet = 0.08;
    constexpr double kBody = 0.03;
    const auto y = [&](std::size_t i, Part p) { return b[i][static_cast<std::size_t>(p)].y; };
    const auto feet = [&](std::size_t i) { return std::max(y(i, Part::AnkleL), y(i, Part::AnkleR)); }; // the lower one
    const auto reach = static_cast<std::size_t>(std::lround(0.8 * rate));
    // Above the floor on both sides in time, so somebody who walks away from the camera does not rise.
    std::vector<double> up(b.size(), 0.0);
    for (std::size_t i = lo; i < hi; ++i) {
        double before = feet(i);
        double after = before;
        for (std::size_t k = 1; k <= reach; ++k) {
            before = i >= lo + k ? std::max(before, feet(i - k)) : before;
            after = i + k < hi ? std::max(after, feet(i + k)) : after;
        }
        up[i] = std::min(before, after) - feet(i);
    }
    std::vector<Jump> out;
    for (std::size_t i = lo; i < hi; ++i) {
        if (up[i] <= kOnToes) {
            continue;
        }
        std::size_t z = i;
        while (z + 1 < hi && up[z + 1] > kOnToes) {
            ++z;
        }
        const std::size_t a = i;
        i = z;
        if (a == lo || z + 1 >= hi) {
            continue; // it does not begin or end in the footage
        }
        const std::size_t p = a - 1;
        const std::size_t q = z + 1;
        const double ta = (static_cast<double>(p) + (kOnToes - up[p]) / (up[a] - up[p])) / rate;
        const double tz = (static_cast<double>(z) + (up[z] - kOnToes) / (up[z] - up[q])) / rate;
        double hips = 0.0; // over the line from the take-off to the landing
        bool onHands = false; // a cartwheel, a handstand
        for (std::size_t k = a; k <= z; ++k) {
            const double w = static_cast<double>(k - p) / static_cast<double>(q - p);
            hips = std::max(hips, y(p, Part::Hips) * (1.0 - w) + y(q, Part::Hips) * w - y(k, Part::Hips));
            onHands = onHands || std::max(y(k, Part::WristL), y(k, Part::WristR)) > feet(k) + up[k] - 0.05;
        }
        const double feetUp = *std::max_element(up.begin() + static_cast<std::ptrdiff_t>(a), up.begin() + static_cast<std::ptrdiff_t>(q));
        const bool still = std::all_of(looks.begin() + static_cast<std::ptrdiff_t>(a), looks.begin() + static_cast<std::ptrdiff_t>(q),
                                       [](const Look& l) { return l.person.found && l.camera <= kCameraMoves; });
        if (still && feetUp >= kFeet && hips >= kBody && !onHands && tz - ta >= 0.12 && tz - ta <= 1.2) {
            const double start = looks[lo].person.seconds - static_cast<double>(lo) / rate;
            out.push_back({start + ta, start + tz, std::min(hips, feetUp)});
        }
    }
    return out;
}

// Where a hand seems to rest on the floor or on the body.
std::vector<Touch> touchesIn(const std::vector<Look>& looks, const std::vector<Body>& b, std::size_t lo, std::size_t hi, double rate) {
    const auto at = [&](std::size_t i, Part p) { return b[i][static_cast<std::size_t>(p)]; };
    const auto apart = [](Point p, Point q) { return std::hypot(p.x - q.x, p.y - q.y); };
    const auto where = [&](std::size_t i, Part shoulder, Part elbow, Part wrist) -> const char* {
        const Sighting& s = looks[i].person;
        if (!s.found || s.joints[static_cast<std::size_t>(wrist)].confidence < 0.3) {
            return nullptr;
        }
        const Point w = at(i, wrist);
        if (w.y > std::max(at(i, Part::AnkleL).y, at(i, Part::AnkleR).y) - 0.07) {
            return "the floor";
        }
        const Point e = at(i, elbow);
        const Point palm{w.x + 0.35 * (w.x - e.x), w.y + 0.35 * (w.y - e.y)}; // the joint is the wrist; what touches is further on
        const auto reaches = [&](Part p, double most) { return std::min(apart(w, at(i, p)), apart(palm, at(i, p))) < most; };
        if (reaches(Part::KneeL, 0.09) || reaches(Part::KneeR, 0.09)) {
            return "the hips or legs"; // somebody who bends down has the two close together in a flat picture
        }
        const double upper = apart(at(i, shoulder), at(i, elbow));
        const double lower = apart(at(i, elbow), w);
        const bool bent = apart(at(i, shoulder), w) < 0.93 * (upper + lower); // an arm that hangs has its hand beside the hip too
        if (bent && std::min(apart(w, at(i, Part::HipL)), apart(w, at(i, Part::HipR))) < 0.115) {
            return "the hips or legs";
        }
        return bent && apart(w, at(i, Part::Nose)) < 0.09 ? "the face" : nullptr;
    };
    std::vector<Touch> out;
    for (const auto& [shoulder, elbow, wrist] : {std::array{Part::ShoulderL, Part::ElbowL, Part::WristL}, std::array{Part::ShoulderR, Part::ElbowR, Part::WristR}}) {
        for (std::size_t i = lo; i < hi; ++i) {
            const char* on = where(i, shoulder, elbow, wrist);
            if (on == nullptr) {
                continue;
            }
            std::size_t z = i;
            for (std::size_t k = i + 1; k < hi && k <= z + 2; ++k) { // one look between that says otherwise is a slip
                const char* next = where(k, shoulder, elbow, wrist);
                z = next != nullptr && std::string_view(next) == on ? k : z;
            }
            const double from = looks[i].person.seconds;
            const double to = looks[z].person.seconds;
            i = z;
            if (to - from < 0.4 - 0.5 / rate) {
                continue;
            }
            const auto same = std::ranges::find_if(out, [&](const Touch& t) { return t.on == on && t.from <= to && from <= t.to; }); // both hands
            if (same != out.end()) {
                same->from = std::min(same->from, from);
                same->to = std::max(same->to, to);
            } else {
                out.push_back({from, to, on});
            }
        }
    }
    std::ranges::sort(out, {}, &Touch::from);
    return out;
}

const char* wrongWith(const Look& look) {
    const Sighting& s = look.person;
    if (!s.found) {
        return "nobody can be seen";
    }
    if (s.people > 1) {
        return "there are two people in the picture";
    }
    if (look.camera > kCameraMoves) {
        return "the camera moves";
    }
    if (std::ranges::count_if(s.joints, [](const Joint& j) { return j.confidence >= kSeen; }) < 6) {
        return "the arms and legs cannot be made out"; // loose clothes, too dark, a blur, or no person at all
    }
    if (feetOut(s)) {
        return "the feet are out of the picture";
    }
    const Joint& neck = s.joints[static_cast<std::size_t>(Part::Neck)];
    const bool face = s.joints[static_cast<std::size_t>(Part::Nose)].confidence >= kSeen;
    if (s.box.y < 0.004 || (s.box.y < 0.02 && !face) || (neck.confidence >= kSeen && neck.y < 0.03)) {
        return "the head is out of the picture";
    }
    if (s.box.x < 0.004 || s.box.x + s.box.w > 0.996) {
        return "a part of the body is out of the picture at the side";
    }
    if (s.box.h < 0.22) {
        return "the person is too small in the picture";
    }
    return nullptr;
}

std::vector<Problem> problemsOf(const std::vector<Look>& looks, double rate) {
    std::vector<Problem> out;
    const double step = 1.0 / rate;
    for (const Look& l : looks) {
        const char* why = wrongWith(l);
        if (why == nullptr) {
            continue;
        }
        const double t = l.person.seconds;
        const auto same = std::find_if(out.rbegin(), out.rend(), [&](const Problem& p) { return p.why == why; });
        if (same != out.rend() && t - same->to <= kPassing + 1e-6) {
            same->to = t + step;
        } else {
            out.push_back({t, t + step, why});
        }
    }
    std::erase_if(out, [](const Problem& p) { return p.to - p.from < kPassing; });
    return out;
}

// How differently two stretches move, 0 for the same: the poses, joint against joint from the hips, along whatever timing fits best.
double unlike(const std::vector<Body>& b, std::pair<std::size_t, std::size_t> p, std::pair<std::size_t, std::size_t> q) {
    constexpr int kSteps = 32;
    const auto poses = [&](std::pair<std::size_t, std::size_t> r) {
        std::vector<Body> out(kSteps);
        for (int i = 0; i < kSteps; ++i) {
            const std::size_t at = r.first + (r.second - r.first) * static_cast<std::size_t>(i) / (kSteps - 1);
            const Point hips = b[at][static_cast<std::size_t>(Part::Hips)];
            for (std::size_t j = 0; j < kParts; ++j) {
                out[static_cast<std::size_t>(i)][j] = {b[at][j].x - hips.x, b[at][j].y - hips.y};
            }
        }
        return out;
    };
    const std::vector<Body> u = poses(p);
    const std::vector<Body> v = poses(q);
    std::array<std::array<double, kSteps + 1>, kSteps + 1> cost{};
    for (auto& row : cost) {
        row.fill(std::numeric_limits<double>::infinity());
    }
    cost[0][0] = 0.0;
    for (int i = 1; i <= kSteps; ++i) {
        for (int j = std::max(1, i - 10); j <= std::min(kSteps, i + 10); ++j) {
            double d = 0.0;
            for (std::size_t k = 0; k < kParts; ++k) {
                d += std::hypot(u[static_cast<std::size_t>(i - 1)][k].x - v[static_cast<std::size_t>(j - 1)][k].x,
                                u[static_cast<std::size_t>(i - 1)][k].y - v[static_cast<std::size_t>(j - 1)][k].y);
            }
            const auto a = static_cast<std::size_t>(i);
            const auto c = static_cast<std::size_t>(j);
            cost[a][c] = d / static_cast<double>(kParts) + std::min({cost[a - 1][c], cost[a][c - 1], cost[a - 1][c - 1]});
        }
    }
    return cost[kSteps][kSteps] / kSteps;
}

// How much the pose changes over a stretch: two stretches that hardly leave the standing pose are not alike because of it.
double range(const std::vector<Body>& b, std::pair<std::size_t, std::size_t> r) {
    double sum = 0.0;
    for (std::size_t j = 0; j < kParts; ++j) {
        std::vector<double> x;
        std::vector<double> y;
        for (std::size_t i = r.first; i <= r.second; ++i) {
            const Point hips = b[i][static_cast<std::size_t>(Part::Hips)];
            x.push_back(b[i][j].x - hips.x);
            y.push_back(b[i][j].y - hips.y);
        }
        sum += std::hypot(middle(x, 0.95) - middle(x, 0.05), middle(y, 0.95) - middle(y, 0.05));
    }
    return sum / static_cast<double>(kParts);
}

} // namespace

Grey greyOf(const Picture& p, int width) {
    Grey g;
    if (p.width == 0 || p.height == 0 || width <= 0) {
        return g;
    }
    g.width = std::min<int>(width, static_cast<int>(p.width));
    g.height = std::max(1, static_cast<int>(std::lround(double(g.width) * p.height / p.width)));
    g.value.resize(static_cast<std::size_t>(g.width) * static_cast<std::size_t>(g.height));
    for (int y = 0; y < g.height; ++y) {
        const auto y0 = static_cast<std::size_t>(y) * p.height / static_cast<std::size_t>(g.height);
        const auto y1 = std::max(y0 + 1, static_cast<std::size_t>(y + 1) * p.height / static_cast<std::size_t>(g.height));
        for (int x = 0; x < g.width; ++x) {
            const auto x0 = static_cast<std::size_t>(x) * p.width / static_cast<std::size_t>(g.width);
            const auto x1 = std::max(x0 + 1, static_cast<std::size_t>(x + 1) * p.width / static_cast<std::size_t>(g.width));
            std::uint64_t sum = 0;
            for (std::size_t v = y0; v < y1; ++v) {
                for (std::size_t u = x0; u < x1; ++u) {
                    const std::uint8_t* q = p.rgba.data() + 4 * (v * p.width + u);
                    sum += 54u * q[0] + 183u * q[1] + 19u * q[2];
                }
            }
            g.value[static_cast<std::size_t>(y) * static_cast<std::size_t>(g.width) + static_cast<std::size_t>(x)] =
                static_cast<std::uint8_t>(sum / (256 * (y1 - y0) * (x1 - x0)));
        }
    }
    return g;
}

double cameraShift(const Grey& a, const Box& boxA, const Grey& b, const Box& boxB) {
    if (a.width != b.width || a.height != b.height || a.width < 40 || a.height < 40) {
        return 0.0;
    }
    constexpr int kReach = 8;
    const auto covered = [&](int x, int y) { // the person, with room for loose cloth and a shadow
        const double u = (x + 0.5) / a.width;
        const double v = (y + 0.5) / a.height;
        const auto in = [&](const Box& q) {
            return q.w > 0.0 && u > q.x - 0.08 && u < q.x + q.w + 0.08 && v > q.y - 0.05 && v < q.y + q.h + 0.05;
        };
        return in(boxA) || in(boxB);
    };
    std::vector<std::pair<int, int>> spots; // where there is an edge to follow
    for (int y = kReach; y < a.height - kReach; ++y) {
        for (int x = kReach; x < a.width - kReach; ++x) {
            const auto at = [&](int u, int v) { return static_cast<int>(a.value[static_cast<std::size_t>(v * a.width + u)]); };
            if (std::abs(at(x + 1, y) - at(x - 1, y)) + std::abs(at(x, y + 1) - at(x, y - 1)) > 24 && !covered(x, y)) {
                spots.emplace_back(x, y);
            }
        }
    }
    if (spots.size() < 60) {
        return 0.0;
    }
    double best = std::numeric_limits<double>::infinity();
    double still = 0.0;
    int bx = 0;
    int by = 0;
    for (int dy = -kReach; dy <= kReach; ++dy) {
        for (int dx = -kReach; dx <= kReach; ++dx) {
            double sum = 0.0;
            for (const auto& [x, y] : spots) {
                sum += std::abs(static_cast<int>(a.value[static_cast<std::size_t>(y * a.width + x)]) -
                                static_cast<int>(b.value[static_cast<std::size_t>((y + dy) * a.width + x + dx)]));
            }
            sum /= static_cast<double>(spots.size());
            if (dx == 0 && dy == 0) {
                still = sum;
            }
            if (sum < best) {
                best = sum;
                bx = dx;
                by = dy;
            }
        }
    }
    if (best > 0.75 * still || still < 4.0) { // no other place fits clearly better: a light that changed, or nothing did
        return 0.0;
    }
    return std::hypot(bx, by) / a.width;
}

double changed(const Grey& a, const Box& boxA, const Grey& b, const Box& boxB) {
    if (a.width != b.width || a.height != b.height || a.width == 0) {
        return 0.0;
    }
    const auto sum = [](const Box& p, const Box& q) { // both of them; the whole picture when nobody was found in either
        if (p.w <= 0.0 && q.w <= 0.0) {
            return Box{0.0, 0.0, 1.0, 1.0};
        }
        if (p.w <= 0.0 || q.w <= 0.0) {
            return p.w <= 0.0 ? q : p;
        }
        const double x = std::min(p.x, q.x);
        const double y = std::min(p.y, q.y);
        return Box{x, y, std::max(p.x + p.w, q.x + q.w) - x, std::max(p.y + p.h, q.y + q.h) - y};
    }(boxA, boxB);
    const int x0 = std::clamp(static_cast<int>(sum.x * a.width), 0, a.width - 1);
    const int y0 = std::clamp(static_cast<int>(sum.y * a.height), 0, a.height - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil((sum.x + sum.w) * a.width)), x0 + 1, a.width);
    const int y1 = std::clamp(static_cast<int>(std::ceil((sum.y + sum.h) * a.height)), y0 + 1, a.height);
    double n = 0.0;
    double sa = 0.0;
    double sb = 0.0;
    double aa = 0.0;
    double bb = 0.0;
    double ab = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const auto at = static_cast<std::size_t>(y * a.width + x);
            const double u = a.value[at];
            const double v = b.value[at];
            n += 1.0;
            sa += u;
            sb += v;
            aa += u * u;
            bb += v * v;
            ab += u * v;
        }
    }
    const double va = aa - sa * sa / n;
    const double vb = bb - sb * sb / n;
    if (va < 4.0 * n || vb < 4.0 * n) { // an even area has nothing to compare
        return 0.0;
    }
    return 1.0 - (ab - sa * sb / n) / std::sqrt(va * vb);
}

Split split(const std::vector<Look>& looks, double rate, double aspect) {
    Split out;
    const std::size_t n = looks.size();
    if (n < 3 || !(rate > 0.0)) {
        return out;
    }
    out.problems = problemsOf(looks, rate);
    std::vector<double> heights;
    for (const Look& l : looks) {
        if (l.person.found) {
            heights.push_back(l.person.box.h);
        }
    }
    if (heights.empty()) {
        return out;
    }
    const std::vector<Body> body = bodies(looks, aspect, std::max(0.05, middle(heights, 0.8)));
    // Each piece between two cuts by itself: across one, the body jumps without having moved.
    std::vector<std::pair<std::size_t, std::size_t>> shots; // first, one past the last
    std::size_t begin = 0;
    for (std::size_t i = 1; i < n; ++i) {
        const double around = std::max(i > 1 ? looks[i - 1].change : 0.0, i + 1 < n ? looks[i + 1].change : 0.0);
        if (looks[i].change > kCut && looks[i].change > 2.0 * around) {
            out.cuts.push_back(looks[i].person.seconds);
            shots.emplace_back(begin, i);
            begin = i;
        }
    }
    shots.emplace_back(begin, n);
    std::vector<double> speed;
    for (const auto& [lo, hi] : shots) {
        const std::vector<double> one = speeds({body.begin() + static_cast<std::ptrdiff_t>(lo), body.begin() + static_cast<std::ptrdiff_t>(hi)}, rate);
        speed.insert(speed.end(), one.begin(), one.end());
    }
    const double floor = std::clamp(middle(speed, 0.15), 0.045, 0.09);
    const double rest = 1.7 * floor;
    const double start = 2.8 * floor;
    out.restSpeed = rest;

    const auto pause = static_cast<std::size_t>(std::lround(kPause * rate));
    const auto lead = static_cast<std::size_t>(std::lround(0.3 * rate));
    std::vector<std::pair<std::size_t, std::size_t>> parts;
    std::vector<bool> isStill;
    const auto stillPart = [&](std::size_t a, std::size_t b) {
        if (b > a && static_cast<double>(b - a) / rate >= kShortestStill) {
            parts.emplace_back(a, b);
            isStill.push_back(true);
        }
    };
    for (const auto& [lo, hi] : shots) {
        // Movements: from where it starts in earnest, back and forth to rest.
        std::vector<std::pair<std::size_t, std::size_t>> moves;
        for (std::size_t i = lo; i < hi; ++i) {
            if (speed[i] < start) {
                continue;
            }
            std::size_t a = i;
            while (a > lo && speed[a - 1] > rest && (moves.empty() || a - 1 > moves.back().second)) {
                --a;
            }
            std::size_t b = i;
            std::size_t calm = 0;
            for (std::size_t k = i; k < hi && calm < pause; ++k) {
                calm = speed[k] <= rest ? calm + 1 : 0;
                if (calm == 0) {
                    b = k;
                }
            }
            if (!moves.empty() && a <= moves.back().second + 1) {
                moves.back().second = b;
            } else {
                moves.emplace_back(a, b);
            }
            i = b;
        }
        std::erase_if(moves, [&](const auto& m) { return static_cast<double>(m.second - m.first) / rate < kShortestMove; });
        // A little of the calm on either side belongs to it: a clip that begins in the middle of its first gesture has no start.
        std::size_t free = lo; // the first picture no stretch holds yet
        for (std::size_t m = 0; m < moves.size(); ++m) {
            const std::size_t gapBefore = moves[m].first - free;
            const std::size_t a = moves[m].first - std::min(lead, m == 0 ? gapBefore : gapBefore / 2);
            const std::size_t gapAfter = (m + 1 < moves.size() ? moves[m + 1].first : hi) - 1 - moves[m].second;
            const std::size_t b = moves[m].second + std::min(lead, m + 1 < moves.size() ? gapAfter / 2 : gapAfter);
            stillPart(free, a);
            parts.emplace_back(a, b);
            isStill.push_back(false);
            free = b;
        }
        stillPart(free, hi - 1);
    }

    std::vector<Jump> jumps;
    std::vector<Touch> touches;
    for (const auto& [lo, hi] : shots) {
        std::ranges::move(jumpsIn(looks, body, lo, hi, rate), std::back_inserter(jumps));
        std::ranges::move(touchesIn(looks, body, lo, hi, rate), std::back_inserter(touches));
    }

    for (std::size_t k = 0; k < parts.size(); ++k) {
        const auto [a, b] = parts[k];
        Stretch s;
        s.id = static_cast<int>(k) + 1;
        s.from = looks[a].person.seconds;
        s.to = looks[b].person.seconds;
        s.still = isStill[k];
        const std::vector<double> v(speed.begin() + static_cast<std::ptrdiff_t>(a), speed.begin() + static_cast<std::ptrdiff_t>(b) + 1);
        s.movement = middle(v);
        const auto top = std::ranges::max_element(v);
        s.peak = *top;
        s.peakAt = looks[a + static_cast<std::size_t>(top - v.begin())].person.seconds;
        double lo = std::numeric_limits<double>::infinity();
        double hi = -lo;
        for (std::size_t i = a; i <= b; ++i) {
            lo = std::min(lo, body[i][static_cast<std::size_t>(Part::Hips)].x);
            hi = std::max(hi, body[i][static_cast<std::size_t>(Part::Hips)].x);
        }
        s.travel = hi - lo;
        s.calmStart = speed[a] <= rest * 1.15;
        s.calmEnd = speed[b] <= rest * 1.15;
        if (!s.still && s.to - s.from > kLong) {
            const auto near = static_cast<std::size_t>(std::lround(1.0 * rate));
            for (std::size_t i = a + near; i + near <= b; ++i) {
                const auto from = speed.begin() + static_cast<std::ptrdiff_t>(i - near);
                if (speed[i] < 0.5 * s.movement && speed[i] <= *std::min_element(from, from + 2 * static_cast<std::ptrdiff_t>(near) + 1)) {
                    s.pauses.push_back(looks[i].person.seconds);
                    i += near;
                }
            }
        }
        std::ranges::copy_if(jumps, std::back_inserter(s.jumps), [&](const Jump& j) { return j.from >= s.from && j.to <= s.to; });
        for (const Touch& t : touches) {
            if (std::min(t.to, s.to) - std::max(t.from, s.from) >= 0.3) {
                s.touches.push_back({std::max(t.from, s.from), std::min(t.to, s.to), t.on});
            }
        }
        double bad = 0.0;
        double cleanFrom = s.from;
        std::vector<Problem> here;
        for (const Problem& p : out.problems) {
            const double f = std::max(p.from, s.from);
            const double t = std::min(p.to, s.to);
            if (t - f > 1e-6) {
                here.push_back({f, t, p.why});
            }
        }
        std::ranges::sort(here, {}, &Problem::from);
        const auto clean = [&](double f, double t) {
            if (t - f > s.useTo - s.useFrom) {
                s.useFrom = f;
                s.useTo = t;
            }
        };
        s.useFrom = s.useTo = s.from;
        for (const Problem& p : here) {
            clean(cleanFrom, p.from);
            bad += std::max(0.0, p.to - std::max(p.from, cleanFrom));
            cleanFrom = std::max(cleanFrom, p.to);
        }
        clean(cleanFrom, s.to);
        if (s.useTo - s.useFrom < 1.0 && !here.empty()) {
            s.useTo = s.useFrom;
        }
        s.problems = std::move(here);
        s.usable = bad <= std::max(0.3, 0.08 * (s.to - s.from));
        out.stretches.push_back(std::move(s));
    }
    // Another try at the same thing: poses alike all the way, however long each took.
    std::vector<double> size(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        size[i] = range(body, parts[i]);
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        for (std::size_t j = i + 1; j < parts.size(); ++j) {
            const double li = out.stretches[i].to - out.stretches[i].from;
            const double lj = out.stretches[j].to - out.stretches[j].from;
            if (isStill[i] || isStill[j] || std::max(li, lj) > 2.5 * std::min(li, lj)) {
                continue;
            }
            if (unlike(body, parts[i], parts[j]) < 0.45 * std::min(size[i], size[j])) {
                out.stretches[i].like.push_back(out.stretches[j].id);
                out.stretches[j].like.push_back(out.stretches[i].id);
            }
        }
    }
    return out;
}

} // namespace avgen::footage
