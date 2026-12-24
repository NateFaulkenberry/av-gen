#pragma once

// A character that is nobody's: a few named joints, boxes for a body, and clips given as poses, written as a GLB in the
// temp directory. For tests of finished joints, which may not carry a real character's file.

#include "scene/skeleton.hpp"
#include "support/temp_dir.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::testsupport {

struct RigJoint {
    std::string name;
    int parent = -1;
    glm::vec3 offset{0.0f}; // from the parent, at rest; joints rest unturned
};
struct RigClip {
    std::string name;
    std::vector<float> times;
    std::vector<std::vector<scene::Transform>> poses; // [frame][joint], local
    std::vector<float> smile;                         // [frame], or empty: the weight of the face's one shape
};

inline std::filesystem::path writeRigGlb(const std::string& name, const std::vector<RigJoint>& joints,
                                         const std::vector<RigClip>& clips) {
    using nlohmann::json;
    std::vector<std::uint8_t> bin;
    json views = json::array();
    json accessors = json::array();
    const auto accessor = [&](const void* data, std::size_t bytes, std::size_t count, int component, const char* type) {
        views.push_back({{"buffer", 0}, {"byteOffset", bin.size()}, {"byteLength", bytes}});
        const auto* p = static_cast<const std::uint8_t*>(data);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
        accessors.push_back({{"bufferView", views.size() - 1}, {"componentType", component}, {"count", count}, {"type", type}});
        return accessors.size() - 1;
    };
    std::vector<glm::vec3> rest(joints.size());
    json nodes = json::array();
    json roots = json::array();
    for (std::size_t j = 0; j < joints.size(); ++j) {
        const RigJoint& joint = joints[j];
        rest[j] = joint.offset + (joint.parent >= 0 ? rest[static_cast<std::size_t>(joint.parent)] : glm::vec3(0.0f));
        nodes.push_back({{"name", joint.name}, {"translation", {joint.offset.x, joint.offset.y, joint.offset.z}}});
        if (joint.parent < 0) {
            roots.push_back(j);
        } else {
            nodes[static_cast<std::size_t>(joint.parent)]["children"].push_back(j);
        }
    }
    // A box at every joint, all of it that joint's.
    std::vector<glm::vec3> positions;
    std::vector<glm::vec3> normals;
    std::vector<std::uint8_t> on;
    std::vector<float> weights;
    std::vector<std::uint32_t> indices;
    for (std::size_t j = 0; j < joints.size(); ++j) {
        const auto base = static_cast<std::uint32_t>(positions.size());
        for (int k = 0; k < 8; ++k) {
            const glm::vec3 corner((k & 1) != 0 ? 1.0f : -1.0f, (k & 2) != 0 ? 1.0f : -1.0f, (k & 4) != 0 ? 1.0f : -1.0f);
            positions.push_back(rest[j] + (corner * 0.03f));
            normals.push_back(glm::normalize(corner));
            on.insert(on.end(), {static_cast<std::uint8_t>(j), 0, 0, 0});
            weights.insert(weights.end(), {1.0f, 0.0f, 0.0f, 0.0f});
        }
        for (const std::uint32_t k : {0u, 2u, 1u, 1u, 2u, 3u, 4u, 5u, 6u, 5u, 7u, 6u, 0u, 1u, 4u, 1u, 5u, 4u,
                                      2u, 6u, 3u, 3u, 6u, 7u, 0u, 4u, 2u, 2u, 4u, 6u, 1u, 3u, 5u, 3u, 7u, 5u}) {
            indices.push_back(base + k);
        }
    }
    glm::vec3 lo(1e30f);
    glm::vec3 hi(-1e30f);
    for (const glm::vec3& p : positions) {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    std::vector<glm::mat4> binds;
    json jointList = json::array();
    for (std::size_t j = 0; j < joints.size(); ++j) {
        binds.push_back(glm::translate(glm::mat4(1.0f), -rest[j]));
        jointList.push_back(j);
    }
    json attributes;
    attributes["POSITION"] = accessor(positions.data(), positions.size() * 12, positions.size(), 5126, "VEC3");
    accessors.back()["min"] = {lo.x, lo.y, lo.z};
    accessors.back()["max"] = {hi.x, hi.y, hi.z};
    attributes["NORMAL"] = accessor(normals.data(), normals.size() * 12, normals.size(), 5126, "VEC3");
    attributes["JOINTS_0"] = accessor(on.data(), on.size(), positions.size(), 5121, "VEC4");
    attributes["WEIGHTS_0"] = accessor(weights.data(), weights.size() * 4, positions.size(), 5126, "VEC4");
    // "Smile" spreads the head's box. Only there when a clip uses it.
    json targets = json::array();
    if (std::ranges::any_of(clips, [](const RigClip& c) { return !c.smile.empty(); })) {
        std::vector<glm::vec3> offsets(positions.size(), glm::vec3(0.0f));
        for (std::size_t v = 0; v < positions.size(); ++v) {
            if (joints[on[4 * v]].name == "head") {
                offsets[v].x = positions[v].x > 0.0f ? 0.02f : -0.02f;
            }
        }
        targets.push_back({{"POSITION", accessor(offsets.data(), offsets.size() * 12, offsets.size(), 5126, "VEC3")}});
        accessors.back()["min"] = {-0.02f, 0.0f, 0.0f};
        accessors.back()["max"] = {0.02f, 0.0f, 0.0f};
    }
    const auto index = accessor(indices.data(), indices.size() * 4, indices.size(), 5125, "SCALAR");
    const auto bind = accessor(binds.data(), binds.size() * 64, binds.size(), 5126, "MAT4");
    nodes.push_back({{"name", "body"}, {"mesh", 0}, {"skin", 0}});
    roots.push_back(nodes.size() - 1);

    json animations = json::array();
    for (const RigClip& clip : clips) {
        const auto times = accessor(clip.times.data(), clip.times.size() * 4, clip.times.size(), 5126, "SCALAR");
        accessors.back()["min"] = {clip.times.front()};
        accessors.back()["max"] = {clip.times.back()};
        json samplers = json::array();
        json channels = json::array();
        for (std::size_t j = 0; j < joints.size(); ++j) {
            std::vector<glm::vec3> t;
            std::vector<float> r;
            glm::quat before(1.0f, 0.0f, 0.0f, 0.0f);
            for (const auto& pose : clip.poses) {
                t.push_back(pose[j].position);
                const glm::quat q = glm::dot(before, pose[j].rotation) < 0.0f ? -pose[j].rotation : pose[j].rotation;
                before = q;
                r.insert(r.end(), {q.x, q.y, q.z, q.w});
            }
            const auto put = [&](std::size_t output, const char* path) {
                samplers.push_back({{"input", times}, {"output", output}, {"interpolation", "LINEAR"}});
                channels.push_back({{"sampler", samplers.size() - 1}, {"target", {{"node", j}, {"path", path}}}});
            };
            put(accessor(t.data(), t.size() * 12, t.size(), 5126, "VEC3"), "translation");
            put(accessor(r.data(), r.size() * 4, t.size(), 5126, "VEC4"), "rotation");
        }
        if (!clip.smile.empty()) {
            samplers.push_back({{"input", times}, {"output", accessor(clip.smile.data(), clip.smile.size() * 4, clip.smile.size(), 5126, "SCALAR")},
                                {"interpolation", "LINEAR"}});
            channels.push_back({{"sampler", samplers.size() - 1}, {"target", {{"node", joints.size()}, {"path", "weights"}}}});
        }
        animations.push_back({{"name", clip.name}, {"samplers", samplers}, {"channels", channels}});
    }
    json doc{{"asset", {{"version", "2.0"}}},
             {"scene", 0},
             {"scenes", {{{"nodes", roots}}}},
             {"nodes", nodes},
             {"meshes", {{{"primitives", {{{"attributes", attributes}, {"indices", index}}}}}}},
             {"skins", {{{"joints", jointList}, {"inverseBindMatrices", bind}}}},
             {"buffers", {{{"byteLength", bin.size()}}}},
             {"bufferViews", views},
             {"accessors", accessors}};
    if (!targets.empty()) {
        doc["meshes"][0]["primitives"][0]["targets"] = targets;
        doc["meshes"][0]["weights"] = {0.0f};
        doc["meshes"][0]["extras"]["targetNames"] = {"Smile"};
    }
    if (!animations.empty()) {
        doc["animations"] = animations;
    }
    std::string text = doc.dump();
    while (text.size() % 4 != 0) {
        text.push_back(' ');
    }
    const auto path = processTempDir() / ("avgen_" + name + ".glb");
    std::ofstream out(path, std::ios::binary);
    const auto u32 = [&](std::size_t v) {
        for (int i = 0; i < 4; ++i) {
            out.put(static_cast<char>((v >> (8 * i)) & 0xFF));
        }
    };
    u32(0x46546C67u);
    u32(2);
    u32(12 + 8 + text.size() + 8 + bin.size());
    u32(text.size());
    u32(0x4E4F534Au);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    u32(bin.size());
    u32(0x004E4942u);
    out.write(reinterpret_cast<const char*>(bin.data()), static_cast<std::streamsize>(bin.size()));
    return path;
}

// A two-legged one, 1.6 m, facing +Z, standing on y = 0. `foot.l` and `foot.r` are ankles, 8 cm up.
namespace biped {
enum Joint : std::uint8_t { Hips, Spine, Head, ArmL, HandL, ArmR, HandR, ThighL, ShinL, FootL, ThighR, ShinR, FootR, Count };
inline constexpr float kThigh = 0.42f;
inline constexpr float kShin = 0.42f;
inline constexpr float kAnkle = 0.08f;

inline std::vector<RigJoint> joints() {
    return {{"hips", -1, {0.0f, 0.90f, 0.0f}},      {"spine", Hips, {0.0f, 0.20f, 0.0f}},
            {"head", Spine, {0.0f, 0.35f, 0.0f}},   {"arm.l", Spine, {0.20f, 0.25f, 0.0f}},
            {"hand.l", ArmL, {0.0f, -0.55f, 0.0f}}, {"arm.r", Spine, {-0.20f, 0.25f, 0.0f}},
            {"hand.r", ArmR, {0.0f, -0.55f, 0.0f}}, {"thigh.l", Hips, {0.10f, 0.02f, 0.0f}},
            {"shin.l", ThighL, {0.0f, -kThigh, 0.0f}}, {"foot.l", ShinL, {0.0f, -kShin, 0.0f}},
            {"thigh.r", Hips, {-0.10f, 0.02f, 0.0f}}, {"shin.r", ThighR, {0.0f, -kThigh, 0.0f}},
            {"foot.r", ShinR, {0.0f, -kShin, 0.0f}}};
}

// Turns one leg so its ankle is at `ankle` with the foot turned to `yaw`, given the hips' place and turn: all world.
inline void reach(std::vector<scene::Transform>& pose, Joint thigh, const glm::vec3& hips, const glm::quat& turn,
                  const glm::vec3& ankle, float yaw) {
    const glm::vec3 root = hips + (turn * pose[thigh].position);
    const glm::vec3 to = glm::inverse(turn) * (ankle - root);
    const float d = std::min(glm::length(to), kThigh + kShin - 1e-4f);
    // The knee goes forward: the thigh's angle off the line to the ankle, about the hips' own sideways axis.
    const float bend = std::acos(std::clamp(((kThigh * kThigh) + (d * d) - (kShin * kShin)) / (2.0f * kThigh * d), -1.0f, 1.0f));
    const float knee = std::acos(std::clamp(((kThigh * kThigh) + (kShin * kShin) - (d * d)) / (2.0f * kThigh * kShin), -1.0f, 1.0f));
    const glm::quat aim = glm::rotation(glm::vec3(0.0f, -1.0f, 0.0f), glm::normalize(to));
    const glm::quat upper = aim * glm::angleAxis(-bend, glm::vec3(1.0f, 0.0f, 0.0f));
    const glm::quat lower = glm::angleAxis(glm::pi<float>() - knee, glm::vec3(1.0f, 0.0f, 0.0f));
    pose[thigh].rotation = upper;
    pose[thigh + 1].rotation = lower;
    pose[thigh + 2].rotation = glm::inverse(turn * upper * lower) * glm::angleAxis(yaw, glm::vec3(0.0f, 1.0f, 0.0f));
}
} // namespace biped

} // namespace avgen::testsupport
