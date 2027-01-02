// A character's JOINTS are the same after a play, after a seek and in a render that starts part-way
// (ADR-3230). The parity tests before this one compared bodies, and bodies agreed to the last bit while
// every walker's legs were somewhere else in the stride: the clip player remembers WHEN each clip was
// asked for, a seek replayed the bodies and not the asking, and so a scrub, or a render that starts at
// ten seconds, drew different feet from the film.
//
// Five walkers, one per kind of memory a pose has:
//   plain    -- the clip player alone: which clip, since when, at what rate, what it is fading from
//   planted  -- feet put on the ground, which reads the pose of the frame before
//   locked   -- feet held where they landed, which is remembered for a whole stance
//   halfRate -- posed at 30 Hz, so on every other frame its pose belongs to the frame before
//   provided -- posed by its motion provider, whose memory advances every step
//
// All of it from assets the repository tracks, so it runs everywhere. Exact equality, no tolerance.

#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "signals/signal_bus.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

nlohmann::json foot(const char* name, const char* side, bool stance) {
    const std::string s = side;
    nlohmann::json l = {{"name", name},
                        {"kind", "foot"},
                        {"drive", "ground"},
                        {"chain", {"mixamorig:" + s + "UpLeg", "mixamorig:" + s + "Leg", "mixamorig:" + s + "Foot"}}};
    if (stance) {
        l["footLock"] = 1.0;
        l["footLockMode"] = "stance";
        l["footAlign"] = 0.0;
    }
    return l;
}

nlohmann::json document() {
    nlohmann::json doc = {
        {"format", "avgen-scene"},
        {"version", 1},
        {"name", "rig seek"},
        {"nodes",
         {{{"name", "ground"},
           {"kind", "terrain"},
           {"terrain", {{"chunkSize", 32.0}, {"resolution", 16}, {"lodLevels", 1}, {"viewDistance", 200.0}}},
           {"world",
            {{"name", "rig seek"},
             {"seed", 7u},
             {"size", {120.0, 120.0}},
             {"baseHeight", 0.0},
             {"erosion", 0.0},
             {"seaLevel", -1000.0},
             {"layers", {{{"frequency", 0.05}, {"amplitude", 1.5}}}},
             {"features", nlohmann::json::array()}}}}}},
        {"entities", nlohmann::json::array()}};
    int i = 0;
    for (const char* name : {"plain", "planted", "locked", "halfRate", "provided"}) {
        const std::string n = name;
        nlohmann::json anim = {{"state", "Idle"}, {"blend", 0.25}, {"cullDistance", 0.0}};
        if (n == "planted" || n == "locked") {
            anim["contacts"] = {"mixamorig:LeftFoot", "mixamorig:RightFoot"};
            anim["layers"] = {foot("left", "Left", n == "locked"), foot("right", "Right", n == "locked")};
        }
        if (n == "halfRate") {
            anim["updateHz"] = 30.0;
        }
        doc["nodes"].push_back({{"name", n},
                                {"kind", "gltf"},
                                {"asset", "../../../../assets/imported/alien.gltf"},
                                {"position", {-12.0 + 6.0 * i, 0.0, 0.0}},
                                {"scale", {0.02, 0.02, 0.02}},
                                {"animation", anim}});
        doc["entities"].push_back(
            {{"name", n},
             {"node", n},
             {"seed", static_cast<unsigned>(91 + i)},
             {"clips", {{"idle", "Idle"}, {"walk", "Walk"}, {"run", "Run"}, {"turn", "Idle"}}},
             {"gait",
              {{"walkSpeed", 1.06}, {"runSpeed", 2.3}, {"accel", 2.0}, {"decel", 3.0}, {"matchRate", true},
               {"rateMin", 0.5}, {"rateMax", 1.6}, {"blend", 0.25}}},
             {"behaviors",
              {{{"kind", "wander"}, {"speed", 1.2}, {"minRange", 2.0}, {"maxRange", 6.0}, {"pauseMin", 0.5}, {"pauseMax", 1.0},
                {"homeRadius", 12.0}, {"maxSlope", 45.0}},
               {{"kind", "ground"}, {"slopeAlign", 0.3}, {"bodyRadius", 0.4}}}}});
        if (n == "provided") {
            doc["entities"].back()["proceduralMotion"] = true;
        }
        ++i;
    }
    return doc;
}

struct Stage {
    params::ParameterSet params;
    params::Modulator modulator;
    signals::SignalBus bus;
    std::unique_ptr<scene::Composition> comp;
    double fps;
    long long frame = 0;

