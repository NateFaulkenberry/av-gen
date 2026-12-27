#pragma once

// When the people of a crowd put their feet down, and where (ADR-3231, ADR-3239). A crowd is posed by its gait and the
// clock, so a footfall is a comparison of clip times and nobody's pose is worked out to find one.

#include "contact/feet.hpp"
#include "crowd/crowd_world.hpp"
#include "scene/animation.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::contact {

// How one person in the crowd is drawn. The order is the crowd's own.
struct CrowdMember {
    const scene::Skeleton* skeleton = nullptr; // null: nothing with feet
    const std::vector<scene::AnimationClip>* clips = nullptr;
    const std::vector<std::vector<scene::ContactTrack>>* contacts = nullptr; // a clip's own, when it has them
    std::vector<const scene::MeshData*> skins; // read once, when the feet are made
    float scale = 1.0f;
};

class CrowdFeet {
public:
    explicit CrowdFeet(std::vector<CrowdMember> members);
    [[nodiscard]] std::size_t size() const { return members_.size(); }
    // Of one person, in metres; a person's where nothing is known of them.
    [[nodiscard]] BodySize bodyOf(std::size_t person) const;

    struct Down {
        std::size_t person = 0;
        double at = 0.0;
        glm::vec3 point{0.0f}; // where the clip puts it, on the level the person walks on
        float yaw = 0.0f;
        glm::vec3 print{0.0f}; // where the middle of the foot is once all of it is down, on the same level
        float toes = 0.0f;     // the way it points, as `yaw`
        glm::vec2 sole{0.0f};  // its length and width, metres
        double since = 0.0;    // when what it plays began, and another clip began to leave the picture
        float speed = 0.0f; // metres a second, downwards
    };
    // The feet that came down in the step the crowd has just taken.
    void step(const crowd::CrowdWorld& crowd, const std::function<void(const Down&)>& down);

private:
    struct Look { // what one model does with its feet, shared by everyone drawn with it
        BodySize size;
        std::vector<std::string> feet;
        Soles soles;
        FootLibrary tracks;
    };
    std::vector<CrowdMember> members_;
    std::map<const void*, Look> looks_;
    std::vector<Look*> lookOf_;
};

} // namespace avgen::contact
