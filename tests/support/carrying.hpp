#pragma once

// A made-up figure that takes a box from where it stands, swings it round, and lets it go while it still walks (ADR-3254): for
// the tests that need the scene and for the one that needs it drawn.

#include "app/engine.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/made_up_take.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>

namespace avgen::testsupport::carrying {

namespace fs = std::filesystem;
using nlohmann::json;

inline constexpr double kStart = 0.5137; // the cue: never on a frame
inline constexpr double kTake = 1.0;     // of the clip
inline constexpr double kLet = 2.6;
inline constexpr double kLong = 3.0;

inline std::vector<scene::Transform> turning(double t) {
    Stander s;
    const auto x = static_cast<float>(std::clamp((t - kTake) / (kLet - kTake), 0.0, 1.0));
    s.yaw = 1.2f * x * x * (3.0f - 2.0f * x);
    s.hips.y = 0.86f - 0.1f * x;
    return stand(s);
}

inline fs::path figure() {
    static const fs::path file =
        writeRigGlb("carrying", biped::joints(), {clipOf("take", turning, 91), clipOf("idle", [](double t) { return atEase(t); }, 61)});
    return file;
}

inline const glm::vec3 kStands{0.4f, 0.0f, -0.3f};
inline constexpr float kFaces = 30.0f; // degrees
inline const glm::vec3 kGoes{1.9f, 0.0f, 0.8f};
inline constexpr float kFacesThen = 75.0f;

inline glm::quat aboutUp(float degrees) { return glm::angleAxis(glm::radians(degrees), glm::vec3(0.0f, 1.0f, 0.0f)); }

struct Scene {
    double past = 0.0;           // metres the box is further than the hand
    std::optional<double> floor; // metres the ground is under where the box is let go
    std::string joint = "hand.r";
    json contact;                // merged over the contact
    json cue;                    // merged over the cue
    json then;                   // another cue
    json box;                    // merged over the box's node
    json body;                   // merged over the figure's node
    json clouds;                 // the scene's "clouds"
    json nodes = json::array();
    json actors = json::array();
    json lights = json::array();
    json rules; // the scene's "contacts"
    bool entity = false;
    bool carry = true;
    bool walks = true;
    double from = kTake;
    double to = kLet;
};

inline glm::vec3 handThen() { return kStands + aboutUp(kFaces) * placesOf(turning(kTake))[biped::HandR]; }

inline json document(const Scene& s) {
    json out{{"format", "avgen-scene"}, {"version", 1}, {"name", "carrying"}, {"entities", json::array()}, {"nodes", s.nodes}};
    out["nodes"].push_back({{"name", "one"}, {"kind", "gltf"}, {"asset", figure().string()}, {"position", {kStands.x, kStands.y, kStands.z}},
                            {"rotation", {0.0, kFaces, 0.0}}, {"animation", {{"state", "idle"}, {"blend", 0.1}, {"cullDistance", 0.0}}}});
    if (!s.body.is_null()) {
        out["nodes"].back().merge_patch(s.body);
    }
    if (!s.clouds.is_null()) {
        out["clouds"] = s.clouds;
    }
    if (!s.rules.is_null()) {
        out["contacts"] = {{"rules", s.rules}};
    }
    if (!s.lights.empty()) {
        out["lights"] = s.lights;
    }
    if (s.entity) {
        out["entities"].push_back({{"name", "one_body"}, {"node", "one"}, {"clips", {{"idle", "idle"}}}});
    }
    const glm::vec3 at = handThen() + aboutUp(kFaces) * glm::vec3(0.0f, 0.0f, 0.1f + static_cast<float>(s.past)); // 0.2 deep
    json box{{"name", "box"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {at.x, at.y, at.z}}, {"rotation", {0.0, kFaces, 0.0}},
             {"procedural", {{"source", {{"kind", "box"}, {"size", {0.2, 0.2, 0.2}}}}, {"distribution", {{"kind", "single"}}}}}};
    if (!s.box.is_null()) {
        box.merge_patch(s.box);
    }
    if (s.floor) {
        const double top = static_cast<double>(at.y) - 0.1 - 0.1 - *s.floor; // the hips have gone down by a tenth, and the box is 0.2 high
        out["nodes"].push_back({{"name", "floor"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {0.0, top - 0.05, 0.0}},
                                {"procedural", {{"source", {{"kind", "box"}, {"size", {12.0, 0.1, 12.0}}}}, {"distribution", {{"kind", "single"}}}}}});
    }
    out["nodes"].push_back(box); // last
    return out;
}

inline seq::Sequence piece(const Scene& s) {
    json contact{{"from", s.from}, {"to", s.to}, {"joint", s.joint}, {"with", {{"node", "box"}}}};
    if (s.carry) {
        contact["carry"] = true;
    }
    if (!s.contact.is_null()) {
        contact.merge_patch(s.contact);
    }
    json cue{{"time", kStart}, {"clip", "take"}, {"blend", 0.1}, {"playback", "once"}, {"adjust", "final"}, {"contacts", json::array({contact})}};
    if (!s.cue.is_null()) {
        cue.merge_patch(s.cue);
    }
    json clips = json::array({cue});
    if (!s.then.is_null()) {
        clips.push_back(s.then);
    }
    json keys = json::array();
    const auto key = [&](double t, const glm::vec3& at, float faces) {
        keys.push_back({{"time", t}, {"position", {at.x, at.y, at.z}}, {"rotation", {0.0, faces, 0.0}}, {"interp", "linear"}});
    };
    key(0.0, kStands, kFaces);
    if (s.walks) {
        key(1.8, kStands, kFaces);
        key(4.5, kGoes, kFacesThen); // still walking as it lets go
        key(9.0, kGoes, kFacesThen);
    }
    json actors = s.actors;
    actors.push_back({{"id", "A"}, {"node", "one"}, {"clips", clips}, {"keys", keys}});
    auto made = seq::Sequence::fromJson(json{{"duration", 8.0}, {"actors", actors}});
    INFO((made ? std::string{} : made.error().message));
    REQUIRE(made.has_value());
    return *made;
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    double fps;
    explicit Show(const Scene& s, double rate = 60.0) : fps(rate) {
        const auto set = engine.setCompositionJson(document(s));
        INFO((set ? std::string{} : set.error().message));
        REQUIRE(set.has_value());
        REQUIRE(engine.setSequence(piece(s)).has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
        engine.setSeekFrameRate(fps);
        engine.composition()->setContactRecording(true);
    }
    void draw(long long f, bool landing = false) {
        engine.update(FrameTime{static_cast<double>(f) / fps, f == 0 || landing ? 0.0 : 1.0 / fps, static_cast<std::uint64_t>(f)});
        next = f + 1;
    }
    void playTo(double seconds) {
        while (next <= std::llround(seconds * fps)) {
            draw(next);
        }
    }
    void seekTo(double seconds) {
        engine.seekSeconds(static_cast<double>(std::llround(seconds * fps)) / fps);
        draw(std::llround(seconds * fps), true);
    }
    [[nodiscard]] scene::Composition& comp() { return *engine.composition(); }
    [[nodiscard]] scene::Transform place(const std::string& node = "box") {
        const scene::CompositionNode* const n = comp().findNode(node);
        REQUIRE(n != nullptr);
        return comp().nodeWorldTransform(*n);
    }
    // Where the figure's joint is drawn, from the pose the rig was given.
    [[nodiscard]] glm::mat4 drawn(int joint, const std::string& node = "one") {
        const scene::CompositionNode* const n = comp().findNode(node);
        REQUIRE((n != nullptr && !n->rigs.empty()));
        const scene::SkinnedRig& rig = comp().scene().rigs[n->rigs.front()];
        std::vector<glm::mat4> model;
        scene::poseToModel(rig.skeleton, rig.pose, model);
        return comp().nodeWorldTransform(*n).matrix() * model[static_cast<std::size_t>(joint)];
    }
    [[nodiscard]] const scene::Composition::CarryReport& report(std::size_t i = 0) {
        REQUIRE(comp().carryReports().size() > i);
        return comp().carryReports()[i];
    }
    long long next = 0;
};

inline float apart(const glm::mat4& a, const glm::mat4& b) {
    float most = 0.0f;
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            most = std::max(most, std::abs(a[c][r] - b[c][r]));
        }
    }
    return most;
}

inline bool same(const scene::Transform& a, const scene::Transform& b) { return a.position == b.position && a.rotation == b.rotation && a.scale == b.scale; }

} // namespace avgen::testsupport::carrying
