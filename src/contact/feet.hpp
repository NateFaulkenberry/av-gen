#pragma once

// When a clip puts each foot down, and where (ADR-3231). Read from the clip once, so that knowing a footfall costs a
// comparison of clip times: no pose is worked out to detect one.

#include "scene/motion_analysis.hpp"
#include "scene/skeleton.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace avgen::scene {
struct AnimationClip;
struct MeshData;
}

namespace avgen::contact {

// The joints that are feet, by name: "LeftFoot", "foot.L", "hoof_fr", "paw", and an ankle or a toe where a skeleton
// has nothing nearer. Empty for a skeleton that names none.
[[nodiscard]] std::vector<std::string> footJoints(const scene::Skeleton& skeleton);

// A joint's name as a person would say it: "mixamorig:LeftFoot" -> "left_foot", "foot.R" -> "right_foot".
[[nodiscard]] std::string partName(const std::string& joint);

struct BodySize { // in the model's own units
    float height = 1.0f;
    float radius = 0.25f;
    float floor = 0.0f; // where the model's ground is, up from its origin
};
[[nodiscard]] BodySize bodySize(const scene::Skeleton& skeleton);

// What a model has for feet: for each foot joint, the vertices that go where it goes (ADR-3252).
struct Soles {
    struct Point {
        glm::vec3 at{0.0f}; // as the mesh has it
        std::uint16_t palette[4] = {0, 0, 0, 0};
        glm::vec4 weights{0.0f};
    };
    std::vector<std::vector<Point>> feet; // as the joints asked for; empty where no mesh hangs on one
};
[[nodiscard]] Soles solesOf(const scene::Skeleton& skeleton, const std::vector<std::string>& feet,
                            std::span<const scene::MeshData* const> skins);

struct FootSpan {
    scene::ContactSpan span;
    glm::vec3 joint{0.0f};   // under the foot's joint where it comes down, model space, on the model's ground
    glm::vec3 falling{0.0f}; // how the foot was moving just before, model units per clip second

    // Its sole, while it is down. Without a mesh to tell by there is no size, and it is under the joint.
    glm::vec3 toes{0.0f, 0.0f, 1.0f}; // from heel to toe, level
    glm::vec2 size{0.0f};             // its length and width
    float flatFrom = 0.0f, flatTo = 0.0f; // clip seconds after `span` began between which all of it is down
    std::vector<glm::vec3> middles;   // of it, evenly through the span: a clip walks on the spot, so it moves back
    [[nodiscard]] glm::vec3 middle(float after) const;
};
struct FootTrack {
    bool always = false; // the clip never lifts it
    float ankle = 0.0f;  // the joint's height above the model's ground when the foot is flat on it, model units
    std::vector<FootSpan> spans;
};

class FootLibrary {
public:
    void clear() { clips_.clear(); }
    // One track for each of `joints`, in their order. `known` are the clip's own contact tracks where the rig has
    // been analysed for them; without, they are found here. Kept for as long as the skeleton and the clips are.
    const std::vector<FootTrack>& tracks(const scene::Skeleton& skeleton, const std::vector<scene::AnimationClip>& clips,
                                         std::size_t clip, const std::vector<std::string>& joints,
                                         const std::vector<scene::ContactTrack>* known, const Soles* soles = nullptr);

private:
    using Key = std::pair<const scene::Skeleton*, std::pair<const void*, std::size_t>>;
    std::map<Key, std::vector<FootTrack>> clips_;
};

} // namespace avgen::contact
