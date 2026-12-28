// A value set for how a character behaves, a field or a staged scenario is the author's like any other (ADR-3276): it is
// what the piece plays with after a save and a reopen, and an edit of something else leaves it alone.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/scene_states.hpp"
#include "scene/composition.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kSpeed = "entity/walker/stroll/speed";
constexpr const char* kWait = "staging/vanish/wait";

// One of each kind of setting, none at the value the scene file gives it.
const std::map<std::string, float>& tuned() {
    static const std::map<std::string, float> all = {
        {kSpeed, 0.5f},           {"entity/walker/perception/range", 9.0f}, {"entity/walker/personality/curiosity", 0.9f},
        {"entity/fields/glow/strength", 3.0f}, {kWait, 4.0f},
    };
    return all;
}

struct Piece {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    Piece() {
        static int next = 0;
        root = fs::weakly_canonical(testsupport::processTempDir()) / ("saved_settings_" + std::to_string(next++));
        fs::create_directories(root);
        const json wait{{"kind", "wait"}, {"name", "w"}, {"duration", {{"param", "wait"}}}};
        const json beat{{"name", "go"}, {"cues", json::array({{{"role", "actor"}, {"steps", json::array({wait, {{"kind", "hide"}, {"name", "h"}}})}}})}};
        const json scene{
            {"format", "avgen-scene"},
            {"version", 1},
            {"nodes", json::array({{{"name", "walker"}, {"kind", "group"}}, {{"name", "ghost"}, {"kind", "group"}}})},
            {"entities", json::array({{{"name", "walker"},
                                       {"node", "walker"},
                                       {"perception", {{"range", 20.0}}},
                                       {"personality", {{"curiosity", 0.2}}},
                                       {"behaviors", json::array({{{"kind", "wander"}, {"name", "stroll"}, {"speed", 2.0}}})}},
                                      {{"name", "ghost"}, {"node", "ghost"}}})},
            {"fields", json::array({{{"name", "glow"}, {"radius", 5.0}, {"strength", 1.0}}})},
            {"staging", {{"actors", json::array({{{"name", "ghost"}, {"body", "ghost"}}})},
                         {"scenarios", json::array({{{"name", "vanish"},
                                                     {"actor", "ghost"},
                                                     {"autoStart", true},
                                                     {"maxCycles", 1},
                                                     {"params", json::array({{{"name", "wait"}, {"value", 1.0}, {"min", 0.1}, {"max", 60.0}}})},
                                                     {"beats", json::array({beat})}}})}}}};
        std::ofstream(root / "piece.scene.json") << scene.dump(2);
        std::ofstream(project()) << json{{"format", "avgen-project"},
                                         {"version", 1},
                                         {"assets", {{"scene", {{"kind", "composition"}, {"path", "piece.scene.json"}}}}}}
                                        .dump(2);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.open", {{"path", project().string()}});
    }
    ~Piece() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void ok(const std::string& tool, const json& args) {
        const auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
    }
    [[nodiscard]] fs::path project() const { return root / "piece.json"; }
    void set(const std::string& path, float value) { ok("parameter.set", {{"path", path}, {"value", value}}); }
    void tune() {
        for (const auto& [path, value] : tuned()) {
            set(path, value);
        }
    }
    void save() { ok("project.save", json::object()); }
    [[nodiscard]] json saved() const { return json::parse(std::ifstream(project())); }
};

float base(app::Engine& engine, const std::string& path) {
    const params::IParameter* p = engine.params().find(path);
    INFO(path);
    REQUIRE(p != nullptr);
    return p->baseComponent(0);
}

void checkTuned(app::Engine& engine) {
    for (const auto& [path, value] : tuned()) {
        INFO(path);
        CHECK(base(engine, path) == Catch::Approx(value));
    }
}

std::unique_ptr<app::Engine> opened(const fs::path& project) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    const auto r = engine->loadProject(project);
    INFO((r ? std::string("ok") : r.error().message));
    REQUIRE(r.has_value());
    return engine;
}

// Plays from zero, and says how far the walker went and when the ghost was hidden.
struct Played {
    float walked = 0.0f;
    double hiddenAt = -1.0;
};
Played play(app::Engine& engine, double seconds) {
    constexpr int kFps = 30;
    Played out;
    glm::vec3 last{0.0f};
    for (int i = 0; i <= static_cast<int>(seconds * kFps); ++i) {
        FrameTime t;
        t.renderTime = static_cast<double>(i) / kFps;
        t.deltaTime = i == 0 ? 0.0 : 1.0 / kFps;
        t.frameIndex = static_cast<std::uint64_t>(i);
        engine.transport().seek(t.renderTime);
        engine.update(t);
        const scene::Composition& comp = *engine.composition();
        const glm::vec3 at = comp.nodeWorldTransform(*comp.findNode("walker")).position;
        out.walked += i == 0 ? 0.0f : glm::distance(at, last);
        last = at;
        if (out.hiddenAt < 0.0 && engine.params().find("nodes/ghost/visible")->finalComponent(0) < 0.5f) {
            out.hiddenAt = t.renderTime;
        }
    }
    return out;
}

} // namespace

