// The first step of a walk (ADR-3253): a character that sets off from standing keeps its planted foot where it is and lifts
// the other. Off, nothing is any different; on, only the legs of the first step are.

#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "contact/feet.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "crowd/crowd_desc.hpp"
#include "entity/action.hpp"
#include "entity/entity.hpp"
#include "entity/script_walk.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "scene/first_step.hpp"
#include "signals/signal_bus.hpp"
#include "support/contact_clearing.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr float kTurn = 1.2f; // rad/s

json script(std::initializer_list<json> segments) { return {{"kind", "motionScript"}, {"segments", json(segments)}}; }

// Who sets off, and how. All on flat ground, and all the alien, whose walk opens with one foot in the air.
json document(bool on) {
    json doc = test::contacts::clearing();
    doc["entities"] = json::array();
    json nodes = json::array();
    for (json& n : doc["nodes"]) {
        if (n["name"] != "ash" && n["name"] != "birch" && n["name"] != "cedar") {
            nodes.push_back(n);
        }
    }
    const auto add = [&](const char* name, float x, const json& behaviors) {
        nodes.push_back(test::contacts::walker(name, {x, 0.0f, -8.0f}));
        json who = test::contacts::mind(name, 11u + static_cast<unsigned>(nodes.size()));
        who["behaviors"] = behaviors;
        if (on) {
            who["gait"]["firstStep"] = true;
        }
        doc["entities"].push_back(who);
    };
    add("stands", -12.0f, json::array({script({{{"seconds", 1.0}}, {{"seconds", 5.0}, {"speed", 1.1}}, {{"seconds", 1.0}}})}));
    add("turns", -7.0f, json::array({script({{{"seconds", 1.0}}, {{"seconds", 6.0}, {"speed", 1.1}, {"turn", 0.6}}})}));
    add("pivots", -3.0f, json::array({script({{{"seconds", 1.0}, {"turn", kTurn}}, {{"seconds", 5.0}, {"speed", 1.1}, {"turn", 0.4}}})}));
    add("halts", 2.0f, json::array({script({{{"seconds", 1.0}}, {{"seconds", 0.5}, {"speed", 1.0}}, {{"seconds", 2.0}}, {{"seconds", 3.0}, {"speed", 2.3}}})}));
    add("wanders", 8.0f, test::contacts::mind("wanders", 3u)["behaviors"]);
    nodes.back()["animation"]["updateHz"] = 30.0;
    doc["nodes"] = nodes;
    return doc;
}

const std::vector<std::string> kCast{"stands", "turns", "pivots", "halts", "wanders"};

struct Stage {
    params::ParameterSet params;
    params::Modulator modulator;
    signals::SignalBus bus;
    std::unique_ptr<assets::AssetRegistry> registry;
    std::unique_ptr<scene::Composition> comp;
    double fps;
    long long frame = 0;

