// A footprint has the outline of the sole that left it (ADR-3252). The drawn mesh is the judge: its foot, posed and seen
// from above, against the mark, whoever it is and however the ground lies.

#include "assets/asset_registry.hpp"
#include "contact/feet.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/animation.hpp"
#include "scene/composition.hpp"
#include "signals/signal_bus.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
using test::contacts::imported;
namespace fs = std::filesystem;

namespace {

bool hangsOn(const scene::Skeleton& s, int joint, int top) {
    for (; joint >= 0; joint = s.joints[static_cast<std::size_t>(joint)].parent) {
        if (joint == top) {
            return true;
        }
    }
    return false;
}

struct Worst {
    int judged = 0, spinning = 0;
    std::vector<float> each; // of every print, the further of its ends and its sides
    float length = 0.0f, width = 0.0f; // of the last sole, metres
    float ends = 0.0f, sides = 0.0f;   // the furthest an end or a side of a print was from the sole's, of its length
    float middle = 0.0f;               // the same between their middles
    float slope = 0.0f, turning = 0.0f; // the steepest ground and the fastest turn there was a print in, degrees and degrees a second
};

struct Walk {
    params::ParameterSet params;
    params::Modulator modulator;
    signals::SignalBus bus;
    std::unique_ptr<assets::AssetRegistry> registry = std::make_unique<assets::AssetRegistry>(test::contacts::scratch());
    std::unique_ptr<scene::Composition> comp;
    std::vector<std::string> names;
    long long frame = 0;
    double rate = 60.0;