TEST_CASE("Behaviour, field and staging settings are what they were saved as", "[api][project][entity][staging][adr3276]") {
    Piece piece;
    const Played before = play(*opened(piece.project()), 6.0);
    piece.tune();
    checkTuned(piece.engine);
    piece.save();
    const json first = piece.saved();
    for (const auto& [path, value] : tuned()) {
        INFO(path);
        REQUIRE(first.at("parameters").contains(path));
    }

    const auto again = opened(piece.project());
    checkTuned(*again);
    SECTION("and the piece plays with them") {
        const Played after = play(*again, 6.0);
        REQUIRE(before.walked > 1.0f);
        CHECK(after.walked < before.walked * 0.6f); // a quarter of the speed
        CHECK(before.hiddenAt == Catch::Approx(1.0).margin(0.1));
        CHECK(after.hiddenAt == Catch::Approx(4.0).margin(0.1));
    }
    SECTION("and a second save writes the same values") {
        REQUIRE(again->saveProject(piece.project()).has_value());
        CHECK(json::diff(first.at("parameters"), piece.saved().at("parameters")) == json::array());
        checkTuned(*opened(piece.project()));
    }
    SECTION("and a value set back to the scene's own is that") {
        piece.set(kSpeed, 2.0f);
        piece.save();
        CHECK(base(*opened(piece.project()), kSpeed) == Catch::Approx(2.0f));
    }
}

TEST_CASE("A cue or a state that writes a behaviour or staging setting leaves the author's in the file",
          "[api][project][entity][staging][adr3276]") {
    Piece piece;
    piece.tune();
    params::Preset fast;
    fast.name = "fast";
    fast.values = {{kSpeed, {3.5f}}, {kWait, {20.0f}}};
    const auto author = [&](bool state) {
        piece.engine.presets().add(fast);
        if (!state) {
            params::Cue cue;
            cue.time = 0.5;
            cue.name = "hurry";
            cue.preset = "fast";
            piece.engine.timeline().addCue(cue);
            return;
        }
        params::Preset calm;
        calm.name = "calm";
        piece.engine.presets().add(calm);
        app::SceneState first;
        first.name = first.preset = "calm";
        app::SceneState second;
        second.name = second.preset = "fast";
        second.transition.seconds = 0.0;
        app::StateTrigger after;
        after.kind = app::TriggerKind::Elapsed;
        after.threshold = 0.5f;
        after.fromState = "calm";
        second.triggers = {after};
        piece.engine.states().states = {first, second};
        piece.engine.states().initial = "calm";
        piece.engine.states().reset(piece.engine.params(), piece.engine.presets());
    };
    for (const bool state : {false, true}) {
        DYNAMIC_SECTION((state ? "a state" : "a cue")) {
            author(state);
            static_cast<void>(play(piece.engine, 1.0));
            REQUIRE(base(piece.engine, kSpeed) == Catch::Approx(3.5f)); // or the case shows nothing
            REQUIRE(base(piece.engine, kWait) == Catch::Approx(20.0f));
            SECTION("saved in the middle") {
                piece.save();
            }
            SECTION("saved in the middle, after an edit that sets the characters up again") {
                piece.ok("field.create", {{"name", "second"}});
                CHECK(base(piece.engine, kSpeed) == Catch::Approx(3.5f)); // the picture stays
                piece.save();
            }
            const auto again = opened(piece.project());
            checkTuned(*again);
            static_cast<void>(play(*again, 1.0));
            CHECK(base(*again, kSpeed) == Catch::Approx(3.5f)); // and it still does what it did
            CHECK(base(*again, kWait) == Catch::Approx(20.0f));
        }
    }
}

TEST_CASE("Setting the characters up again keeps what somebody set", "[api][entity][staging][adr3276]") {
    Piece piece;
    piece.tune();
    SECTION("a field is made") {
        piece.ok("field.create", {{"name", "second"}});
        checkTuned(piece.engine);
    }
    SECTION("the scene is patched somewhere else") {
        piece.ok("document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/wind"}, {"value", {{"speed", 1.2}}}}})}});
        checkTuned(piece.engine);
    }
    SECTION("an edit is rolled back") {
        const auto begun = piece.s->call("transaction.begin", json{{"label", "try"}});
        REQUIRE(begun.success);
        api::CallOptions in;
        in.transaction = begun.result.at("id").get<std::string>();
        REQUIRE(piece.s->call("field.create", json{{"name", "second"}}, in).success);
        piece.ok("transaction.rollback", {{"id", *in.transaction}});
        checkTuned(piece.engine);
    }
    SECTION("a field is described anew: its own new value counts, the others stay") {
        auto fields = piece.engine.composition()->fields();
        fields.at(0).strength = 2.0f;
        REQUIRE(piece.engine.composition()->setFields(fields).has_value());
        CHECK(base(piece.engine, "entity/fields/glow/strength") == Catch::Approx(2.0f));
        CHECK(base(piece.engine, kSpeed) == Catch::Approx(0.5f));
        CHECK(base(piece.engine, kWait) == Catch::Approx(4.0f));
    }
}
