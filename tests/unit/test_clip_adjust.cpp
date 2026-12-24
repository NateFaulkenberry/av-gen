// How far a scene may adjust a performed clip (ADR-3280): a clip cue's "fit", "height" and "final".
//
// Read off finished joints, through the engine, because the promise is about what reaches the screen. Each body has a
// twin: the same character on the same path with no pose layers, which is what the clip alone looks like. "final" is the
// twin's joints to the bit; "height" is the twin's with the legs moved up and down only; "fit" is what it always was.

#include "app/engine.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "scene/composition.hpp"
#include "scene/ground_query.hpp"
#include "seq/director.hpp"
#include "seq/sequence.hpp"
#include "support/log_capture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

json foot(const std::string& side, const std::string& lock) {
    json l = {{"name", side},
              {"kind", "foot"},
              {"drive", "ground"},
              {"keepSwing", 1.0},
              {"footAlign", 0.0},
              {"chain", {"mixamorig:" + side + "UpLeg", "mixamorig:" + side + "Leg", "mixamorig:" + side + "Foot"}}};
    if (!lock.empty()) {
        l["footLock"] = 1.0;
        l["footLockMode"] = lock;
    }
    return l;
}

json layers(const std::string& lock) {
    json out = json::array({foot("Left", lock), foot("Right", lock)});
    out.push_back({{"name", "stride left"}, {"kind", "stride"}, {"joint", "mixamorig:LeftFoot"}, {"origin", "mixamorig:Hips"},
                   {"weight", 1.0}});
    out.push_back({{"name", "lean"}, {"kind", "lean"}, {"joints", {"mixamorig:Spine"}},
                   {"degreesPerAccel", 4.0}, {"degreesPerTurn", 8.0}, {"weight", 1.0}});
    out.push_back({{"name", "sway"}, {"kind", "secondary"}, {"joints", {"mixamorig:Head"}},
                   {"degrees", 8.0}, {"period", 1.4}, {"weight", 1.0}});
    return out;
}

// Where each body starts and how it is held. The twins have no layers.
struct Body {
    const char* name;
    const char* lock; // nullptr: no layers at all
    float z;
};
const std::vector<Body> kBodies{{"planted", "", -6.0f}, {"plantedTwin", nullptr, -6.0f}, {"locked", "stance", 6.0f},
                                {"lockedTwin", nullptr, 6.0f}};

json setting() {
    json doc = {{"format", "avgen-scene"},
                {"version", 1},
                {"name", "clip adjust"},
                {"nodes",
                 {{{"name", "ground"},
                   {"kind", "terrain"},
                   {"terrain", {{"chunkSize", 32.0}, {"resolution", 16}, {"lodLevels", 1}, {"viewDistance", 200.0}}},
                   {"world",
                    {{"name", "clip adjust"},
                     {"seed", 7u},
                     {"size", {120.0, 120.0}},
                     {"baseHeight", 0.0},
                     {"erosion", 0.0},
                     {"seaLevel", -1000.0},
                     {"layers", {{{"frequency", 0.05}, {"amplitude", 3.0}}}},
                     {"features", json::array()}}}}}},
                {"entities", json::array()}};
    for (const Body& b : kBodies) {
        json anim = {{"state", "Idle"}, {"blend", 0.25}, {"cullDistance", 0.0}};
        if (b.lock != nullptr) {
            anim["contacts"] = {"mixamorig:LeftFoot", "mixamorig:RightFoot"};
            anim["layers"] = layers(b.lock);
        }
        doc["nodes"].push_back({{"name", b.name},
                                {"kind", "gltf"},
                                {"asset", (fs::path(AVGEN_SOURCE_DIR) / "assets/imported/alien.gltf").string()},
                                {"position", {-8.0, 0.0, b.z}},
                                {"rotation", {0.0, 90.0, 0.0}}, // as its performance begins: only the adjustment changes there
                                {"scale", {0.02, 0.02, 0.02}},
                                {"animation", anim}});
        doc["entities"].push_back({{"name", b.name},
                                   {"node", b.name},
                                   {"seed", 91u},
                                   {"clips", {{"idle", "Idle"}, {"walk", "Walk"}, {"run", "Run"}, {"turn", "Idle"}}},
                                   {"gait", {{"walkSpeed", 1.06}, {"runSpeed", 2.3}, {"matchRate", true}, {"blend", 0.25}}},
                                   {"behaviors", {{{"kind", "ground"}, {"slopeAlign", 0.6}}}}});
    }
    return doc;
}

