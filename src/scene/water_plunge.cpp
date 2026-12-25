#include "scene/water_plunge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <tuple>

namespace avgen::scene {

namespace {

constexpr float kSteepCos = 0.70710678f; // 45 degrees
constexpr float kWeld = 1e-3f;           // metres: vertices this close are one (an exporter splits them)

std::size_t rootOf(std::vector<std::size_t>& parent, std::size_t i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

} // namespace

std::vector<WaterPlunge> findWaterPlunges(const MeshData& mesh, const glm::mat4& toWorld) {
    std::vector<glm::vec3> at(mesh.vertices.size());
    std::vector<std::size_t> parent(mesh.vertices.size());
    std::map<std::tuple<std::int64_t, std::int64_t, std::int64_t>, std::size_t> welded;
    for (std::size_t i = 0; i < at.size(); ++i) {
        at[i] = glm::vec3(toWorld * glm::vec4(mesh.vertices[i].position, 1.0f));
        if (!std::isfinite(at[i].x) || !std::isfinite(at[i].y) || !std::isfinite(at[i].z)) {
            return {};
        }
        const auto cell = [](float v) { return static_cast<std::int64_t>(std::llround(static_cast<double>(v) / kWeld)); };
        parent[i] = welded.try_emplace({cell(at[i].x), cell(at[i].y), cell(at[i].z)}, i).first->second;
    }
    std::vector<char> steep(at.size(), 0);
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const std::size_t a = mesh.indices[t], b = mesh.indices[t + 1], c = mesh.indices[t + 2];
        if (a >= at.size() || b >= at.size() || c >= at.size()) {
            continue;
        }
        const glm::vec3 n = glm::cross(at[b] - at[a], at[c] - at[a]);
        const float length = glm::length(n);
        if (!(length > 1e-10f) || std::abs(n.y) > kSteepCos * length) {
            continue;
        }
        steep[a] = steep[b] = steep[c] = 1;
        const std::size_t ra = rootOf(parent, a);
        parent[rootOf(parent, b)] = ra;
        parent[rootOf(parent, c)] = ra;
    }
    std::map<std::size_t, std::vector<std::size_t>> parts;
    for (std::size_t i = 0; i < at.size(); ++i) {
        if (steep[i] != 0) {
            parts[rootOf(parent, i)].push_back(i);
        }
    }
    const glm::mat3 turn(toWorld);
    std::vector<WaterPlunge> out;
    for (const auto& [root, members] : parts) {
        float lo = at[members.front()].y;
        float hi = lo;
        for (const std::size_t i : members) {
            lo = std::min(lo, at[i].y);
            hi = std::max(hi, at[i].y);
        }
        const float drop = hi - lo;
        if (drop < kMinPlungeDrop) {
            continue;
        }
        const float band = lo + std::max(0.02f, 0.12f * drop); // a foot is seldom level to the millimetre
        glm::vec2 run(0.0f);
        glm::vec2 mean(0.0f);
        std::size_t count = 0;
        for (const std::size_t i : members) {
            if (at[i].y > band) {
                continue;
            }
            const glm::vec3 lane = turn * glm::vec3(mesh.vertices[i].normal.x, 0.0f, mesh.vertices[i].normal.z);
            run += glm::vec2(lane.x, lane.z);
            mean += glm::vec2(at[i].x, at[i].z);
            ++count;
        }
        mean /= static_cast<float>(count);
        WaterPlunge p;
        if (glm::length(run) > 1e-4f) {
            p.outward = glm::normalize(run);
        }
        const glm::vec2 across(-p.outward.y, p.outward.x);
        float left = 1e30f, right = -1e30f, reach = -1e30f;
        for (const std::size_t i : members) {
            if (at[i].y > band) {
                continue;
            }
            const glm::vec2 d = glm::vec2(at[i].x, at[i].z) - mean;
            left = std::min(left, glm::dot(d, across));
            right = std::max(right, glm::dot(d, across));
            reach = std::max(reach, glm::dot(d, p.outward));
        }
        const glm::vec2 middle = mean + across * (0.5f * (left + right)) + p.outward * reach;
        p.center = glm::vec3(middle.x, lo, middle.y);
        p.halfWidth = std::max(0.5f * (right - left), 0.05f);
        p.drop = drop;
        const float brow = hi - std::max(0.02f, 0.12f * drop);
        float back = -1e30f;
        for (const std::size_t i : members) {
            if (at[i].y >= brow) {
                back = std::max(back, glm::dot(middle - glm::vec2(at[i].x, at[i].z), p.outward));
            }
        }
        p.run = std::max(back, 0.0f);
        out.push_back(p);
    }
    std::stable_sort(out.begin(), out.end(), [](const WaterPlunge& a, const WaterPlunge& b) { return a.drop > b.drop; });
    return out;
}

void landPlunges(std::span<WaterPlunge> plunges, std::span<const WaterPool> pools) {
    for (WaterPlunge& p : plunges) {
        const float foot = p.center.y;
        float level = foot;
        for (const WaterPool& pool : pools) {
            if (p.center.x >= pool.lo.x && p.center.x <= pool.hi.x && p.center.z >= pool.lo.y && p.center.z <= pool.hi.y &&
                pool.level > level && pool.level < foot + 0.5f * p.drop) {
                level = pool.level;
            }
        }
        p.drop -= level - foot;
        p.center.y = level;
    }
}

std::span<const WaterPlunge> WaterPlungeFinder::update(const Scene& scene) {
    const bool any = std::any_of(scene.waters.begin(), scene.waters.end(),
                                 [](const WaterSurface& w) { return w.settings.splash > 0.0f; });
    if (!any) {
        keys_.clear();
        plunges_.clear();
        return plunges_;
    }
    std::vector<Key> keys;
    for (const Entity& e : scene.entities) {
        if (e.style != MeshStyle::Water || !e.visible || e.mesh >= scene.meshes.size()) {
            continue;
        }
        const auto surface = std::find_if(scene.waters.begin(), scene.waters.end(),
                                          [&](const WaterSurface& w) { return w.program == e.material.program; });
        if (surface == scene.waters.end()) {
            continue;
        }
        keys.push_back({e.mesh, static_cast<std::size_t>(surface - scene.waters.begin()), e.transform.matrix(),
                        surface->settings.splash, surface->settings.foamColor});
    }
    if (keys == keys_ && identity_ == scene.identity && meshVersion_ == scene.meshVersion) {
        return plunges_;
    }
    keys_ = std::move(keys);
    identity_ = scene.identity;
    meshVersion_ = scene.meshVersion;
    plunges_.clear();
    std::vector<WaterPool> pools;
    for (const Key& k : keys_) {
        const MeshData& mesh = scene.meshes[k.mesh];
        glm::vec3 lo(1e30f), hi(-1e30f);
        for (const Vertex& v : mesh.vertices) {
            const glm::vec3 p(k.place * glm::vec4(v.position, 1.0f));
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
        if (hi.y - lo.y >= 0.0f && hi.y - lo.y < 0.05f) {
            pools.push_back({{lo.x, lo.z}, {hi.x, hi.z}, hi.y});
        }
        if (k.amount > 0.0f) {
            for (WaterPlunge p : findWaterPlunges(mesh, k.place)) {
                p.amount = k.amount;
                p.color = k.color;
                plunges_.push_back(p);
            }
        }
    }
    landPlunges(plunges_, pools);
    std::stable_sort(plunges_.begin(), plunges_.end(),
                     [](const WaterPlunge& a, const WaterPlunge& b) { return a.drop > b.drop; });
    if (plunges_.size() > kMaxWaterPlunges) {
        plunges_.resize(kMaxWaterPlunges);
    }
    return plunges_;
}

} // namespace avgen::scene
