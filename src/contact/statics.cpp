#include "contact/statics.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace avgen::contact {

// ---- XzGrid ----------------------------------------------------------------------------------

void XzGrid::clear() { *this = XzGrid{}; }

void XzGrid::add(glm::vec2 lo, glm::vec2 hi) { boxes_.push_back({lo, hi}); }

glm::ivec2 XzGrid::cellOf(glm::vec2 p) const {
    const glm::vec2 c = (p - origin_) / cell_;
    return {static_cast<int>(std::clamp(std::floor(c.x), 0.0f, static_cast<float>(cells_.x - 1))),
            static_cast<int>(std::clamp(std::floor(c.y), 0.0f, static_cast<float>(cells_.y - 1)))};
}

void XzGrid::build(float cell) {
    wide_.clear();
    start_.clear();
    items_.clear();
    cells_ = glm::ivec2(0);
    if (boxes_.empty()) {
        return;
    }
    glm::vec2 lo(std::numeric_limits<float>::max());
    glm::vec2 hi(std::numeric_limits<float>::lowest());
    for (const Box& b : boxes_) {
        lo = glm::min(lo, b.lo);
        hi = glm::max(hi, b.hi);
    }
    // At most a million cells, however far apart the scene's things are.
    const glm::vec2 size = glm::max(hi - lo, glm::vec2(1e-3f));
    cell_ = std::max({cell, size.x / 1024.0f, size.y / 1024.0f});
    origin_ = lo;
    cells_ = glm::ivec2(static_cast<int>(size.x / cell_) + 1, static_cast<int>(size.y / cell_) + 1);
    const std::size_t count = static_cast<std::size_t>(cells_.x) * static_cast<std::size_t>(cells_.y);
    start_.assign(count + 1, 0);
    constexpr int kWide = 4096;
    const auto each = [&](std::uint32_t i, const auto& fn) {
        const glm::ivec2 a = cellOf(boxes_[i].lo);
        const glm::ivec2 b = cellOf(boxes_[i].hi);
        for (int z = a.y; z <= b.y; ++z) {
            for (int x = a.x; x <= b.x; ++x) {
                fn(static_cast<std::size_t>(z) * static_cast<std::size_t>(cells_.x) + static_cast<std::size_t>(x));
            }
        }
    };
    std::vector<std::uint8_t> isWide(boxes_.size(), 0);
    for (std::uint32_t i = 0; i < boxes_.size(); ++i) {
        const glm::ivec2 span = cellOf(boxes_[i].hi) - cellOf(boxes_[i].lo) + 1;
        if (span.x * span.y > kWide) {
            isWide[i] = 1;
            wide_.push_back(i);
            continue;
        }
        each(i, [&](std::size_t c) { ++start_[c + 1]; });
    }
    for (std::size_t c = 0; c < count; ++c) {
        start_[c + 1] += start_[c];
    }
    items_.resize(start_[count]);
    std::vector<std::uint32_t> at(start_.begin(), start_.end() - 1);
    for (std::uint32_t i = 0; i < boxes_.size(); ++i) {
        if (isWide[i] == 0) {
            each(i, [&](std::size_t c) { items_[at[c]++] = i; });
        }
    }
}

void XzGrid::visit(glm::vec2 lo, glm::vec2 hi, const std::function<void(std::uint32_t)>& fn) const {
    if (cells_.x == 0) {
        return;
    }
    found_.assign(wide_.begin(), wide_.end());
    const glm::vec2 end = origin_ + glm::vec2(cells_) * cell_;
    if (hi.x >= origin_.x && hi.y >= origin_.y && lo.x <= end.x && lo.y <= end.y) {
        const glm::ivec2 a = cellOf(lo);
        const glm::ivec2 b = cellOf(hi);
        for (int z = a.y; z <= b.y; ++z) {
            for (int x = a.x; x <= b.x; ++x) {
                const std::size_t c = static_cast<std::size_t>(z) * static_cast<std::size_t>(cells_.x) + static_cast<std::size_t>(x);
                found_.insert(found_.end(), items_.begin() + start_[c], items_.begin() + start_[c + 1]);
            }
        }
    }
    std::sort(found_.begin(), found_.end());
    found_.erase(std::unique(found_.begin(), found_.end()), found_.end());
    for (const std::uint32_t i : found_) {
        const Box& box = boxes_[i];
        if (box.lo.x <= hi.x && box.hi.x >= lo.x && box.lo.y <= hi.y && box.hi.y >= lo.y) {
            fn(i);
        }
    }
}

// ---- SolidMeshes -----------------------------------------------------------------------------

void SolidMeshes::clear() {
    meshes_.clear();
    pieces_.clear();
    grid_.clear();
    drifts_.clear();
    floats_ = false;
}

std::uint32_t SolidMeshes::addMesh(MeshFn mesh, const glm::vec3& lo, const glm::vec3& hi, std::uint64_t shape) {
    meshes_.push_back(Mesh{std::move(mesh), lo, hi, shape, nullptr});
    return static_cast<std::uint32_t>(meshes_.size() - 1);
}