constexpr double kFrom = 2.0;
constexpr double kTo = 5.0;

// A second of standing, three of walking under one cue, and the rest handed back. `adjust` empty: the field is left out.
json actors(const std::string& adjust, const std::vector<std::string>& bodies) {
    json out = json::array();
    for (const std::string& body : bodies) {
        float z = 0.0f;
        for (const Body& b : kBodies) {
            z = body == b.name ? b.z : z;
        }
        json cue = {{"time", kFrom}, {"clip", "Walk"}, {"speed", 1.0}, {"blend", 0.3}, {"playback", "loop"}};
        if (!adjust.empty()) {
            cue["adjust"] = adjust;
        }
        out.push_back({{"id", body},
                       {"node", body},
                       {"keys",
                        {{{"time", kFrom}, {"position", {-8.0, 0.0, z}}, {"rotation", {0.0, 90.0, 0.0}}, {"interp", "linear"}},
                         {{"time", kTo}, {"position", {-4.4, 0.0, z}}, {"rotation", {0.0, 90.0, 0.0}}, {"interp", "linear"}}}},
                       {"clips", json::array({cue})}});
    }
    return out;
}

std::unique_ptr<app::Engine> onStage(const json& doc, const json& actorsJson) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    const auto set = engine->setCompositionJson(doc);
    INFO((set ? std::string{} : set.error().message));
    REQUIRE(set.has_value());
    auto piece = seq::Sequence::fromJson(json{{"actors", actorsJson}});
    INFO((piece ? std::string{} : piece.error().message));
    REQUIRE(piece.has_value());
    REQUIRE(engine->setSequence(*piece).has_value());
    engine->setDetailLimits(scene::DetailLimits::offlineDefault());
    return engine;
}

std::vector<std::string> everyBody() {
    std::vector<std::string> out;
    for (const Body& b : kBodies) {
        out.emplace_back(b.name);
    }
    return out;
}

void draw(app::Engine& engine, long long frame, double fps, bool landing = false) {
    engine.update(FrameTime{static_cast<double>(frame) / fps, frame == 0 || landing ? 0.0 : 1.0 / fps,
                            static_cast<std::uint64_t>(frame)});
}

const scene::SkinnedRig& rigOf(app::Engine& engine, const std::string& node) {
    const auto* found = engine.composition()->findNode(node);
    REQUIRE(found != nullptr);
    REQUIRE_FALSE(found->rigs.empty());
    return engine.composition()->scene().rigs[found->rigs.front()];
}

// A joint in the character's own space, in metres of the drawn body.
glm::vec3 joint(app::Engine& engine, const std::string& node, const std::string& name) {
    const scene::SkinnedRig& rig = rigOf(engine, node);
    std::vector<glm::mat4> model;
    scene::poseToModel(rig.skeleton, rig.pose, model);
    for (std::size_t j = 0; j < rig.skeleton.joints.size(); ++j) {
        if (rig.skeleton.joints[j].name == name) {
            return glm::vec3(model[j][3]) * 0.02f;
        }
    }
    FAIL("no joint " << name);
    return {};
}

glm::mat4 worldOf(app::Engine& engine, const std::string& node) {
    return engine.composition()->nodeWorldTransform(*engine.composition()->findNode(node)).matrix();
}

const std::vector<std::string> kWatched{"mixamorig:LeftFoot", "mixamorig:RightFoot", "mixamorig:LeftLeg", "mixamorig:Head"};

