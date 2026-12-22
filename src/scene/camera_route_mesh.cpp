#include "scene/camera_route_mesh.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::scene::route {

namespace {

constexpr std::uint32_t kLeafSize = 4;
constexpr float kFlatNormalY = 0.7f; // |normal.y| above this: a floor or a ceiling

float boxDistanceSq(const glm::vec3& p, const glm::vec3& lo, const glm::vec3& hi) {
    const glm::vec3 d = glm::max(glm::max(lo - p, p - hi), glm::vec3(0.0f));
    return glm::dot(d, d);
}

// Slab test: the entry parameter of the ray into the box, or a negative number for a miss.
float rayBox(const glm::vec3& o, const glm::vec3& invDir, const glm::vec3& lo, const glm::vec3& hi, float tMax) {
    float t0 = 0.0f, t1 = tMax;
    for (int a = 0; a < 3; ++a) {
        if (!std::isfinite(invDir[a])) {
            if (o[a] < lo[a] || o[a] > hi[a]) {
                return -1.0f;
            }
            continue;
        }
        float n = (lo[a] - o[a]) * invDir[a];
        float f = (hi[a] - o[a]) * invDir[a];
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

// Moller-Trumbore, both faces. Returns t, or a negative number for a miss.
float rayTriangle(const glm::vec3& o, const glm::vec3& d, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 e1 = b - a, e2 = c - a;
    const glm::vec3 h = glm::cross(d, e2);
    const float det = glm::dot(e1, h);
    if (std::abs(det) < 1e-12f) {
        return -1.0f;
    }
    const float inv = 1.0f / det;
    const glm::vec3 s = o - a;
    const float u = glm::dot(s, h) * inv;
    if (u < 0.0f || u > 1.0f) {
        return -1.0f;
    }
    const glm::vec3 q = glm::cross(s, e1);
    const float v = glm::dot(d, q) * inv;
    if (v < 0.0f || u + v > 1.0f) {
        return -1.0f;
    }
    return glm::dot(e2, q) * inv;
}

} // namespace

glm::vec3 closestPointOnTriangle(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) {
        return a;
    }
    const glm::vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) {
        return b;
    }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        return a + ab * (d1 / (d1 - d3));
    }
    const glm::vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) {
        return c;
    }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        return a + ac * (d2 / (d2 - d6));
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float denom = 1.0f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

TriBvh::TriBvh(const std::vector<glm::vec3>& positions, const std::vector<std::uint32_t>& indices,
               const std::vector<std::uint32_t>& labels) {
    std::vector<Tri> src;
    src.reserve(indices.size() / 3);
    double flatArea = 0.0, area = 0.0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const std::uint32_t ia = indices[i], ib = indices[i + 1], ic = indices[i + 2];
        if (ia >= positions.size() || ib >= positions.size() || ic >= positions.size()) {
            continue;
        }
        Tri t{positions[ia], positions[ib], positions[ic], false, i / 3 < labels.size() ? labels[i / 3] : kNoLabel};
        const glm::vec3 n = glm::cross(t.b - t.a, t.c - t.a);
        const float twice = glm::length(n);
        if (!(twice > 1e-12f)) {
            continue;
        }
        t.flat = std::abs(n.y) / twice > kFlatNormalY;
        area += twice;
        if (t.flat) {
            flatArea += twice;
        }
        src.push_back(t);
    }
    flatFraction_ = area > 0.0 ? static_cast<float>(flatArea / area) : 0.0f;
    if (src.empty()) {
        return;
    }
    lo_ = glm::vec3(std::numeric_limits<float>::max());
    hi_ = glm::vec3(std::numeric_limits<float>::lowest());
    for (const Tri& t : src) {
        for (const glm::vec3& v : {t.a, t.b, t.c}) {
            lo_ = glm::min(lo_, v);
            hi_ = glm::max(hi_, v);
        }
    }
    std::vector<std::uint32_t> order(src.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    nodes_.reserve(src.size() / 2 + 1);
    nodes_.emplace_back();
    build(order, src, 0, 0, order.size());
    tris_.reserve(src.size());
    for (const std::uint32_t i : order) {
        tris_.push_back(src[i]);
    }
}