    explicit Stage(const json& doc, double rate = 60.0) : fps(rate) {
        registry = std::make_unique<assets::AssetRegistry>(test::contacts::scratch());
        auto loaded = scene::Composition::fromJson(doc, *registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(640, 360);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
        comp->setContactRecording(true);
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
    [[nodiscard]] glm::vec3 body(const std::string& node) const { return comp->nodeWorldTransform(*comp->findNode(node)).position; }
};

// One leg as it is drawn: the ball of its foot in the world, and how far the knee is bent, degrees.
struct Leg {
    glm::vec3 ball{0.0f};
    float knee = 0.0f;
    float hip = 0.0f;
};

std::array<Leg, 2> legsOf(const Stage& stage, const std::string& name) {
    const scene::SkinnedRig& rig = stage.rig(name);
    const std::array<std::string, 2> walks{"Walk", "Run"};
    static const scene::FirstStep step =
        scene::findFirstStep(rig.skeleton, rig.clips, rig.player.states(), contact::footJoints(rig.skeleton), walks);
    REQUIRE(step.usable());
    std::vector<glm::mat4> model;
    scene::poseToModel(rig.skeleton, rig.pose, model);
    const glm::mat4 world = stage.comp->nodeWorldTransform(*stage.comp->findNode(name)).matrix();
    std::array<Leg, 2> out;
    for (std::size_t s = 0; s < 2; ++s) {
        const auto& leg = step.legs[s];
        const auto at = [&](int j) { return glm::vec3(model[static_cast<std::size_t>(j)][3]); };
        out[s].ball = glm::vec3(world * model[static_cast<std::size_t>(leg.foot)] * glm::vec4(leg.ball, 1.0f));
        const glm::vec3 up = glm::normalize(at(leg.hip) - at(leg.knee));
        const glm::vec3 down = glm::normalize(at(leg.foot) - at(leg.knee));
        out[s].knee = glm::degrees(std::acos(std::clamp(glm::dot(up, down), -1.0f, 1.0f)));
        out[s].hip = glm::degrees(std::atan2(-up.z, up.y));
    }
    return out;
}

// How far each foot goes along the ground while it is on it, over the frames given: a foot that is on the ground is less
// than two centimetres above where it stood.
std::array<float, 2> slides(Stage& stage, const std::string& name, long long from, long long to) {
    stage.playThrough(from);
    const auto stood = legsOf(stage, name);
    auto before = stood;
    std::array<float, 2> slid{};
    while (stage.frame <= to) {
        stage.tick();
        const auto now = legsOf(stage, name);
        for (std::size_t s = 0; s < 2; ++s) {
            if (std::max(now[s].ball.y, before[s].ball.y) < stood[s].ball.y + 0.02f) {
                slid[s] += glm::length(glm::vec2(now[s].ball.x - before[s].ball.x, now[s].ball.z - before[s].ball.z));
            }
        }
        before = now;
    }
    return slid;
}

void requireSame(const Stage& a, const Stage& b, const std::string& how) {
    for (const std::string& name : kCast) {
        INFO(how << ", " << name << " at " << static_cast<double>(a.frame - 1) / a.fps << " s");
        CHECK(a.rig(name).palette == b.rig(name).palette);
        CHECK(a.body(name) == b.body(name));
    }
}

} // namespace

TEST_CASE("Setting off from standing, the feet stay on the ground they stand on", "[scene][animation][adr3253]") {
    // Until the planted foot leaves the ground: by then the first is up and down again. A foot that swings passes low in the walk too.
    for (const std::string name : {"stands", "turns", "pivots"}) {
        Stage without(document(false));
        Stage with(document(true));
        const auto was = slides(without, name, 58, 91);
        const auto is = slides(with, name, 58, 91);
        INFO(name << ": " << was[0] << " and " << was[1] << " m without, " << is[0] << " and " << is[1] << " m with");
        CHECK(std::max(was[0], was[1]) > 0.15f);
        CHECK(std::max(is[0], is[1]) < 0.07f);
        CHECK(is[0] + is[1] < 0.4f * (was[0] + was[1]));
    }
}

TEST_CASE("The knee and the hip of a first step move as they do in the walk", "[scene][animation][adr3253]") {
    for (const std::string name : {"stands", "turns", "pivots", "halts"}) {
        Stage stage(document(true));
        stage.playThrough(50);
        auto before = legsOf(stage, name);
        float first = 0.0f;
        float walk = 0.0f;
        while (stage.frame < 300) {
            stage.tick();
            const auto now = legsOf(stage, name);
            float& worst = stage.frame < 150 ? first : walk;
            for (std::size_t s = 0; s < 2; ++s) {
                worst = std::max({worst, std::abs(now[s].knee - before[s].knee), std::abs(now[s].hip - before[s].hip)});
            }
            before = now;
        }
        INFO(name << ": " << first << " degrees a frame in the first steps, " << walk << " in the walk");
        CHECK(first < 1.5f * walk);
    }
}

TEST_CASE("Off, a character is posed by its clips and nothing else", "[scene][animation][determinism][adr3253]") {
    Stage off(document(false));
    scene::Pose pose;
    scene::Pose scratch;
    for (int i = 0; i < 400; ++i) {
        off.tick();
        for (const std::string& name : kCast) {
            const scene::SkinnedRig& rig = off.rig(name);
            if (rig.updateHz > 0.0f && i % 2 != 0) {
                continue; // it holds the pose of the frame before
            }
            const double now = scene::SkinnedRig::sampleTime(static_cast<double>(i) / off.fps, rig.updateHz);
            rig.player.evaluate(rig.clips, rig.skeleton, now, pose, scratch);
            REQUIRE(rig.firstStep == nullptr);
            for (std::size_t j = 0; j < pose.local.size(); ++j) {
                REQUIRE(pose.local[j].position == rig.pose.local[j].position);
                REQUIRE(pose.local[j].rotation == rig.pose.local[j].rotation);
            }
        }
    }
    // And a script is at its speed at once, as it was written before there was a setting.
    float z = -8.0f;
    Stage again(document(false));
    for (int i = 0; i < 200; ++i) {
        again.tick();
        z += i >= 60 ? 1.0f * 1.1f * static_cast<float>(1.0 / 60.0) : 0.0f;
        REQUIRE(again.body("stands").z == Catch::Approx(z).margin(1e-4));
    }
}

TEST_CASE("On, a scrub, a play and a render from part-way draw the same first steps", "[scene][animation][seek][determinism][adr3253]") {
    for (const double fps : {60.0, 24.0}) {
        Stage play(document(true), fps);
        Stage seek(document(true), fps);
        seek.playThrough(5);
        bool stepping = false;
        std::vector<long long> targets;
        for (double s = 0.9; s < 3.4; s += 0.083) { // in the middle of first steps, most of them
            targets.push_back(std::llround(s * fps));
        }
        for (const long long target : targets) {
            play.playThrough(target);
            for (const std::string& name : kCast) {
                const auto& memory = play.rig(name).firstStepMemory;
                stepping = stepping || (memory.on && !memory.done);
            }
            seek.seekTo(target);
            requireSame(play, seek, "forward");
        }
        CHECK(stepping);
        Stage again(document(true), fps);
        again.playThrough(targets[4]);
        seek.seekTo(targets[4]);
        requireSame(again, seek, "backward");
        for (int i = 0; i < 60; ++i) {
            again.tick();
            seek.tick();
            requireSame(again, seek, "on from there");
        }
    }
}

TEST_CASE("The setting moves no contact of a character that finds its own way", "[contact][determinism][adr3253]") {
    // A script gains its speed with it, so its steps fall elsewhere; a wanderer walks as it did.
    Stage off(document(false));
    Stage on(document(true));
    off.playThrough(900);
    on.playThrough(900);
    const auto of = [](const Stage& s) {
        std::vector<std::tuple<std::string, double, double, glm::vec3>> out;
        const contact::ContactLog& log = s.comp->contacts()->log();
        for (std::size_t i = 0; i < log.records().size(); ++i) {
            const contact::Record& r = log.records()[i];
            if (log.idOf(r).find("wanders") != std::string::npos) {
                out.emplace_back(log.idOf(r), r.begin, r.end, r.point);
            }
        }
        return out;
    };
    CHECK(of(off).size() > 8);
    CHECK(of(off) == of(on));
}

TEST_CASE("A scripted walk that gains its speed is where it was written to be when it was written to be", "[entity][adr3253]") {
    entity::GaitSettings gait;
    gait.walkSpeed = 1.06f;
    gait.accel = 2.0f;
    gait.matchRate = true;
    gait.rateMax = 1.6f;
    gait.firstStep = true;
    const std::vector<entity::ScriptSegment> walk{{.seconds = 1.0f}, {.seconds = 5.0f, .speed = 1.1f}, {.seconds = 2.0f}};
    const auto legs = entity::scriptLegs(walk, false, gait);
    REQUIRE(legs.size() == 3);
    CHECK(legs[1].seconds == Catch::Approx(5.0));
    CHECK(legs[1].distance(5.0) == Catch::Approx(5.5));
    CHECK(legs[1].cruise > 1.1f);
    CHECK(legs[1].cruise < 1.6f * 1.06f);
    CHECK(legs[2].late == 0.0);

    // Too short for its feet to make it up: later, and the stand after it wins the time back.
    const std::vector<entity::ScriptSegment> dash{{.seconds = 1.0f}, {.seconds = 0.8f, .speed = 1.5f}, {.seconds = 2.0f}, {.seconds = 3.0f, .speed = 1.1f}};
    const auto late = entity::scriptLegs(dash, false, gait);
    CHECK(late[1].late > 0.1);
    CHECK(late[1].distance(late[1].seconds) == Catch::Approx(1.2));
    CHECK(late[1].cruise <= 1.6f * 1.06f + 1e-5f);
    CHECK(late[2].late == 0.0);
    CHECK(late[3].start == Catch::Approx(3.8));

    // A clip that plays at one rate can make nothing up.
    gait.matchRate = false;
    CHECK(entity::scriptLegs(walk, false, gait)[1].late == Catch::Approx(1.1 / 4.0));

    // And the bodies: at the end of every segment they are where the script without it puts them.
    Stage off(document(false));
    Stage on(document(true));
    off.playThrough(360);
    on.playThrough(360);
    CHECK(glm::distance(off.body("stands"), on.body("stands")) < 0.03f);
    off.playThrough(420);
    on.playThrough(420);
    CHECK(glm::distance(off.body("turns"), on.body("turns")) < 0.05f);
}

TEST_CASE("An edit in the middle of a first step does not disturb it", "[api][determinism][adr3248][adr3253]") {
    enum class Edit { None, InPlace, ReadAgain };
    const auto play = [](Edit edit) {
        app::Engine engine{app::EngineMode::Offline};
        REQUIRE(engine.setCompositionJson(document(true)).has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
        api::LocalHost host{engine};
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto session = api::Session::create(std::move(o), host);
        REQUIRE(session.has_value());
        (*session)->pump();
        FixedStepClock clock{60.0};
        std::vector<std::vector<glm::mat4>> drawn;
        for (int f = 0; f < 110; ++f) {
            if (f == 75 && edit == Edit::InPlace) { // the first foot is in the air, the other planted
                REQUIRE((*session)->call("scene.create_node", json{{"kind", "group"}, {"name", "extra"}}).success);
            } else if (f == 75 && edit == Edit::ReadAgain) {
                json now = engine.composition()->toJson();
                now["nodes"].push_back({{"name", "extra"}, {"kind", "group"}});
                REQUIRE(engine.setCompositionJson(now).has_value());
                engine.settleRereadScene();
            }
            engine.update(engine.tick(clock));
            const auto& comp = *engine.composition();
            drawn.push_back(comp.scene().rigs[comp.findNode("stands")->rigs.front()].palette);
        }
        return drawn;
    };
    const auto left = play(Edit::None);
    for (const Edit edit : {Edit::InPlace, Edit::ReadAgain}) {
        INFO((edit == Edit::InPlace ? "in place" : "read again"));
        const auto edited = play(edit);
        int other = 0;
        for (std::size_t f = 0; f < left.size(); ++f) {
            other += left[f] == edited[f] ? 0 : 1;
        }
        CHECK(other == 0);
    }
}

TEST_CASE("The setting is written only when it is on, and a crowd refuses it", "[entity][lossless][adr3253]") {
    CHECK_FALSE(entity::gaitToJson(entity::GaitSettings{}).contains("firstStep"));
    const auto on = entity::gaitFromJson({{"firstStep", true}});
    REQUIRE(on.has_value());
    CHECK(on->firstStep);
    CHECK(entity::gaitToJson(*on).at("firstStep") == true);
    CHECK_FALSE(entity::gaitFromJson(json::object())->firstStep);
    const auto crowd = crowd::crowdFromJson({{"groups", {{{"name", "folk"}, {"gait", {{"firstStep", true}}}}}}});
    REQUIRE_FALSE(crowd.has_value());
    CHECK(crowd.error().message.find("single characters") != std::string::npos);
}

TEST_CASE("A character an agent adds has it, one that was there does not, and an undo, a save and a reopen keep that",
          "[api][undo][lossless][adr3253]") {
    static int serial = 0;
    const fs::path root = fs::weakly_canonical(testsupport::processTempDir()) / ("first_step_" + std::to_string(++serial));
    fs::create_directories(root);
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {root, fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures", fs::path(AVGEN_SOURCE_DIR) / "assets"};
    o.permissions.writeRoots = {root};
    auto session = api::Session::create(std::move(o), host);
    REQUIRE(session.has_value());
    api::Session& s = **session;
    s.pump();
    const auto ok = [&](const char* tool, const json& args) {
        const auto r = s.call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message + " | " + r.error->recovery : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    };
    json doc = document(false);
    doc["nodes"] = json::array({test::contacts::walker("elder", {0.0f, 0.0f, 0.0f})});
    doc["entities"] = json::array({test::contacts::mind("elder", 1u)});
    REQUIRE(engine.setCompositionJson(doc).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    app::EditHistoryTransactionSink sink(engine, edits, s.transactionSink());
    REQUIRE(s.setTransactionSink(&sink).has_value());

    const auto setting = [&](const std::string& name) -> json {
        const json scene = engine.composition()->toJson();
        for (const json& e : scene.at("entities")) {
            if (e.at("name") == name) {
                return e.at("gait").value("firstStep", json(false));
            }
        }
        return nullptr;
    };
    const auto add = [&](const char* name, json who) {
        return json::array({{{"op", "add"}, {"path", "/nodes/-"}, {"value", test::contacts::walker(name, {4.0f, 0.0f, 0.0f})}},
                            {{"op", "add"}, {"path", "/entities/-"}, {"value", std::move(who)}}});
    };
    json dasher = test::contacts::mind("dasher", 2u);
    dasher["behaviors"] = json::array({script({{{"seconds", 1.0}}, {{"seconds", 0.8}, {"speed", 1.5}}})});
    const json answer = ok("document.patch", {{"document", "scene"}, {"patch", add("dasher", dasher)}});
    CHECK(setting("dasher") == true);
    CHECK(setting("elder") == false);
    REQUIRE(answer.at("arrivals").size() == 1);
    CHECK(answer["arrivals"][0].at("entity") == "dasher");
    CHECK(answer["arrivals"][0].at("written") == Catch::Approx(1.8));
    CHECK(answer["arrivals"][0].at("arrives").get<double>() > 1.9);

    json glider = test::contacts::mind("glider", 3u);
    glider["gait"]["firstStep"] = false;
    ok("document.patch", {{"document", "scene"}, {"patch", add("glider", glider)}});
    CHECK(setting("glider") == false);

    // One that was there takes it when it is asked to, and an undo takes it back.
    ok("document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/entities/0/gait/firstStep"}, {"value", true}}})}});
    CHECK(setting("elder") == true);
    REQUIRE(edits.history().undo(engine).ok());
    CHECK(setting("elder") == false);
    REQUIRE(edits.history().redo(engine).ok());
    CHECK(setting("elder") == true);

    const json kept = engine.composition()->toJson().at("entities");
    const fs::path scene = root / "again.scene.json";
    REQUIRE(engine.composition()->saveFile(scene).has_value());
    REQUIRE(engine.loadFile(scene).has_value());
    CHECK(engine.composition()->toJson().at("entities") == kept);
    CHECK(setting("dasher") == true);
    CHECK(setting("elder") == true);
    CHECK(setting("glider") == false);
    static_cast<void>(s.setTransactionSink(nullptr));
}