void SolidMeshes::addPiece(std::uint32_t mesh, const glm::mat4& toWorld, Piece piece) {
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    const Mesh& m = meshes_[mesh];
    for (int k = 0; k < 8; ++k) {
        const glm::vec3 corner((k & 1) != 0 ? m.hi.x : m.lo.x, (k & 2) != 0 ? m.hi.y : m.lo.y, (k & 4) != 0 ? m.hi.z : m.lo.z);
        const glm::vec3 p(toWorld * glm::vec4(corner, 1.0f));
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    if (std::abs(glm::determinant(toWorld)) < 1e-12f) {
        return; // scaled to nothing
    }
    const glm::vec3 reach = piece.floats.reach;
    floats_ = floats_ || piece.floats.drift != 0;
    pieces_.push_back(Placed{mesh, toWorld, glm::inverse(toWorld), hi.y, lo.y, std::move(piece)});
    grid_.add({lo.x - reach.x, lo.z - reach.z}, {hi.x + reach.x, hi.z + reach.z});
}

void SolidMeshes::build() { grid_.build(4.0f); }

std::size_t SolidMeshes::indexed() const {
    return static_cast<std::size_t>(
        std::count_if(meshes_.begin(), meshes_.end(), [](const Mesh& m) { return m.bvh != nullptr; }));
}

const scene::route::TriBvh& SolidMeshes::treeOf(const Mesh& m) {
    if (m.bvh == nullptr) {
        const std::shared_ptr<const scene::MeshData> data = m.load();
        std::vector<glm::vec3> positions;
        std::vector<std::uint32_t> indices;
        if (data != nullptr) {
            positions.reserve(data->vertices.size());
            for (const scene::Vertex& v : data->vertices) {
                positions.push_back(v.position);
            }
            indices = data->indices;
        }
        m.bvh = std::make_unique<scene::route::TriBvh>(positions, indices);
    }
    return *m.bvh;
}

bool SolidMeshes::anyWater() const {
    return std::any_of(pieces_.begin(), pieces_.end(), [](const Placed& p) { return p.piece.water; });
}

bool SolidMeshes::clearOf(const glm::vec3& at, float radius) const {
    bool clear = true;
    grid_.visit({at.x - radius, at.z - radius}, {at.x + radius, at.z + radius}, [&](std::uint32_t i) {
        const Placed& p = pieces_[i];
        const glm::vec3 here = at - driftOf(drifts_, p.piece.floats.drift); // from where it rests
        if (!clear || p.piece.water || p.bottom > here.y + radius || p.top < here.y - radius) {
            return;
        }
        // As far in the model's own space as it can be, whichever way that is.
        const glm::mat3 m(p.toLocal);
        const float scale = std::sqrt(glm::dot(m[0], m[0]) + glm::dot(m[1], m[1]) + glm::dot(m[2], m[2]));
        clear = !treeOf(meshes_[p.mesh]).nearest(glm::vec3(p.toLocal * glm::vec4(here, 1.0f)), radius * scale, scene::route::TriFilter::All).found;
    });
    return clear;
}

GroundHit SolidMeshes::along(const glm::vec3& from, const glm::vec3& to, bool water) const {
    GroundHit best;
    const glm::vec3 aside(2.7e-5f, 1.9e-5f, 3.9e-5f); // as in `below`
    const glm::vec3 way = to - from;
    float nearest = 1.0f;
    const glm::vec3 lo = glm::min(from, to);
    const glm::vec3 hi = glm::max(from, to);
    grid_.visit({lo.x, lo.z}, {hi.x, hi.z}, [&](std::uint32_t i) {
        const Placed& p = pieces_[i];
        const glm::vec3 drift = driftOf(drifts_, p.piece.floats.drift);
        if (p.piece.water != water || p.bottom > hi.y - drift.y || p.top < lo.y - drift.y) {
            return;
        }
        const scene::route::TriBvh& tree = treeOf(meshes_[p.mesh]);
        const glm::vec3 origin(p.toLocal * glm::vec4(from - drift + aside, 1.0f));
        const glm::vec3 dir(p.toLocal * glm::vec4(way, 0.0f));
        const float scale = glm::length(dir);
        if (scale < 1e-9f) {
            return;
        }
        const scene::route::TriBvh::Hit hit = tree.ray(origin, dir / scale, nearest * scale, scene::route::TriFilter::All);
        if (!hit.found || hit.t / scale > nearest) {
            return;
        }
        nearest = hit.t / scale;
        best.found = true;
        best.point = from + nearest * way;
        best.piece = i;
        const glm::vec3 n = glm::transpose(glm::mat3(p.toLocal)) * tree.normal(hit.triangle);
        const float len = glm::length(n);
        best.normal = len > 1e-12f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f);
        best.normal = glm::dot(best.normal, way) > 0.0f ? -best.normal : best.normal;
    });
    return best;
}