// How far the body is from its twin, and the largest change of that between two frames: what the layers do, and how
// suddenly. On the screen, so a tilt of the whole body counts.
struct Difference {
    float most = 0.0f;
    float step = 0.0f;
};
Difference difference(const std::string& adjust, const std::string& body, double from, double to) {
    constexpr double kFps = 60.0;
    // The twin plays the performance as "final" whatever the body does: no layers, and nothing added to it.
    json who = actors(adjust, {body});
    who.push_back(actors("final", {body + "Twin"}).front());
    const auto engine = onStage(setting(), who);
    Difference out;
    std::vector<glm::vec3> before;
    for (long long f = 0; f <= std::llround(to * kFps); ++f) {
        draw(*engine, f, kFps);
        std::vector<glm::vec3> now;
        for (const std::string& name : kWatched) {
            now.push_back(joint(*engine, body, name) - joint(*engine, body + "Twin", name));
        }
        if (static_cast<double>(f) / kFps >= from && !before.empty()) {
            for (std::size_t i = 0; i < now.size(); ++i) {
                out.most = std::max(out.most, glm::length(now[i]));
                out.step = std::max(out.step, glm::length(now[i] - before[i]));
            }
        }
        before = now;
    }
    return out;
}

} // namespace

TEST_CASE("a clip cue's adjust: names, the file, and a value nobody knows", "[seq][animation][adr3280]") {
    for (const char* name : {"fit", "height", "final"}) {
        const auto piece = seq::Sequence::fromJson(json{{"actors", actors(name, {"planted"})}});
        REQUIRE(piece.has_value());
        CHECK(std::string(seq::poseAdjustName(piece->actors[0].clips[0].adjust)) == name);
        const json saved = piece->toJson()["actors"][0]["clips"][0];
        CHECK(saved.value("adjust", "fit") == name);
        CHECK(saved.contains("adjust") == (std::string(name) != "fit"));
    }
    // Not a scene that will not open: the default, and a warning in the log.
    json odd = actors("finale", {"planted"});
    const avgen::test::LogCapture log;
    auto piece = seq::Sequence::fromJson(json{{"actors", odd}});
    REQUIRE(piece.has_value());
    CHECK(piece->actors[0].clips[0].adjust == seq::PoseAdjust::Fit);
    CHECK(log.str().find("actor 'planted': clip cue at 2.00 s: adjust must be") != std::string::npos);
    // An edit is told, not corrected.
    const app::Engine engine(app::EngineMode::Offline);
    CHECK_FALSE(engine.checkProjectBlock("sequence", json{{"actors", odd}}).has_value());
    CHECK(engine.checkProjectBlock("sequence", json{{"actors", actors("final", {"planted"})}}).has_value());
    odd[0]["clips"][0]["adjust"] = 3;
    piece = seq::Sequence::fromJson(json{{"actors", odd}});
    REQUIRE(piece.has_value());
    CHECK(piece->actors[0].clips[0].adjust == seq::PoseAdjust::Fit);
}

