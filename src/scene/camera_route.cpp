#include "scene/camera_route.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>

namespace avgen::scene::route {

namespace {

constexpr int kMaxCellsPerBox = 64; // a box wider than this many cells is kept in the always-tested list

glm::vec3 boxAabbHalf(const Obstacle& o) {
    // |axes| * half: the axis-aligned extent of the turned box.
    glm::vec3 e(0.0f);
    for (int a = 0; a < 3; ++a) {
        e[a] = std::abs(o.axes[0][a]) * o.half.x + std::abs(o.axes[1][a]) * o.half.y + std::abs(o.axes[2][a]) * o.half.z +
               o.swayReach;
    }
    return e;
}

} // namespace

float distanceToBox(const Obstacle& box, const glm::vec3& p) {
    const glm::vec3 d = p - box.centre;
    // Into the box's own frame: the axes are orthonormal, so the transpose is the inverse.
    const glm::vec3 local(glm::dot(d, box.axes[0]), glm::dot(d, box.axes[1]), glm::dot(d, box.axes[2]));
    const glm::vec3 q = glm::abs(local) - box.half;
    const float outside = glm::length(glm::max(q, glm::vec3(0.0f)));
    if (outside > 0.0f) {
        return outside;
    }
    return std::max({q.x, q.y, q.z});
}

std::uint64_t ObstacleGrid::key(int x, int y, int z) const {
    constexpr std::uint64_t mask = (1ull << 21) - 1;
    constexpr int bias = 1 << 20;
    return (static_cast<std::uint64_t>(x + bias) & mask) | ((static_cast<std::uint64_t>(y + bias) & mask) << 21) |
           ((static_cast<std::uint64_t>(z + bias) & mask) << 42);
}

ObstacleGrid::ObstacleGrid(const std::vector<Obstacle>& items) : items_(&items) {
    // Cell size: the median of the boxes' longest extent, so most boxes sit in a handful of cells; never finer than 2 m.
    if (!items.empty()) {
        std::vector<float> sizes;
        sizes.reserve(items.size());
        for (const Obstacle& o : items) {
            const glm::vec3 e = boxAabbHalf(o) * 2.0f;
            sizes.push_back(std::max({e.x, e.y, e.z}));
        }
        const std::size_t mid = sizes.size() / 2;
        std::nth_element(sizes.begin(), sizes.begin() + static_cast<std::ptrdiff_t>(mid), sizes.end());
        cell_ = std::clamp(sizes[mid], 2.0f, 64.0f);
    }
    for (std::uint32_t i = 0; i < items.size(); ++i) {
        const Obstacle& o = items[i];
        const glm::vec3 e = boxAabbHalf(o);
        const glm::ivec3 lo = glm::ivec3(glm::floor((o.centre - e) / cell_));
        const glm::ivec3 hi = glm::ivec3(glm::floor((o.centre + e) / cell_));
        const long long count = static_cast<long long>(hi.x - lo.x + 1) * (hi.y - lo.y + 1) * (hi.z - lo.z + 1);
        if (count > kMaxCellsPerBox) {
            large_.push_back(i);
            continue;
        }
        for (int x = lo.x; x <= hi.x; ++x) {
            for (int y = lo.y; y <= hi.y; ++y) {
                for (int z = lo.z; z <= hi.z; ++z) {
                    cells_[key(x, y, z)].push_back(i);
                }
            }
        }
    }
}

template <class Fn> void ObstacleGrid::visit(const glm::vec3& p, float reach, Fn&& fn) const {
    const glm::ivec3 lo = glm::ivec3(glm::floor((p - glm::vec3(reach)) / cell_));
    const glm::ivec3 hi = glm::ivec3(glm::floor((p + glm::vec3(reach)) / cell_));
    for (int x = lo.x; x <= hi.x; ++x) {
        for (int y = lo.y; y <= hi.y; ++y) {
            for (int z = lo.z; z <= hi.z; ++z) {
                const auto it = cells_.find(key(x, y, z));
                if (it == cells_.end()) {
                    continue;
                }
                for (const std::uint32_t i : it->second) {
                    fn(i);
                }
            }
        }
    }
    for (const std::uint32_t i : large_) {
        fn(i);
    }
}

ObstacleGrid::Nearest ObstacleGrid::nearest(const glm::vec3& p, float reach) const {
    Nearest best;
    best.distance = reach;
    visit(p, reach, [&](std::uint32_t i) {
        const float d = distanceToBox((*items_)[i], p);
        // Ties go to the lower index, so the answer never depends on the order the cells are walked.
        if (d < best.distance || (d == best.distance && best.found() && i < best.index)) {
            best.index = i;
            best.distance = d;
        }
    });
    return best;
}

void ObstacleGrid::within(const glm::vec3& p, float radius, std::vector<std::size_t>& out) const {
    out.clear();
    visit(p, radius, [&](std::uint32_t i) {
        if (distanceToBox((*items_)[i], p) < radius) {
            out.push_back(i);
        }
    });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void ObstacleGrid::near(const glm::vec3& p, float reach, std::vector<std::size_t>& out) const {
    out.clear();
    visit(p, reach, [&](std::uint32_t i) { out.push_back(i); });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void ObstacleGrid::column(float x, float z, float y0, float y1, std::vector<std::size_t>& out) const {
    out.clear();
    const int cx = static_cast<int>(std::floor(x / cell_)), cz = static_cast<int>(std::floor(z / cell_));
    const int ya = static_cast<int>(std::floor(std::min(y0, y1) / cell_)), yb = static_cast<int>(std::floor(std::max(y0, y1) / cell_));
    for (int y = ya; y <= yb; ++y) {
        const auto it = cells_.find(key(cx, y, cz));
        if (it != cells_.end()) {
            out.insert(out.end(), it->second.begin(), it->second.end());
        }
    }
    out.insert(out.end(), large_.begin(), large_.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

float swayMargin(const Obstacle& o, float y) {
    if (!(o.swayReach > 0.0f)) {
        return 0.0f;
    }
    float formula = 0.0f;
    if (o.swayHeight > 0.0f && o.swayCurve > 0.0f) {
        const float f = std::clamp((y - o.swayRootY) / std::max(o.swayHeight, 1e-3f), 0.0f, 1.0f);
        formula = o.swayReach * std::pow(f, o.swayCurve);
    }
    if (!o.swayProfile || o.swayProfile->bins.empty()) {
        return formula;
    }
    // The slice the point is in and its two neighbours: a triangle straddling a slice boundary is covered by both.
    const SwayProfile& pr = *o.swayProfile;
    const auto last = static_cast<int>(pr.bins.size()) - 1;
    const int k = std::clamp(static_cast<int>(std::floor((y - pr.y0) / std::max(pr.dy, 1e-4f))), 0, last);
    float m = pr.bins[static_cast<std::size_t>(k)];
    m = std::max(m, pr.bins[static_cast<std::size_t>(std::max(k - 1, 0))]);
    m = std::max(m, pr.bins[static_cast<std::size_t>(std::min(k + 1, last))]);
    return std::max(m, formula);
}

namespace {

glm::vec3 toLocal(const Obstacle& o, const glm::vec3& p) {
    const glm::vec3 d = p - o.origin;
    return glm::vec3(glm::dot(d, o.axes[0]), glm::dot(d, o.axes[1]), glm::dot(d, o.axes[2])) / o.scale;
}

// How close `p` is to the obstacle's shape: below `bound` it is the distance (negative inside a box), else `bound`.
// A sway margin is already taken off. `found` is false when nothing of the shape is nearer than the bound.
struct Gap {
    bool found = false;
    float metres = 0.0f;
    std::uint32_t part = kNoPart; // the limb of the model that was nearest, when the model's triangles name their limbs
};

Gap shapeGap(const ObstacleSet& set, const Obstacle& o, const glm::vec3& p, float bound) {
    Gap g;
    if (o.mesh < 0) {
        const float d = distanceToBox(o, p);
        const float m = swayMargin(o, std::clamp(p.y, o.centre.y - o.half.y, o.centre.y + o.half.y));
        if (d - m < bound) {
            g.found = true;
            g.metres = d - m;
        }
        return g;
    }
    const float minScale = std::min({std::abs(o.scale.x), std::abs(o.scale.y), std::abs(o.scale.z)});
    if (!(minScale > 0.0f)) {
        return g;
    }
    // The local distance scaled by the smallest scale never overstates the world distance, so a squashed part errs
    // towards being reported.
    const float reachWorld = bound + o.swayReach;
    const TriBvh::Nearest n = set.meshes[static_cast<std::size_t>(o.mesh)]->nearest(
        toLocal(o, p), reachWorld / minScale, o.ground ? TriFilter::SkipFlat : TriFilter::All);
    if (!n.found) {
        return g;
    }
    const float d = n.distance * minScale;
    const glm::vec3 w = o.origin + o.axes * (o.scale * n.closest);
    const float m = swayMargin(o, w.y);
    if (d - m < bound) {
        g.found = true;
        g.metres = d - m;
        g.part = n.label;
    }
    return g;
}

// The first thing the vertical ray from p meets on this obstacle (dirY = +1 up, -1 down), in metres, or a negative
// number. `flatOnly` looks only at floors (the ground); otherwise a ground mesh's floors are skipped.
float verticalHit(const ObstacleSet& set, const Obstacle& o, const glm::vec3& p, float dirY, float reach, bool flatOnly,
                  std::uint32_t* label = nullptr) {
    if (o.mesh < 0) {
        if (flatOnly) {
            return -1.0f;
        }
        const glm::vec3 d = p - o.centre;
        const glm::vec3 lp(glm::dot(d, o.axes[0]), glm::dot(d, o.axes[1]), glm::dot(d, o.axes[2]));
        const glm::vec3 ld(o.axes[0].y * dirY, o.axes[1].y * dirY, o.axes[2].y * dirY);
        float t0 = 0.0f, t1 = reach;
        for (int a = 0; a < 3; ++a) {
            if (std::abs(ld[a]) < 1e-9f) {
                if (std::abs(lp[a]) > o.half[a]) {
                    return -1.0f;
                }
                continue;
            }
            float n = (-o.half[a] - lp[a]) / ld[a], f = (o.half[a] - lp[a]) / ld[a];
            if (n > f) {
                std::swap(n, f);
            }
            t0 = std::max(t0, n);
            t1 = std::min(t1, f);
            if (t0 > t1) {
                return -1.0f;
            }
        }
        return t0;
    }
    // The ray in the part's own space: its direction is scaled so that t is metres in the world.
    const glm::vec3 up(0.0f, dirY, 0.0f);
    const glm::vec3 ld = glm::vec3(glm::dot(up, o.axes[0]), glm::dot(up, o.axes[1]), glm::dot(up, o.axes[2])) / o.scale;
    const TriBvh::Hit h = set.meshes[static_cast<std::size_t>(o.mesh)]->ray(
        toLocal(o, p), ld, reach, flatOnly ? TriFilter::OnlyFlat : (o.ground ? TriFilter::SkipFlat : TriFilter::All));
    if (h.found && label != nullptr) {
        *label = h.label;
    }
    return h.found ? h.t : -1.0f;
}

} // namespace

Report checkRoute(const ObstacleSet& set, const SurfaceFn& surface, const EyeFn& eye, const RouteOptions& options) {
    Report report;
    const double span = options.to - options.from;
    const double step = std::max(options.stepSeconds, 1e-3);
    const auto base = static_cast<std::size_t>(std::floor(std::max(span, 0.0) / step)) + 2;
    if (base > options.maxSamples) {
        report.tooLong = true;
        return report;
    }
    const ObstacleGrid grid(set.items);
    const float reach = options.radius + options.searchMetres;
    const float groundClear = options.groundClearance >= 0.0f ? options.groundClearance : options.radius;
    float maxSway = 0.0f;
    bool anyGround = false;
    for (const Obstacle& o : set.items) {
        maxSway = std::max(maxSway, o.swayReach);
        anyGround = anyGround || o.ground;
    }

    using Key = std::tuple<int, std::uint32_t, std::uint32_t, std::uint32_t>; // kind, group, part, instance
    std::map<Key, Problem> open;
    std::vector<Problem> closed;
    std::vector<std::size_t> cand;
    std::vector<Key> seen;

    const auto contact = [&](ProblemKind kind, std::uint32_t group, std::uint32_t part, std::uint32_t instance, double t,
                             const glm::vec3& p, float d) {
        const Key k{static_cast<int>(kind), group, part, instance};
        seen.push_back(k);
        auto it = open.find(k);
        if (it == open.end()) {
            Problem pr;
            pr.kind = kind;
            pr.time = t;
            pr.until = t;
            pr.group = group;
            pr.part = part;
            pr.instance = instance;
            pr.distance = d;
            pr.worstTime = t;
            pr.at = p;
            open.emplace(k, pr);
        } else {
            it->second.until = t;
            if (d < it->second.distance) {
                it->second.distance = d;
                it->second.worstTime = t;
                it->second.at = p;
            }
        }
    };
    const auto offer = [&](Clearance& into, float metres, double t, ProblemKind kind, std::uint32_t group,
                           std::uint32_t part, std::uint32_t instance, const glm::vec3& p) {
        if (!into.found || metres < into.metres) {
            into.found = true;
            into.metres = metres;
            into.time = t;
            into.kind = kind;
            into.group = group;
            into.part = part;
            into.instance = instance;
            into.at = p;
        }
    };

    const auto test = [&](double t, const glm::vec3& p) {
        ++report.samples;
        seen.clear();

        // Obstacles: contact, and the least room within reach, in one pass over what is near.
        grid.near(p, reach + maxSway, cand);
        bool haveBest = false;
        float best = reach;
        std::size_t bestIndex = 0;
        std::uint32_t bestPart = kNoPart;
        for (const std::size_t i : cand) {
            const Obstacle& o = set.items[i];
            const float bound = std::max(options.radius, std::min(best, reach));
            const Gap g = shapeGap(set, o, p, bound);
            if (!g.found) {
                continue;
            }
            const std::uint32_t named = g.part != kNoPart ? g.part : o.part;
            if (g.metres < options.radius) {
                contact(ProblemKind::Obstacle, o.group, named, o.instance, t, p, g.metres);
            }
            if (g.metres < best || (!haveBest && g.metres <= best)) {
                best = g.metres;
                bestIndex = i;
                bestPart = named;
                haveBest = true;
            }
        }
        if (haveBest) {
            const Obstacle& o = set.items[bestIndex];
            offer(report.minimum, best, t, ProblemKind::Obstacle, o.group, bestPart, o.instance, p);
        }

        // The ground: the terrain's surface, and the highest ground mesh under the eye.
        const float gr = options.groundReachMetres;
        bool haveGround = false;
        float groundH = 0.0f;
        std::uint32_t gGroup = kTerrainGroup, gPart = kNoPart, gInstance = 0;
        if (surface) {
            groundH = surface(p.x, p.z);
            haveGround = true;
        }
        if (anyGround) {
            grid.column(p.x, p.z, p.y - gr, p.y + gr, cand);
            bool meshDown = false;
            float upH = 0.0f;
            const Obstacle* upO = nullptr;
            for (const std::size_t i : cand) {
                const Obstacle& o = set.items[i];
                if (!o.ground) {
                    continue;
                }
                const float down = verticalHit(set, o, p, -1.0f, gr, true);
                if (down >= 0.0f) {
                    const float h = p.y - down;
                    if (!haveGround || h > groundH) {
                        groundH = h;
                        haveGround = true;
                        gGroup = o.group;
                        gPart = o.part;
                        gInstance = o.instance;
                    }
                    meshDown = true;
                } else if (!meshDown) {
                    const float up = verticalHit(set, o, p, 1.0f, gr, true);
                    if (up >= 0.0f && (upO == nullptr || p.y + up < upH)) {
                        upH = p.y + up;
                        upO = &o;
                    }
                }
            }
            if (!meshDown && upO != nullptr && !surface) {
                groundH = upH;
                haveGround = true;
                gGroup = upO->group;
                gPart = upO->part;
                gInstance = upO->instance;
            }
        }
        float groundGap = std::numeric_limits<float>::max();
        if (haveGround) {
            groundGap = p.y - groundH;
            offer(report.ground, groundGap, t, ProblemKind::Ground, gGroup, gPart, gInstance, p);
            if (groundGap < groundClear) {
                contact(ProblemKind::Ground, gGroup, gPart, gInstance, t, p, groundGap);
            }
            if (groundGap < reach) {
                offer(report.minimum, groundGap, t, ProblemKind::Ground, gGroup, gPart, gInstance, p);
            }
        }

        // What is overhead: the first thing straight up from the eye.
        const float hr = options.headroomReachMetres;
        grid.column(p.x, p.z, p.y, p.y + hr, cand);
        bool haveHead = false;
        float head = hr;
        const Obstacle* headO = nullptr;
        std::uint32_t headPart = kNoPart;
        for (const std::size_t i : cand) {
            const Obstacle& o = set.items[i];
            std::uint32_t upLabel = TriBvh::kNoLabel;
            float up = verticalHit(set, o, p, 1.0f, std::min(head, hr), false, &upLabel);
            if (up < 0.0f) {
                continue;
            }
            up = std::max(0.0f, up - swayMargin(o, p.y + up));
            if (up < head || (!haveHead && up <= head)) {
                head = up;
                headO = &o;
                headPart = upLabel != TriBvh::kNoLabel ? upLabel : o.part;
                haveHead = true;
            }
        }
        if (haveHead) {
            offer(report.headroom, head, t, ProblemKind::Overhead, headO->group, headPart, headO->instance, p);
            if (head < options.headroomClearance) {
                const Key inContact{static_cast<int>(ProblemKind::Obstacle), headO->group, headPart, headO->instance};
                if (std::find(seen.begin(), seen.end(), inContact) == seen.end()) {
                    contact(ProblemKind::Overhead, headO->group, headPart, headO->instance, t, p, head);
                }
            }
        }

        // Close what this sample is no longer in contact with.
        for (auto it = open.begin(); it != open.end();) {
            if (std::find(seen.begin(), seen.end(), it->first) == seen.end()) {
                closed.push_back(it->second);
                it = open.erase(it);
            } else {
                ++it;
            }
        }
    };

    glm::vec3 prev = eye(options.from);
    double prevT = options.from;
    test(prevT, prev);
    const auto count = static_cast<std::size_t>(std::ceil(std::max(span, 0.0) / step));
    for (std::size_t k = 1; k <= count; ++k) {
        const double t = std::min(options.from + static_cast<double>(k) * step, options.to);
        const glm::vec3 cur = eye(t);
        // Never leave more than maxStepMetres untested between two samples.
        const float dist = glm::length(cur - prev);
        const auto parts = static_cast<std::size_t>(std::ceil(dist / std::max(options.maxStepMetres, 0.01f)));
        for (std::size_t j = 1; j < parts; ++j) {
            const float f = static_cast<float>(j) / static_cast<float>(parts);
            test(prevT + (t - prevT) * static_cast<double>(f), glm::mix(prev, cur, f));
            if (report.samples > options.maxSamples * 8) {
                report.tooLong = true;
                return report;
            }
        }
        test(t, cur);
        prev = cur;
        prevT = t;
    }
    for (auto& entry : open) {
        closed.push_back(entry.second);
    }
    std::sort(closed.begin(), closed.end(), [](const Problem& a, const Problem& b) {
        return std::tie(a.time, a.kind, a.group, a.part, a.instance) < std::tie(b.time, b.kind, b.group, b.part, b.instance);
    });
    report.problemCount = closed.size();
    closed.resize(std::min(closed.size(), options.maxProblems));
    report.problems = std::move(closed);
    return report;
}

} // namespace avgen::scene::route