GroundHit SolidMeshes::below(const glm::vec3& straight, float reach) const {
    GroundHit best;
    // A few hundredths of a millimetre aside: models are full of edges at round numbers, and a ray exactly along one
    // can pass between the two triangles that share it.
    const glm::vec3 from = straight + glm::vec3(2.7e-5f, 0.0f, 3.9e-5f);
    float nearest = reach;
    grid_.visit({from.x, from.z}, {from.x, from.z}, [&](std::uint32_t i) {
        const Placed& p = pieces_[i];
        const glm::vec3 here = from - driftOf(drifts_, p.piece.floats.drift); // from where it rests
        if (p.bottom > here.y || p.top < here.y - nearest) {
            return;
        }
        const scene::route::TriBvh& tree = treeOf(meshes_[p.mesh]);
        // The ray in the model's own space, unnormalised, so that one unit of `t` is one metre of world.
        const glm::vec3 origin(p.toLocal * glm::vec4(here, 1.0f));
        const glm::vec3 down(p.toLocal * glm::vec4(0.0f, -1.0f, 0.0f, 0.0f));
        const float scale = glm::length(down);
        const scene::route::TriBvh::Hit hit =
            tree.ray(origin, down / scale, nearest * scale, scene::route::TriFilter::All);
        if (!hit.found || hit.t / scale > nearest) {
            return;
        }
        nearest = hit.t / scale;
        best.found = true;
        best.point = straight - glm::vec3(0.0f, nearest, 0.0f);
        best.piece = i;
        const glm::vec3 local = tree.normal(hit.triangle);
        glm::vec3 n = glm::transpose(glm::mat3(p.toLocal)) * local;
        const float len = glm::length(n);
        n = len > 1e-12f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f);
        best.normal = n.y < 0.0f ? -n : n;
    });
    return best;
}

// ---- PlantField ------------------------------------------------------------------------------

float plantReach(float height, float halfWidth) {
    // Above head height a body meets the stem, not the crown.
    if (height > 3.0f) {
        return std::clamp(height * 0.03f, 0.08f, std::max(halfWidth, 0.08f));
    }
    return std::clamp(halfWidth * 0.8f, 0.03f, 1.5f);
}

void PlantField::clear() { *this = PlantField{}; }

std::uint32_t PlantField::addKind(Kind kind) {
    kinds_.push_back(std::move(kind));
    return static_cast<std::uint32_t>(kinds_.size() - 1);
}

void PlantField::add(const Plant& p) {
    plants_.push_back(p);
    const Floating& floats = kinds_[p.kind].floats;
    floats_ = floats_ || floats.drift != 0;
    const glm::vec2 r = std::max(p.radius, p.spread) + glm::vec2(floats.reach.x, floats.reach.z);
    grid_.add({p.root.x - r.x, p.root.z - r.y}, {p.root.x + r.x, p.root.z + r.y});
}

void PlantField::build() { grid_.build(1.5f); }

namespace {
void mix(std::uint64_t& h, std::uint64_t v) {
    h += v + 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
}
void mix(std::uint64_t& h, const glm::vec3& v) {
    mix(h, (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(v.x)) << 32) | std::bit_cast<std::uint32_t>(v.y));
    mix(h, std::bit_cast<std::uint32_t>(v.z));
}
} // namespace

void SolidMeshes::mixPlaced(std::uint64_t& h, const Placed& p) const {
    const Mesh& mesh = meshes_[p.mesh];
    mix(h, mesh.shape);
    mix(h, mesh.lo);
    mix(h, mesh.hi);
    for (int c = 0; c < 4; ++c) {
        mix(h, glm::vec3(p.toWorld[c]));
    }
    mix(h, std::hash<std::string>{}(p.piece.surface));
    mix(h, (static_cast<std::uint64_t>(static_cast<std::uint32_t>(p.piece.instance)) << 1) | (p.piece.water ? 1u : 0u));
    mix(h, p.piece.floats.way);
}

void SolidMeshes::fingerprint(Fingerprints& out) const {
    std::uint64_t* h = nullptr;
    const std::string* of = nullptr;
    for (const Placed& p : pieces_) {
        if (of == nullptr || *of != p.piece.node) { // copies of one thing follow each other
            h = &out[p.piece.node];
            of = &p.piece.node;
        }
        mixPlaced(*h, p);
    }
}

std::uint64_t SolidMeshes::print(glm::vec2 lo, glm::vec2 hi) const {
    std::uint64_t out = 0;
    grid_.visit(lo, hi, [&](std::uint32_t i) {
        std::uint64_t h = 0;
        mixPlaced(h, pieces_[i]);
        out += h; // in whatever order they are found
    });
    return out;
}

void PlantField::fingerprint(Fingerprints& out) const {
    std::vector<std::uint64_t*> of;
    for (const Kind& k : kinds_) {
        of.push_back(&out[k.node]);
        mix(*of.back(), std::hash<std::string>{}(k.surface));
        mix(*of.back(), k.floats.way);
    }
    for (const Plant& p : plants_) {
        std::uint64_t& h = *of[p.kind];
        mix(h, p.root);
        mix(h, glm::vec3(p.radius, p.height, p.spread));
        mix(h, static_cast<std::uint32_t>(p.instance));
    }
}

} // namespace avgen::contact