    explicit Stage(double rate) : fps(rate) {
        assets::AssetRegistry registry{fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd"};
        auto loaded = scene::Composition::fromJson(document(), registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(640, 360);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
    }
    void tick(bool landing = false) {
        FrameTime time;
        time.renderTime = static_cast<double>(frame) / fps;
        time.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / fps;
        time.frameIndex = static_cast<std::uint64_t>(frame);
        params.resetFinals();
        comp->updateBehaviour(time, bus);
        comp->update(time);
        ++frame;
    }
    void playThrough(long long last) {
        while (frame <= last) {
            tick();
        }
    }
    // What `Engine::seekSeconds` does here, and the frame it lands on: no time passes on it, the replay having
    // already arrived.
    void seekTo(long long target) {
        comp->seekWithDirector(static_cast<double>(target) / fps, params, entity::SeekBudget{.rate = fps}, 1.0 / fps);
        for (scene::SkinnedRig& rig : comp->scene().rigs) {
            rig.reseedAfterDiscontinuity();
        }
        frame = target;
        tick(true);
    }
    [[nodiscard]] const scene::SkinnedRig& rig(const std::string& node) const {
        return comp->scene().rigs[comp->findNode(node)->rigs.front()];
    }
};

const std::vector<std::string> kCast{"plain", "planted", "locked", "halfRate", "provided"};

float worstJoint(const scene::SkinnedRig& a, const scene::SkinnedRig& b) {
    std::vector<glm::mat4> ma;
    std::vector<glm::mat4> mb;
    scene::poseToModel(a.skeleton, a.pose, ma);
    scene::poseToModel(b.skeleton, b.pose, mb);
    float worst = ma.size() == mb.size() ? 0.0f : 1e9f;
    for (std::size_t j = 0; j < std::min(ma.size(), mb.size()); ++j) {
        worst = std::max(worst, glm::length(glm::vec3(ma[j][3]) - glm::vec3(mb[j][3])) * 0.02f);
    }
    return worst;
}

void requireSame(const Stage& play, const Stage& seek, const std::string& how) {
    for (const std::string& name : kCast) {
        const scene::SkinnedRig& a = play.rig(name);
        const scene::SkinnedRig& b = seek.rig(name);
        const double now = static_cast<double>(play.frame - 1) / play.fps;
        INFO(how << ", " << name << " at " << now << " s: worst joint " << worstJoint(a, b) << " m; play "
                 << a.player.currentState() << " at " << a.player.stateTime(a.clips, now) << " (fading '"
                 << a.player.fadingState() << "' " << a.player.blendWeight(now) << "), seek "
                 << b.player.currentState() << " at " << b.player.stateTime(b.clips, now) << " (fading '"
                 << b.player.fadingState() << "' " << b.player.blendWeight(now) << ")");
        CHECK(a.palette == b.palette);
    }
}

} // namespace

TEST_CASE("joints after a seek are the joints after a play", "[scene][animation][seek][determinism][adr3230]") {
    for (const double fps : {60.0, 24.0}) {
        // Every second, and frames between them that are not whole seconds or multiples of the 30 Hz grid.
        std::vector<long long> targets;
        for (int s = 1; s <= 12; ++s) {
            targets.push_back(std::llround(s * fps));
            targets.push_back(std::llround(s * fps) + 7);
        }
        Stage play(fps);
        Stage seek(fps);
        seek.playThrough(5); // a playhead that has been somewhere, as an editor's has
        std::set<std::string> clips;
        bool faded = false;
        for (const long long target : targets) {
            play.playThrough(target);
            for (const std::string& name : kCast) {
                clips.emplace(play.rig(name).player.currentState());
                faded = faded || play.rig(name).player.blending(static_cast<double>(target) / fps);
            }
            seek.seekTo(target);
            requireSame(play, seek, "forward");
        }
        // The subject: a cast that really changed clips, and a target that fell inside a cross-fade.
        CHECK(clips.size() >= 2);
        CHECK(faded);
        // And backwards, onto checkpoints the way here recorded.
        Stage again(fps);
        again.playThrough(targets[9]);
        seek.seekTo(targets[9]);
        requireSame(again, seek, "backward");
    }
}

TEST_CASE("a render that starts part-way draws the full render's joints on every frame",
          "[scene][animation][seek][determinism][adr3230]") {
    constexpr double kFps = 30.0;
    constexpr long long kStart = 137;
    Stage full(kFps);
    Stage range(kFps);
    full.playThrough(kStart);
    range.seekTo(kStart);
    requireSame(full, range, "first frame");
    for (int i = 0; i < 90; ++i) {
        full.tick();
        range.tick();
        requireSame(full, range, "range frame");
    }
}

TEST_CASE("a scripted clip has the play's phase and cross-fade after a seek",
          "[scene][animation][seek][determinism][adr3230]") {
    // Through the engine, where a sequence's clip cues come after the behaviours. `plain` runs for a second and
    // a half in the middle of its walk; the targets are inside the cue's fade, in the middle of it, just past it
    // and long past it.
    constexpr double kFps = 60.0;
    const auto stage = [](float runSpeed = 1.2f) {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        nlohmann::json doc = document();
        for (nlohmann::json& node : doc["nodes"]) {
            if (node.contains("asset")) {
                node["asset"] = (fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf").string();
            }
        }
        const auto set = engine->setCompositionJson(doc);
        INFO((set ? std::string{} : set.error().message));
        REQUIRE(set.has_value());
        seq::Sequence piece;
        seq::Actor actor;
        actor.id = "plain";
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 2.0, .clip = "Run", .speed = runSpeed, .blendSeconds = 0.4f});
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 3.5, .clip = "Idle", .blendSeconds = 0.3f});
        piece.actors.push_back(actor);
        REQUIRE(engine->setSequence(piece).has_value());
        // As a render has it: every rig posed at its own rate, however far away the camera is.
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        return engine;
    };
    const auto draw = [](app::Engine& engine, long long frame, bool landing = false) {
        engine.update(FrameTime{static_cast<double>(frame) / kFps, frame == 0 || landing ? 0.0 : 1.0 / kFps,
                                static_cast<std::uint64_t>(frame)});
    };
    const auto rigOf = [](app::Engine& engine, const std::string& node) -> const scene::SkinnedRig& {
        return engine.composition()->scene().rigs[engine.composition()->findNode(node)->rigs.front()];
    };
    const auto play = stage();
    const auto seek = stage();
    draw(*seek, 0);
    long long played = 0;
    bool ran = false;
    for (const long long target : {126LL, 170LL, 218LL, 300LL}) {
        for (; played <= target; ++played) {
            draw(*play, played);
        }
        seek->seekSeconds(static_cast<double>(target) / kFps);
        draw(*seek, target, true);
        for (const std::string& name : kCast) {
            const scene::SkinnedRig& a = rigOf(*play, name);
            const scene::SkinnedRig& b = rigOf(*seek, name);
            INFO(name << " at frame " << target << ": worst joint " << worstJoint(a, b) << " m, play "
                      << a.player.currentState() << ", seek " << b.player.currentState());
            ran = ran || a.player.currentState() == "Run";
            CHECK(a.palette == b.palette);
        }
    }
    CHECK(ran);

    // And a cue edited after a seek has left checkpoints under the old one: the next seek is the edited piece's.
    seq::Sequence edited = seek->sequence();
    edited.actors.front().clips.front().speed = 0.7f;
    REQUIRE(seek->setSequence(edited).has_value());
    seek->seekSeconds(170.0 / kFps);
    draw(*seek, 170, true);
    const auto fresh = stage(0.7f);
    for (long long f = 0; f <= 170; ++f) {
        draw(*fresh, f);
    }
    CHECK(rigOf(*fresh, "plain").player.currentState() == "Run");
    CHECK(rigOf(*fresh, "plain").palette == rigOf(*seek, "plain").palette);
}