    Walk(json doc, std::vector<std::string> who) : names(std::move(who)) {
        doc["contacts"] = {{"rules", {{{"name", "prints"}, {"when", {{"kind", "foot"}}}, {"do", {{{"mark", {{"depth", 0.03}}}}}}}}}};
        auto loaded = scene::Composition::fromJson(doc, *registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(640, 360);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
        comp->setContactRecording(true); // where nobody moves nothing is recorded unasked
    }
    void tick(bool landing = false) {
        FrameTime time;
        time.renderTime = static_cast<double>(frame) / rate;
        time.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / rate;
        time.frameIndex = static_cast<std::uint64_t>(frame);
        params.resetFinals();
        comp->updateBehaviour(time, bus);
        comp->update(time);
        ++frame;
    }
    // Every foot vertex of `name` as drawn now, foot by foot.
    [[nodiscard]] std::vector<std::vector<glm::vec3>> feet(const std::string& name) const {
        const scene::CompositionNode* node = comp->findNode(name);
        const scene::Scene& s = comp->scene();
        const scene::SkinnedRig& rig = s.rigs[node->rigs.front()];
        const glm::mat4 world = comp->nodeWorldTransform(*node).matrix();
        std::vector<glm::mat4> model;
        scene::poseToModel(rig.skeleton, rig.pose, model);
        std::vector<std::vector<glm::vec3>> out;
        for (const std::string& foot : contact::footJoints(rig.skeleton)) {
            const int top = rig.skeleton.find(foot);
            const float ankle = (world * model[static_cast<std::size_t>(top)][3]).y;
            std::vector<glm::vec3>& points = out.emplace_back();
            for (const scene::Entity& e : s.entities) {
                if (e.rig != node->rigs.front() || !s.meshes[e.mesh].skinned()) {
                    continue;
                }
                const scene::MeshData& mesh = s.meshes[e.mesh];
                for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
                    float held = 0.0f;
                    glm::vec4 at(0.0f);
                    for (int k = 0; k < 4; ++k) {
                        const std::size_t p = mesh.skin[v].joints[k];
                        const float w = mesh.skin[v].weights[k];
                        const std::uint32_t joint = rig.skeleton.palette[p];
                        held += hangsOn(rig.skeleton, static_cast<int>(joint), top) ? w : 0.0f;
                        at += w * (model[joint] * rig.skeleton.inverseBind[p] * glm::vec4(mesh.vertices[v].position, 1.0f));
                    }
                    const glm::vec3 there(world * at);
                    if (held > 0.5f && there.y < ankle) {
                        points.push_back(there);
                    }
                }
            }
        }
        return out;
    }
    // Every print left by `last`, against the foot that stands in it `settled` frames after it was left.
    // One that spins on the spot takes its feet round with it, and no print can follow: `fastest`, degrees a second, leaves those out.
    Worst judge(long long last, int settled, float fastest = 1e9f) {
        struct Waiting {
            glm::vec3 at;
            long long due;
        };
        std::vector<Waiting> waiting;
        std::vector<glm::vec3> known;
        std::map<std::string, float> yaw;
        Worst worst;
        while (frame <= last) {
            std::map<std::string, float> turned;
            for (const std::string& n : names) {
                const glm::vec3 to(comp->nodeWorldTransform(*comp->findNode(n)).matrix()[2]);
                const float now = std::atan2(to.x, to.z);
                turned[n] = std::abs(std::remainder(now - yaw[n], 6.2831853f)) * 60.0f * 57.29578f;
                yaw[n] = now;
            }
            tick();
            const std::vector<scene::ContactMark>& marks = comp->scene().answers.marks;
            for (const scene::ContactMark& m : marks) {
                if (std::none_of(known.begin(), known.end(), [&](const glm::vec3& k) { return k == m.at; })) {
                    known.push_back(m.at);
                    waiting.push_back({m.at, frame + settled});
                }
            }
            for (const Waiting& w : waiting) {
                const auto m = std::find_if(marks.begin(), marks.end(), [&](const scene::ContactMark& k) { return k.at == w.at; });
                if (w.due != frame || m == marks.end()) {
                    continue;
                }
                float nearest = std::numeric_limits<float>::max();
                Worst here;
                for (const std::string& n : names) {
                    const glm::vec3 stands = comp->nodeWorldTransform(*comp->findNode(n)).position;
                    if (glm::length(glm::vec2(stands.x - w.at.x, stands.z - w.at.z)) > 1.2f) {
                        continue;
                    }
                    for (const std::vector<glm::vec3>& foot : feet(n)) {
                        glm::vec2 lo(1e9f), hi(-1e9f);
                        const glm::vec2 side(-m->along.y, m->along.x);
                        for (const glm::vec3& p : foot) {
                            const glm::vec2 off(p.x - w.at.x, p.z - w.at.z);
                            const glm::vec2 q(glm::dot(off, m->along), glm::dot(off, side));
                            lo = glm::min(lo, q);
                            hi = glm::max(hi, q);
                        }
                        const glm::vec2 size = hi - lo;
                        const float far = glm::length(0.5f * (lo + hi));
                        if (foot.empty() || far >= nearest) {
                            continue;
                        }
                        nearest = far;
                        here.length = size.x;
                        here.width = size.y;
                        here.ends = std::max(std::abs(lo.x + 0.5f * m->length), std::abs(hi.x - 0.5f * m->length)) / size.x;
                        here.sides = std::max(std::abs(lo.y + 0.5f * m->width), std::abs(hi.y - 0.5f * m->width)) / size.x;
                        here.middle = far / size.x;
                        here.turning = turned[n];
                    }
                }
                if (nearest > 0.5f) { // nobody is standing in it
                    here = {};
                    here.ends = here.sides = here.middle = 1.0f;
                }
                if (here.turning > fastest) {
                    ++worst.spinning;
                    continue;
                }
                ++worst.judged;
                worst.each.push_back(std::max(here.ends, here.sides));
                worst.length = here.length;
                worst.width = here.width;
                worst.ends = std::max(worst.ends, here.ends);
                worst.sides = std::max(worst.sides, here.sides);
                worst.middle = std::max(worst.middle, here.middle);
                worst.turning = std::max(worst.turning, here.turning);
                worst.slope = std::max(worst.slope, std::acos(std::clamp(m->normal.y, 0.0f, 1.0f)) * 57.29578f);
            }
        }
        std::sort(worst.each.begin(), worst.each.end());
        return worst;
    }
};

std::string said(const char* who, const Worst& w) {
    const auto percent = [](float v) { return std::to_string(100.0f * v).substr(0, 5) + "%"; };
    return std::string(who) + ": " + std::to_string(w.judged) + " prints (and " + std::to_string(w.spinning) + " of a spinning one) of a sole " + std::to_string(w.length) + " by " + std::to_string(w.width) +
           " m, middle off by " + percent(w.middle) + ", ends " + percent(w.ends) + ", sides " + percent(w.sides) + ", ground to " +
           std::to_string(w.slope) + " degrees, turning to " + std::to_string(w.turning) + " a second";
}

void matches(const char* who, const Worst& w, int least) {
    WARN(said(who, w));
    CHECK(w.judged >= least);
    CHECK(w.ends < 0.05f);
    CHECK(w.sides < 0.05f);
}

json alone(const std::string& asset, float scale, const char* state) {
    json doc = test::contacts::clearing();
    json still = doc["entities"][0];
    still["clips"] = {{"idle", state}};
    still["behaviors"] = {{{"kind", "motionScript"}, {"segments", {{{"seconds", 1.0}}}}}};
    doc["entities"] = json::array({still});
    std::erase_if(doc["nodes"].get_ref<json::array_t&>(), [](const json& n) { return n["name"] == "birch" || n["name"] == "cedar"; });
    for (json& n : doc["nodes"]) {
        if (n["name"] == "ash") {
            n["asset"] = asset;
            n["scale"] = {scale, scale, scale};
            n["animation"]["state"] = state;
        }
    }
    return doc;
}

} // namespace