TEST_CASE("a cue that says fit is a cue that says nothing, to the bit", "[seq][animation][seek][adr3280]") {
    constexpr double kFps = 60.0;
    const auto same = [&](const json& doc, const json& silent, const json& said, const std::vector<std::string>& bodies,
                          double until) {
        const auto a = onStage(doc, silent);
        const auto b = onStage(doc, said);
        const auto c = onStage(doc, said);
        draw(*c, 0, kFps);
        for (long long f = 0; f <= std::llround(until * kFps); ++f) {
            draw(*a, f, kFps);
            draw(*b, f, kFps);
            const bool land = f % 37 == 36;
            if (land) {
                c->seekSeconds(static_cast<double>(f) / kFps);
                draw(*c, f, kFps, true);
            }
            for (const std::string& body : bodies) {
                INFO(body << " at frame " << f);
                REQUIRE(rigOf(*a, body).palette == rigOf(*b, body).palette);
                REQUIRE(worldOf(*a, body) == worldOf(*b, body));
                if (land) {
                    REQUIRE(rigOf(*a, body).palette == rigOf(*c, body).palette);
                }
            }
        }
    };
    SECTION("feet, stride, lean and sway, on a rig the repository carries") {
        same(setting(), actors("", everyBody()), actors("fit", everyBody()), everyBody(), 6.0);
    }
    SECTION("the autonomy demo, whose characters have feet, stride and sway layers") {
        const fs::path file = fs::path(AVGEN_SOURCE_DIR) / "examples/labs/character/autonomy-demo.scene.json";
        if (!fs::exists(fs::path(AVGEN_SOURCE_DIR) / "assets/aliens/alien-scout.glb")) {
            SKIP("needs assets that are not in the repository");
        }
        json doc = json::parse(std::ifstream(file));
        std::vector<std::string> cast;
        json silent = json::array();
        json said = json::array();
        for (json& node : doc["nodes"]) {
            if (!node.contains("asset")) {
                continue;
            }
            node["asset"] = fs::weakly_canonical(file.parent_path() / node["asset"].get<std::string>()).string();
            if (!node.contains("animation") || !node["animation"].contains("layers")) {
                continue;
            }
            const std::string name = node["name"];
            node["animation"]["layers"].push_back(
                {{"name", "lean"}, {"kind", "lean"}, {"joints", {"spine_01.x"}}, {"weight", 1.0}});
            cast.push_back(name);
            const auto at = node["position"];
            const auto actor = [&](const char* adjust) {
                json cue = {{"time", 1.0}, {"clip", "Walk"}, {"speed", 1.0}};
                if (adjust != nullptr) {
                    cue["adjust"] = adjust;
                }
                return json{{"id", name}, {"node", name}, {"clips", json::array({cue})},
                            {"keys", {{{"time", 1.0}, {"position", at}, {"interp", "linear"}},
                                      {{"time", 3.0},
                                       {"position", {at[0].get<double>() + 3.0, at[1], at[2]}},
                                       {"interp", "linear"}}}}};
            };
            silent.push_back(actor(nullptr));
            said.push_back(actor("fit"));
        }
        REQUIRE(cast.size() >= 2);
        same(doc, silent, said, cast, 4.0);
    }
}

TEST_CASE("a final clip's joints reach the screen as they are", "[seq][animation][adr3280]") {
    constexpr double kFps = 60.0;
    const auto engine = onStage(setting(), actors("final", everyBody()));
    const auto fitted = onStage(setting(), actors("fit", everyBody()));
    float layersMoved = 0.0f;
    for (long long f = 0; f < std::llround(kTo * kFps); ++f) {
        draw(*engine, f, kFps);
        draw(*fitted, f, kFps);
        const double now = static_cast<double>(f) / kFps;
        if (now < kFrom + 0.3 + 1e-6) {
            continue; // coming in, over the cue's own cross-fade
        }
        for (const std::string body : {"planted", "locked"}) {
            INFO(body << " at " << now);
            const scene::SkinnedRig& rig = rigOf(*engine, body);
            REQUIRE(rig.palette == rigOf(*engine, body + "Twin").palette);
            // And the twin's are the file's: the clip sampled at the cue's own second, over the rest pose.
            scene::Pose clip;
            scene::setRestPose(rig.skeleton, clip);
            const auto index = static_cast<std::size_t>(rig.player.currentStateIndex());
            const scene::AnimationClip& walk = rig.clips[rig.player.states()[index].clip];
            scene::sampleClip(walk, rig.player.stateTime(rig.clips, now), clip);
            for (std::size_t j = 0; j < clip.local.size(); ++j) {
                REQUIRE(rig.pose.local[j].position == clip.local[j].position);
                REQUIRE(rig.pose.local[j].rotation == clip.local[j].rotation);
            }
            // The body is on its path, upright: no tilt to the ground is left.
            const glm::mat4 world = worldOf(*engine, body);
            CHECK(std::abs(world[1].x) < 1e-6f);
            CHECK(std::abs(world[1].z) < 1e-6f);
            const double along = (now - kFrom) / (kTo - kFrom);
            CHECK(std::abs(world[3].x - static_cast<float>(-8.0 + (3.6 * along))) < 1e-4f);
            layersMoved = std::max(layersMoved, glm::length(joint(*fitted, body, "mixamorig:Head") -
                                                            joint(*fitted, body + "Twin", "mixamorig:Head")));
        }
    }
    CHECK(layersMoved > 0.01f); // the layers were there to be turned off
}

