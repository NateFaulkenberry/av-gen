#pragma once

// When a clip puts each foot down, and where (ADR-3231). Read from the clip once, so that knowing a footfall costs a
// comparison of clip times: no pose is worked out to detect one.

#include "scene/motion_analysis.hpp"
#include "scene/skeleton.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace avgen::scene {
struct AnimationClip;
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

struct FootSpan {
    scene::ContactSpan span;
    glm::vec3 sole{0.0f};    // where the foot comes down, model space, on the model's ground
    glm::vec3 falling{0.0f}; // how the foot was moving just before, model units per clip second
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
                                         const std::vector<scene::ContactTrack>* known);

private:
    using Key = std::pair<const scene::Skeleton*, std::pair<const void*, std::size_t>>;
    std::map<Key, std::vector<FootTrack>> clips_;
};

} // namespace avgen::contact