// Three of different sizes who set out from a stand and walk as fast as their clip does: straight on, and round to either side.
static json steady(bool hills) {
    json doc = test::contacts::clearing(hills);
    if (hills) {
        for (json& n : doc["nodes"]) {
            if (n["name"] == "land") {
                n["world"]["layers"][0]["amplitude"] = 7.0;
            }
        }
    }
    const std::map<std::string, float> size{{"ash", 1.0f}, {"birch", 1.5f}, {"cedar", 0.7f}};
    for (json& n : doc["nodes"]) {
        if (const auto it = size.find(n["name"].get<std::string>()); it != size.end()) {
            const float s = 0.02f * it->second;
            n["scale"] = {s, s, s};
        }
    }
    for (json& e : doc["entities"]) {
        const std::string name = e["name"];
        const float speed = 1.1f * size.at(name);
        const float turn = name == "ash" ? 0.5f : name == "birch" ? -0.4f : 0.0f;
        e["proceduralMotion"] = false;
        e["gait"]["walkSpeed"] = 1.06f * size.at(name);
        e["behaviors"] = {{{"kind", "motionScript"},
                           {"segments", {{{"seconds", 1.0}}, {{"seconds", 4.0}, {"speed", speed}}, {{"seconds", 20.0}, {"speed", speed}, {"turn", turn}}}}}};
        if (hills) {
            e["behaviors"].push_back({{"kind", "ground"}, {"slopeAlign", 0.3}, {"bodyRadius", 0.4}});
        }
    }
    return doc;
}

TEST_CASE("a footprint has the outline of the sole that left it, walking and turning", "[contact][adr3252]") {
    Walk walk(steady(false), {"ash", "birch", "cedar"});
    const Worst w = walk.judge(60 * 14, 1);
    matches("walkers", w, 40);
    CHECK(w.turning > 20.0f);
}

TEST_CASE("a footprint has the outline of the sole that left it on a slope", "[contact][adr3252]") {
    Walk walk(steady(true), {"ash", "birch", "cedar"});
    const Worst w = walk.judge(60 * 14, 1);
    matches("on a slope", w, 40);
    CHECK(w.slope > 8.0f);
}

TEST_CASE("a footprint has the outline of the sole that left it, whoever's it is", "[contact][adr3252]") {
    const auto standing = [](const char* who, const std::string& asset, const char* state) {
        if (!fs::is_regular_file(asset)) {
            WARN(who << " is not here");
            return;
        }
        Walk walk(alone(asset, 1.0f, state), {"ash"});
        const Worst w = walk.judge(40, 0);
        matches(who, w, 2);
    };
    standing("big feet", imported("strange-attractor/hero/sasquatch/sasquatch-a-v1.glb"), "idle");
    standing("boots, turned out", imported("aliens/alien-scout.glb"), "Idle");
}

TEST_CASE("a footprint of one of a crowd has the outline of its sole", "[contact][crowd][adr3252]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd" / "e03-bottleneck.scene.json";
    json doc = json::parse(std::ifstream(lab));
    std::vector<std::string> names;
    for (json& n : doc["nodes"]) {
        if (n.contains("asset")) {
            n["asset"] = (lab.parent_path() / n.at("asset").get<std::string>()).lexically_normal().string();
        }
        if (n.contains("animation")) {
            names.push_back(n["name"]);
        }
    }
    Walk walk(doc, names);
    // Theirs is laid as they touch, and they lie flat a few frames later.
    const Worst w = walk.judge(240, 3, 90.0f);
    const auto part = [&](float of) { return w.each[static_cast<std::size_t>(of * static_cast<float>(w.each.size() - 1))]; };
    WARN(said("a crowd", w) << "; half within " << part(0.5f) << ", nineteen in twenty within " << part(0.95f));
    CHECK(w.judged > 100);
    CHECK(part(0.95f) < 0.05f); // one that swerves or slows as it steps is not where it was going
    CHECK(w.each.back() < 0.12f);
}

