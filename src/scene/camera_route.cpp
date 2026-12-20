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
        e[a] = std::abs(o.axes[0][a]) * o.half.x + std::abs(o.axes[1][a]) * o.half.y + std::abs(o.axes[2][a]) * o.half.z;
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

    using Key = std::tuple<int, std::uint32_t, std::uint32_t>; // kind, group, instance
    std::map<Key, Problem> open;
    std::vector<Problem> closed;
    std::vector<std::size_t> hits;


    const auto test = [&](double t, const glm::vec3& p) {
        ++report.samples;
        std::vector<Key> seen;
        // Obstacles in contact.
        grid.within(p, options.radius, hits);
        for (const std::size_t i : hits) {
            const Obstacle& o = set.items[i];
            const float d = distanceToBox(o, p);
            const Key k{static_cast<int>(ProblemKind::Obstacle), o.group, o.instance};
            seen.push_back(k);
            auto it = open.find(k);
            if (it == open.end()) {
                Problem pr;
                pr.kind = ProblemKind::Obstacle;
                pr.time = t;
                pr.until = t;
                pr.group = o.group;
                pr.instance = o.instance;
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
        }
        // The ground.
        float groundGap = std::numeric_limits<float>::max();
        if (surface) {
            groundGap = p.y - surface(p.x, p.z);
            if (groundGap < options.radius) {
                const Key k{static_cast<int>(ProblemKind::Ground), 0u, 0u};
                seen.push_back(k);
                auto it = open.find(k);
                if (it == open.end()) {
                    Problem pr;
                    pr.kind = ProblemKind::Ground;
                    pr.time = t;
                    pr.until = t;
                    pr.distance = groundGap;
                    pr.worstTime = t;
                    pr.at = p;
                    open.emplace(k, pr);
                } else {
                    it->second.until = t;
                    if (groundGap < it->second.distance) {
                        it->second.distance = groundGap;
                        it->second.worstTime = t;
                        it->second.at = p;
                    }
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
        // Minimum clearance over everything within reach.
        const ObstacleGrid::Nearest n = grid.nearest(p, reach);
        const auto offer = [&](float metres, ProblemKind kind, std::uint32_t group, std::uint32_t instance) {
            if (!report.minimum.found || metres < report.minimum.metres) {
                report.minimum = Clearance{true, metres, t, kind, group, instance, p};
            }
        };
        if (n.found()) {
            const Obstacle& o = set.items[n.index];
            offer(n.distance, ProblemKind::Obstacle, o.group, o.instance);
        }
        if (surface && groundGap < reach) {
            offer(groundGap, ProblemKind::Ground, 0, 0);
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
        return std::tie(a.time, a.kind, a.group, a.instance) < std::tie(b.time, b.kind, b.group, b.instance);
    });
    report.problemCount = closed.size();
    closed.resize(std::min(closed.size(), options.maxProblems));
    report.problems = std::move(closed);
    return report;
}

} // namespace avgen::scene::route
