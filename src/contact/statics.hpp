#pragma once

// The things that do not move, as the detectors see them (ADR-3232): the surfaces a foot or a landing craft can come
// down on, and the plants a body can brush. Built once from the flattened scene, whatever program the models came
// from, and asked at every step. The terrain is not here: a height field answers for itself (scene::IGroundQuery).

#include "scene/camera_route_mesh.hpp"
#include "scene/scene_types.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace avgen::contact {

// By the name a contact gives a thing: a number that is another when any of it was moved, reshaped, renumbered or made of
// something else.
using Fingerprints = std::map<std::string, std::uint64_t, std::less<>>;

// Items by where they are on the ground. An item wide enough to be in very many cells is in every answer instead.
class XzGrid {
public:
    void clear();
    void add(glm::vec2 lo, glm::vec2 hi); // item n is the n-th added
    void build(float cell);
    // Calls `fn(item)` once for each item whose cells the box touches, in ascending item order.
    void visit(glm::vec2 lo, glm::vec2 hi, const std::function<void(std::uint32_t)>& fn) const;
    [[nodiscard]] std::size_t size() const { return boxes_.size(); }

private:
    struct Box {
        glm::vec2 lo, hi;
    };
    [[nodiscard]] glm::ivec2 cellOf(glm::vec2 p) const;
    std::vector<Box> boxes_;
    std::vector<std::uint32_t> wide_;
    std::vector<std::uint32_t> start_, items_; // per cell
    glm::vec2 origin_{0.0f};
    glm::ivec2 cells_{0};
    float cell_ = 1.0f;
    mutable std::vector<std::uint32_t> found_;
};

// How a thing that stays, but floats, goes about (ADR-3260). It is given where it rests.
struct Floating {
    std::uint32_t drift = 0;  // where it is just now is the drift-th of those `floatTo` is given; 0: it does not float
    glm::vec3 reach{0.0f};    // the furthest it gets from there on each axis
    std::uint64_t way = 0;    // another number when it floats another way
};
[[nodiscard]] inline glm::vec3 driftOf(const std::vector<glm::vec3>& drifts, std::uint32_t drift) {
    return drift == 0 || drift > drifts.size() ? glm::vec3(0.0f) : drifts[drift - 1];
}

struct GroundHit {
    bool found = false;
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    std::uint32_t piece = 0;
};

// Meshes to stand on. A model is indexed when something first comes over it, so a city costs nothing until walked.
class SolidMeshes {
public:
    using MeshFn = std::function<std::shared_ptr<const scene::MeshData>()>;
    struct Piece {
        std::string node;    // what a contact says was touched
        std::string surface; // what it is made of
        std::int32_t instance = -1;
        bool water = false;
        Floating floats{};
    };

    void clear();
    // `lo` and `hi` are the mesh's own box. Copies of one model pass the same `mesh` (what this returned before).
    // `shape` is a number that another model of the same size would not have.
    [[nodiscard]] std::uint32_t addMesh(MeshFn mesh, const glm::vec3& lo, const glm::vec3& hi, std::uint64_t shape = 0);
    void addPiece(std::uint32_t mesh, const glm::mat4& toWorld, Piece piece);
    void build();
    // Where what floats is from now on, from where it rests.
    void floatTo(const std::vector<glm::vec3>& drifts) { drifts_ = drifts; }
    [[nodiscard]] bool floats() const { return floats_; }

    // The first surface met going straight down from `straight`, no further than `reach`. That is the rule for layered
    // ground: a floor, a bridge or a rock ledge below it hides what is under it, and a ceiling above it is not
    // ground at all.
    [[nodiscard]] GroundHit below(const glm::vec3& straight, float reach) const;
    // The first surface from one point to another, whichever way that is; of water, or of all that is not. Its normal looks back.
    [[nodiscard]] GroundHit along(const glm::vec3& from, const glm::vec3& to, bool water = false) const;
    // Whether nothing but water is within `radius` of a point. It may say no when there is nothing.
    [[nodiscard]] bool clearOf(const glm::vec3& at, float radius) const;
    [[nodiscard]] bool anyWater() const;
    [[nodiscard]] const Piece& piece(std::uint32_t i) const { return pieces_[i].piece; }
    [[nodiscard]] std::size_t size() const { return pieces_.size(); }
    [[nodiscard]] std::size_t indexed() const; // models indexed so far
    void fingerprint(Fingerprints& out) const;
    [[nodiscard]] std::uint64_t print(glm::vec2 lo, glm::vec2 hi) const; // of all that stands over a piece of the ground

private:
    struct Mesh {
        MeshFn load;
        glm::vec3 lo, hi;
        std::uint64_t shape = 0;
        mutable std::unique_ptr<scene::route::TriBvh> bvh;
    };
    [[nodiscard]] static const scene::route::TriBvh& treeOf(const Mesh& mesh);
    struct Placed {
        std::uint32_t mesh = 0;
        glm::mat4 toWorld, toLocal;
        float top = 0.0f, bottom = 0.0f;
        Piece piece;
    };
    void mixPlaced(std::uint64_t& h, const Placed& p) const;
    std::vector<Mesh> meshes_;
    std::vector<Placed> pieces_;
    XzGrid grid_;
    std::vector<glm::vec3> drifts_;
    bool floats_ = false;
};

struct Plant {
    glm::vec3 root{0.0f};
    float radius = 0.1f; // the part a body pushes against
    float height = 0.5f;
    float spread = 0.1f; // half as wide as its leaves reach
    std::uint32_t kind = 0;      // into PlantField::kind
    std::int32_t instance = -1;
};

class PlantField {
public:
    struct Kind {
        std::string node;
        std::string surface;
        float givesWay = 1.0f; // as authored; a key on it moves the drawn plant and not this
        Floating floats{};     // its plants' roots are where they rest
    };
    void clear();
    [[nodiscard]] std::uint32_t addKind(Kind kind);
    void add(const Plant& plant);
    void build();
    [[nodiscard]] const Plant& operator[](std::uint32_t i) const { return plants_[i]; }
    [[nodiscard]] const Kind& kind(const Plant& p) const { return kinds_[p.kind]; }
    [[nodiscard]] const std::vector<Kind>& kinds() const { return kinds_; }
    [[nodiscard]] std::size_t size() const { return plants_.size(); }
    [[nodiscard]] bool empty() const { return plants_.empty(); }
    [[nodiscard]] bool floats() const { return floats_; }
    // Those that may be there; what floats, wherever it is just now.
    void near(glm::vec2 lo, glm::vec2 hi, const std::function<void(std::uint32_t)>& fn) const { grid_.visit(lo, hi, fn); }
    void fingerprint(Fingerprints& out) const;

private:
    std::vector<Kind> kinds_;
    std::vector<Plant> plants_;
    XzGrid grid_;
    bool floats_ = false;
};

// How much of a plant this tall and this wide a passing body pushes against: a tree's stem, a bush's leaves.
[[nodiscard]] float plantReach(float height, float halfWidth);

} // namespace avgen::contact