TEST_CASE("setting out and stopping leave no print where no foot is, however a frame is reached", "[contact][seek][determinism][adr3252]") {
    json doc = steady(false);
    for (json& e : doc["entities"]) {
        e["behaviors"][0]["segments"] = {{{"seconds", 1.0}}, {{"seconds", 1.7}, {"speed", 1.1}}, {{"seconds", 1.0}}, {{"seconds", 2.2}, {"speed", 1.1}}, {{"seconds", 3.0}}};
    }
    const std::vector<std::string> names{"ash", "birch", "cedar"};
    using Marks = std::vector<std::vector<float>>;
    const auto left = [](const Walk& w) {
        Marks out;
        for (const scene::ContactMark& m : w.comp->scene().answers.marks) {
            out.push_back({m.at.x, m.at.y, m.at.z, m.along.x, m.along.y, m.length, m.width, m.depth});
        }
        return out;
    };
    Walk play(doc, names);
    std::map<long long, Marks> played;
    const Worst w = [&] {
        Walk judged(doc, names);
        return judged.judge(500, 0);
    }();
    matches("setting out and stopping", w, 24);
    while (play.frame <= 500) {
        play.tick();
        played[play.frame - 1] = left(play);
    }
    Walk scrub(doc, names);
    for (const long long to : {400LL, 66LL, 72LL, 170LL, 500LL, 230LL}) {
        scrub.comp->seekWithDirector(static_cast<double>(to) / 60.0, scrub.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
        scrub.frame = to;
        scrub.tick(true);
        INFO("frame " << to);
        CHECK(left(scrub) == played[to]);
        for (int i = 0; i < 15; ++i) {
            scrub.tick();
        }
        if (scrub.frame - 1 <= 500) {
            CHECK(left(scrub) == played[scrub.frame - 1]);
        }
    }
    // At a render's rate of frames too: where its walkers stand, which is up to a frame's walk from where they do at another.
    Walk slower(doc, names);
    slower.rate = 30.0;
    const Worst half = slower.judge(250, 0);
    matches("at thirty frames a second", half, 24);
    CHECK(slower.comp->scene().answers.marks.size() == played[500].size());
}

TEST_CASE("what answers a step starts under the middle of the drawn sole", "[contact][adr3231][adr3252]") {
    Walk walk(steady(false), {"ash", "birch", "cedar"});
    std::size_t seen = 0;
    int judged = 0;
    float worst = 0.0f; // of a sole's length
    while (walk.frame < 60 * 8) {
        walk.tick();
        const contact::ContactLog& log = walk.comp->contacts()->log();
        for (; seen < log.records().size(); ++seen) {
            const contact::Record r = log.records()[seen];
            const std::string who = log.name(r.entity);
            const double now = static_cast<double>(walk.frame - 1) / 60.0;
            if (r.kind != contact::Kind::Foot || walk.comp->scene().rigs[walk.comp->findNode(who)->rigs.front()].player.blending(now)) {
                continue; // half of another clip is still in the picture
            }
            float nearest = 1e9f;
            for (const std::vector<glm::vec3>& foot : walk.feet(who)) {
                glm::vec3 lo(1e9f), hi(-1e9f);
                for (const glm::vec3& p : foot) {
                    lo = glm::min(lo, p);
                    hi = glm::max(hi, p);
                }
                const glm::vec3 middle = 0.5f * (lo + hi);
                nearest = std::min(nearest, glm::length(glm::vec2(middle.x - r.point.x, middle.z - r.point.z)));
            }
            worst = std::max(worst, nearest / (0.195f * r.size));
            ++judged;
        }
    }
    WARN("worst of " << judged << ": " << 100.0f * worst << "% of a sole");
    CHECK(judged > 20);
    CHECK(worst < 0.10f); // its heel comes down first, and it moves a frame's worth
}