TEST_CASE("height lets the ground set how high the feet are and nothing else", "[seq][animation][adr3280]") {
    constexpr double kFps = 60.0;
    const auto engine = onStage(setting(), actors("height", everyBody()));
    float lifted = 0.0f;
    float sideways = 0.0f;
    for (long long f = 0; f < std::llround(kTo * kFps); ++f) {
        draw(*engine, f, kFps);
        if (static_cast<double>(f) / kFps < kFrom + 0.3) {
            continue;
        }
        const scene::SkinnedRig& rig = rigOf(*engine, "planted");
        const scene::SkinnedRig& twin = rigOf(*engine, "plantedTwin");
        for (std::size_t j = 0; j < rig.skeleton.joints.size(); ++j) {
            const std::string& name = rig.skeleton.joints[j].name;
            if (name.find("Leg") == std::string::npos && name.find("Foot") == std::string::npos) {
                INFO(name << " at frame " << f);
                REQUIRE(rig.pose.local[j].rotation == twin.pose.local[j].rotation); // no lean, sway or stride
                REQUIRE(rig.pose.local[j].position == twin.pose.local[j].position);
            }
        }
        for (const char* name : {"mixamorig:LeftFoot", "mixamorig:RightFoot"}) {
            const glm::vec3 d = joint(*engine, "planted", name) - joint(*engine, "plantedTwin", name);
            lifted = std::max(lifted, std::abs(d.y));
            sideways = std::max(sideways, glm::length(glm::vec2(d.x, d.z)));
        }
        // A foot that only holds, and never takes the ground's height, has nothing left to do.
        REQUIRE(rigOf(*engine, "locked").palette == rigOf(*engine, "lockedTwin").palette);
    }
    CHECK(lifted > 0.01f); // this ground, under this walk
    INFO("a foot moved " << sideways * 1000.0f << " mm sideways and " << lifted * 1000.0f << " mm up or down");
    CHECK(sideways < 0.003f + (0.12f * lifted)); // the end of a leg's reach pulls a foot in a little
}

TEST_CASE("a performance that limits adjustment comes in and goes out without a jump", "[seq][animation][adr3280]") {
    for (const std::string body : {"planted", "locked"}) {
        for (const std::string adjust : {"height", "final"}) {
            for (const auto& [from, to] : {std::pair{kFrom - 0.2, kFrom + 0.6}, std::pair{kTo - 0.2, kTo + 0.6}}) {
                const Difference d = difference(adjust, body, from, to);
                INFO(body << ", " << adjust << ", " << from << " s to " << to << " s: at most " << d.most * 1000.0f
                          << " mm from the clip, " << d.step * 1000.0f << " mm in one frame");
                CHECK(d.most > 0.002f);
                CHECK(d.step < 0.012f + (0.13f * d.most)); // 0.1 is the steepest part of a fade of a quarter second
            }
        }
    }
}

TEST_CASE("an adjusted performance is the same played, sought and rendered from part-way",
          "[seq][animation][seek][determinism][adr3280]") {
    for (const double fps : {60.0, 30.0, 24.0}) {
        for (const std::string adjust : {"height", "final"}) {
            const auto play = onStage(setting(), actors(adjust, everyBody()));
            const auto seek = onStage(setting(), actors(adjust, everyBody()));
            const auto range = onStage(setting(), actors(adjust, everyBody()));
            const long long start = std::llround((kFrom + 0.1) * fps); // inside the fade
            draw(*seek, 0, fps);
            range->seekSeconds(static_cast<double>(start) / fps);
            int landed = 0;
            // To the bit where a replay steps as the play does, 60 a second. A play at 30 or 24 integrates a body in longer
            // steps than a replay, which moves a joint by hundredths of a millimetre while the performance has the body. Once it
            // is handed back, its gait after a seek is up to 30 mm from its gait in a play at those rates; so it is with "fit", with no
            // cue changed at all, and it is not judged here.
            const auto near = [&](app::Engine& a, app::Engine& b, const std::string& body) {
                if (fps == 60.0) {
                    CHECK(rigOf(a, body).palette == rigOf(b, body).palette);
                    CHECK(worldOf(a, body) == worldOf(b, body));
                    return;
                }
                for (const std::string& name : kWatched) {
                    const auto on = [&](app::Engine& e) {
                        return glm::vec3(worldOf(e, body) * glm::vec4(joint(e, body, name) / 0.02f, 1.0f));
                    };
                    CHECK(glm::length(on(a) - on(b)) < 0.00005f);
                }
            };
            for (long long f = 0; f <= std::llround(6.0 * fps); ++f) {
                draw(*play, f, fps);
                const double now = static_cast<double>(f) / fps;
                const bool land = std::abs(now - 2.1) < 0.05 || std::abs(now - 4.0) < 0.02 || std::abs(now - 5.1) < 0.05;
                if (land) {
                    seek->seekSeconds(now);
                    draw(*seek, f, fps, true);
                    ++landed;
                }
                if (f >= start) {
                    draw(*range, f, fps, f == start);
                }
                for (const std::string body : {"planted", "locked"}) {
                    INFO(body << ", " << adjust << " at " << now << " s, " << fps << " a second");
                    if (land && (fps == 60.0 || now < kTo)) {
                        near(*play, *seek, body);
                    }
                    if (f >= start) {
                        near(*play, *range, body);
                    }
                }
            }
            CHECK(landed >= 5);
        }
    }
}