TEST_CASE("a pause in the middle of a walk does not change the walk", "[scene][animation][determinism][adr3230]") {
    // A paused playhead still draws, and every one of those frames steps the cast by no time at all.
    constexpr double kFps = 60.0;
    Stage through(kFps);
    Stage paused(kFps);
    bool turning = false;
    // Every seventh frame for six seconds, so that some of them fall in a body's setting off, turning and stopping.
    for (long long at = 7; at <= 360; at += 7) {
        through.playThrough(at);
        paused.playThrough(at);
        for (int i = 0; i < 3; ++i) {
            --paused.frame; // the same second again
            paused.tick(true);
        }
        requireSame(through, paused, "in the pause");
        for (const std::string& name : kCast) {
            // And what the pose layers read: a body in the middle of a turn is still turning.
            const entity::LocomotionState& moving = through.comp->entityWorld().find(name)->locomotion();
            const entity::LocomotionState& held = paused.comp->entityWorld().find(name)->locomotion();
            INFO(name << " paused at frame " << at);
            turning = turning || moving.turnRate != 0.0f;
            CHECK(held.speed == moving.speed);
            CHECK(held.turnRate == moving.turnRate);
            CHECK(held.playbackRate == moving.playbackRate);
        }
        through.tick();
        paused.tick();
        requireSame(through, paused, "after the pause");
    }
    CHECK(turning);
}
