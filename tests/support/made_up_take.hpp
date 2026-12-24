#pragma once

// Takes on the made-up body (made_up_rig.hpp): poses as a function of the second, written as the GLB a Blender run would leave, and
// the notes it writes beside it.

#include "support/made_up_rig.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <functional>
#include <vector>

namespace avgen::testsupport {

using PoseAt = std::function<std::vector<scene::Transform>(double)>;

// Standing at ease, and shifting its weight a little from foot to foot: nothing wrong with it.
struct Stander {
    glm::vec3 left{0.10f, biped::kAnkle, 0.0f};
    glm::vec3 right{-0.10f, biped::kAnkle, 0.0f};
    glm::vec3 hips{0.0f, 0.86f, 0.0f};
    float yaw = 0.0f; // the hips'
};
inline std::vector<scene::Transform> stand(const Stander& s) {
    const std::vector<RigJoint> joints = biped::joints();
    std::vector<scene::Transform> pose(joints.size());
    for (std::size_t j = 0; j < joints.size(); ++j) {
        pose[j].position = joints[j].offset;
    }
    const glm::quat turn = glm::angleAxis(s.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    pose[biped::Hips].position = s.hips;
    pose[biped::Hips].rotation = turn;
    biped::reach(pose, biped::ThighL, s.hips, turn, s.left, 0.0f);
    biped::reach(pose, biped::ThighR, s.hips, turn, s.right, 0.0f);
    return pose;
}
inline std::vector<scene::Transform> atEase(double t, float width = 0.04f) {
    Stander s;
    s.hips.x = width * static_cast<float>(std::sin(3.14159 * t));
    return stand(s);
}

inline std::vector<glm::vec3> placesOf(const std::vector<scene::Transform>& pose) {
    const std::vector<RigJoint> joints = biped::joints();
    std::vector<glm::mat4> model(joints.size());
    std::vector<glm::vec3> out;
    for (std::size_t j = 0; j < joints.size(); ++j) {
        const glm::mat4 local = glm::translate(glm::mat4(1.0f), pose[j].position) * glm::mat4_cast(pose[j].rotation);
        model[j] = joints[j].parent < 0 ? local : model[static_cast<std::size_t>(joints[j].parent)] * local;
        out.emplace_back(model[j][3]);
    }
    return out;
}

inline RigClip clipOf(const std::string& name, const PoseAt& pose, int frames, double fps = 30.0) {
    RigClip c;
    c.name = name;
    for (int f = 0; f < frames; ++f) {
        c.times.push_back(static_cast<float>(f / fps));
        c.poses.push_back(pose(f / fps));
    }
    return c;
}

// The notes, as the take job writes them.
inline nlohmann::json notesOf(const std::string& name, const PoseAt& pose, int frames, double fps = 30.0) {
    using nlohmann::json;
    const std::vector<RigJoint> joints = biped::joints();
    json places = json::object();
    for (int f = 0; f < frames; ++f) {
        const std::vector<glm::vec3> p = placesOf(pose(f / fps));
        for (std::size_t j = 0; j < joints.size(); ++j) {
            places[joints[j].name].push_back({p[j].x, p[j].y, p[j].z});
        }
    }
    json limbs = json::array();
    for (const char* s : {"l", "r"}) {
        const std::string e = std::string(".") + s;
        limbs.push_back({"arm" + e, "hand" + e});
        limbs.push_back({"thigh" + e, "shin" + e});
        limbs.push_back({"shin" + e, "foot" + e});
    }
    return json{{"version", 1}, {"fps", fps}, {"frames", frames}, {"seconds", (frames - 1) / fps}, {"facing", 0.0}, {"unit", 0.84 / 0.9}, {"clip", name},
                {"path", json::array()}, {"contacts", json::array()}, {"asked", json::array()}, {"feet", {{"L", {"foot.l"}}, {"R", {"foot.r"}}}},
                {"joints", places}, {"limbs", limbs}};
}

} // namespace avgen::testsupport