void TriBvh::build(std::vector<std::uint32_t>& order, const std::vector<Tri>& src, std::size_t node, std::size_t first,
                   std::size_t count) {
    glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
    glm::vec3 clo = lo, chi = hi;
    for (std::size_t i = first; i < first + count; ++i) {
        const Tri& t = src[order[i]];
        for (const glm::vec3& v : {t.a, t.b, t.c}) {
            lo = glm::min(lo, v);
            hi = glm::max(hi, v);
        }
        const glm::vec3 c = (t.a + t.b + t.c) * (1.0f / 3.0f);
        clo = glm::min(clo, c);
        chi = glm::max(chi, c);
    }
    nodes_[node].lo = lo;
    nodes_[node].hi = hi;
    if (count <= kLeafSize) {
        nodes_[node].left = static_cast<std::uint32_t>(first);
        nodes_[node].count = static_cast<std::uint32_t>(count);
        return;
    }
    const glm::vec3 ext = chi - clo;
    const int axis = ext.x >= ext.y && ext.x >= ext.z ? 0 : (ext.y >= ext.z ? 1 : 2);
    const std::size_t mid = first + count / 2;
    // Median split on the centroid; the triangle's own index breaks ties so the tree never depends on the sort.
    std::nth_element(order.begin() + static_cast<std::ptrdiff_t>(first), order.begin() + static_cast<std::ptrdiff_t>(mid),
                     order.begin() + static_cast<std::ptrdiff_t>(first + count), [&](std::uint32_t l, std::uint32_t r) {
                         const float cl = src[l].a[axis] + src[l].b[axis] + src[l].c[axis];
                         const float cr = src[r].a[axis] + src[r].b[axis] + src[r].c[axis];
                         return cl != cr ? cl < cr : l < r;
                     });
    const std::size_t left = nodes_.size();
    nodes_.emplace_back();
    nodes_.emplace_back();
    nodes_[node].left = static_cast<std::uint32_t>(left);
    nodes_[node].count = 0;
    build(order, src, left, first, mid - first);
    build(order, src, left + 1, mid, first + count - mid);
}

TriBvh::Nearest TriBvh::nearest(const glm::vec3& p, float bound, TriFilter filter) const {
    Nearest best;
    best.distance = bound;
    if (nodes_.empty()) {
        return best;
    }
    float bestSq = bound * bound;
    std::uint32_t stack[64];
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Node& n = nodes_[stack[--top]];
        if (boxDistanceSq(p, n.lo, n.hi) >= bestSq && best.found) {
            continue;
        }
        if (boxDistanceSq(p, n.lo, n.hi) > bestSq) {
            continue;
        }
        if (n.count > 0) {
            for (std::uint32_t i = n.left; i < n.left + n.count; ++i) {
                const Tri& t = tris_[i];
                if (!accepts(filter, t.flat)) {
                    continue;
                }
                const glm::vec3 c = closestPointOnTriangle(p, t.a, t.b, t.c);
                const glm::vec3 d = p - c;
                const float dsq = glm::dot(d, d);
                if (dsq < bestSq || (!best.found && dsq <= bestSq)) {
                    bestSq = dsq;
                    best.found = true;
                    best.closest = c;
                    best.triangle = i;
                    best.label = t.label;
                }
            }
            continue;
        }
        const Node& l = nodes_[n.left];
        const Node& r = nodes_[n.left + 1];
        const float dl = boxDistanceSq(p, l.lo, l.hi), dr = boxDistanceSq(p, r.lo, r.hi);
        // Nearer child popped first.
        if (dl <= dr) {
            stack[top++] = n.left + 1;
            stack[top++] = n.left;
        } else {
            stack[top++] = n.left;
            stack[top++] = n.left + 1;
        }
    }
    best.distance = best.found ? std::sqrt(bestSq) : bound;
    return best;
}

TriBvh::Hit TriBvh::ray(const glm::vec3& origin, const glm::vec3& dir, float tMax, TriFilter filter) const {
    Hit best;
    if (nodes_.empty()) {
        return best;
    }
    const glm::vec3 inv(1.0f / dir.x, 1.0f / dir.y, 1.0f / dir.z);
    float bestT = tMax;
    std::uint32_t stack[64];
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Node& n = nodes_[stack[--top]];
        if (rayBox(origin, inv, n.lo, n.hi, bestT) < 0.0f) {
            continue;
        }
        if (n.count > 0) {
            for (std::uint32_t i = n.left; i < n.left + n.count; ++i) {
                const Tri& t = tris_[i];
                if (!accepts(filter, t.flat)) {
                    continue;
                }
                const float h = rayTriangle(origin, dir, t.a, t.b, t.c);
                if (h >= 0.0f && (h < bestT || (!best.found && h <= bestT))) {
                    bestT = h;
                    best.found = true;
                    best.t = h;
                    best.triangle = i;
                    best.label = t.label;
                }
            }
            continue;
        }
        stack[top++] = n.left + 1;
        stack[top++] = n.left;
    }
    return best;
}

} // namespace avgen::scene::route