TEST_CASE("a changed adjust is a different replay", "[seq][animation][seek][adr3280]") {
    constexpr double kFps = 60.0;
    const long long at = std::llround(3.4 * kFps);
    const auto changed = onStage(setting(), actors("fit", everyBody()));
    for (long long f = 0; f <= at; ++f) {
        draw(*changed, f, kFps);
    }
    changed->seekSeconds(3.0); // checkpoints of the performance as it was
    const auto piece = seq::Sequence::fromJson(json{{"actors", actors("final", everyBody())}});
    REQUIRE(changed->setSequence(*piece).has_value());
    changed->seekSeconds(static_cast<double>(at) / kFps);
    draw(*changed, at, kFps, true);
    CHECK(rigOf(*changed, "locked").palette == rigOf(*changed, "lockedTwin").palette);
    // And taken off again, the layers are all back.
    changed->clearSequence();
    changed->seekSeconds(1.0);
    draw(*changed, std::llround(kFps), kFps, true);
    CHECK(rigOf(*changed, "planted").layers.fit() == scene::PoseFit{});
}

TEST_CASE("what a cue leaves of each adjustment is a function of the second", "[seq][animation][adr3280]") {
    seq::Actor actor;
    actor.id = "someone";
    actor.clips = {seq::ClipCue{.timeSeconds = 1.0, .clip = "A", .blendSeconds = 0.4f, .adjust = seq::PoseAdjust::Final},
                   seq::ClipCue{.timeSeconds = 1.2, .clip = "B", .blendSeconds = 0.4f, .adjust = seq::PoseAdjust::Height},
                   seq::ClipCue{.timeSeconds = 3.0, .clip = "C", .blendSeconds = 0.0f}};
    SECTION("on a node no performance drives") {
        const auto at = [&](double t) { return seq::poseFitAt(actor, {}, t, {}, nullptr); };
        CHECK(at(0.99) == scene::PoseFit{});
        CHECK(std::abs(at(1.2).ground - 0.5f) < 1e-5f); // caught half-way down, and up again from there
        CHECK(std::abs(at(1.2001).ground - 0.5f) < 1e-3f);
        CHECK(at(1.7) == scene::PoseFit{.ground = 1.0f, .groundLock = 0.0f, .feet = 1.0f, .rest = 0.0f});
        CHECK(at(3.0) == scene::PoseFit{}); // a cut
    }
    SECTION("in a performance, on the ground and off it") {
        actor.airborne = {{2.0, 2.4}};
        const seq::FitSpan span{.from = 1.0, .to = 4.0, .handBlend = 0.2f};
        const auto at = [&](double t) { return seq::poseFitAt(actor, {}, t, {}, &span); };
        CHECK(at(1.8).ground == 1.0f);
        CHECK(at(2.2).ground == 0.0f);
        CHECK(at(2.6).ground == 1.0f);
        CHECK(at(3.5) == scene::PoseFit{.ground = 0.0f, .groundLock = 0.0f}); // "fit": as it always was, no ground
        CHECK(at(4.0) == scene::PoseFit{});
    }
}
