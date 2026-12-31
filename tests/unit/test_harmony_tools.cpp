// ADR-3398: harmony.get, harmony.set and harmony.remove, what an agent sees of them while the person plays, and what a
// rehearsal says of the chords. MIDI bytes are injected; no port and no sound device is opened.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/engine.hpp"
#include "app/rehearsal.hpp"
#include "params/harmony_palette.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Live};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    long long k = 0;

    explicit Rig(bool apart = false) {
        static int serial = 0;
        app::setRehearsalAvailableMemoryForTest(16ull << 30);
        root = fs::weakly_canonical(testsupport::processTempDir()) / fmt::format("harmony_tools_{}", ++serial);
        fs::remove_all(root);
        fs::create_directories(root);
        engine.setLiveControl(false);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::StudioAgent, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        o.policy = api::HostPolicy::Authoring;
        o.keepsPlayingApart = apart;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", {{"path", "piece/"}, {"scene", "empty"}});
        ok("document.patch",
           {{"document", "scene"},
            {"patch", json::array({{{"op", "add"},
                                    {"path", "/lights"},
                                    {"value", json::array({{{"name", "sun"}, {"type", "directional"},
                                                            {"direction", {0.0, -1.0, 0.0}}, {"intensity", 2.0}}})}}})}});
        ok("project.save");
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        app::setRehearsalAvailableMemoryForTest(0);
        static_cast<void>(s->setTransactionSink(nullptr));
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const std::string& tool, const json& args = json::object()) {
        for (int i = 0;; ++i) {
            api::CallResult r = s->call(tool, args);
            if (i == 6000 || !r.error || r.error->code != ai::ToolErrorCode::Busy ||
                r.error->details.value("field", std::string{}) != "playing") {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    json ok(const std::string& tool, const json& args = json::object()) {
        const auto r = call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    }
    std::string refused(const json& args) {
        const json before = engine.projectBlock("harmony");
        const auto r = call("harmony.set", args);
        INFO(args.dump());
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error.has_value());
        CHECK(engine.projectBlock("harmony") == before);
        return r.error->message;
    }
    void run(double seconds) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until) {
            engine.update(FrameTime{static_cast<double>(k) / 60.0, 1.0 / 60.0, static_cast<std::uint64_t>(k)});
            ++k;
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }
    void keys(std::uint8_t status, const std::vector<int>& notes) {
        for (const int n : notes) {
            engine.control().injectMidi(std::array<std::uint8_t, 3>{status, static_cast<std::uint8_t>(n), 100});
        }
    }
};

const json kLight{{"color", "root"}, {"target", "lights/sun/color"}};

bool near(const json& a, const json& b) {
    double most = 0.0;
    for (std::size_t i = 0; i < 3; ++i) {
        most = std::max(most, std::abs(a.at(i).get<double>() - b.at(i).get<double>()));
    }
    return most < 0.011; // the report has two decimals
}

} // namespace

TEST_CASE("An agent makes the harmony, changes it and takes it out, each one undo step", "[harmony][tools][adr3398]") {
    Rig rig;
    const json none = rig.ok("harmony.get");
    CHECK(none.at("harmony").is_null());
    CHECK(none.at("now").is_null());
    CHECK(none.at("builtInWheels").size() >= 4);

    const std::size_t undo = rig.edits.history().undoSize();
    const json made = rig.ok("harmony.set", {{"bind", json::array({kLight})}});
    CHECK(rig.edits.history().undoSize() == undo + 1);
    CHECK(made.at("missingTargets").empty());
    CHECK(made.at("harmony").at("wheels").at(0).at("builtIn") == "fifths");
    CHECK(made.at("harmony").at("bindings").size() == 1);
    REQUIRE(rig.engine.params().find("harmony/wheel") != nullptr);

    json own = json::array();
    for (int k = 0; k < 12; ++k) {
        own.push_back(k % 2 == 0 ? json("#ff8800") : json::array({0.1, 0.2, 0.05 * k}));
    }
    const json changed = rig.ok("harmony.set", {{"wheels", json::array({{{"name", "Mine"}, {"colors", own}}, {{"builtIn", "cool"}}})},
                                                {"wheel", 1}, {"hold", 1.5}, {"idle", "rest"},
                                                {"rest", json::array({"#101020", "#202030", "#303040"})}});
    CHECK(changed.at("harmony").at("wheel") == 1);
    CHECK(changed.at("harmony").at("hold") == 1.5);
    CHECK(changed.at("harmony").at("bindings").size() == 1); // what is not named stays
    CHECK(rig.edits.history().undoSize() == undo + 2);
    // The same target again replaces it, and fewer wheels move the choice back to one there is.
    json fifth = kLight;
    fifth["color"] = "fifth";
    const json again = rig.ok("harmony.set", {{"bind", json::array({fifth})}, {"wheels", json::array({{{"builtIn", "warm"}}})}});
    CHECK(again.at("harmony").at("bindings").size() == 1);
    CHECK(again.at("harmony").at("bindings").at(0).at("color") == "fifth");
    CHECK(again.at("harmony").at("wheel") == 0);
    CHECK(rig.ok("harmony.set", {{"unbind", json::array({"lights/sun/color"})}}).at("harmony").at("bindings").empty());

    CHECK(rig.ok("harmony.remove").at("removed") == true);
    CHECK(rig.engine.params().find("harmony/wheel") == nullptr);
    CHECK(rig.ok("harmony.remove").at("removed") == false);
    REQUIRE(rig.edits.execute(app::EditAction::Undo, rig.engine));
    CHECK(rig.engine.projectBlock("harmony").is_object());
}

TEST_CASE("What a harmony cannot be is refused and changes nothing", "[harmony][tools][adr3398]") {
    Rig rig;
    CHECK(rig.refused({{"bind", json::array({{{"color", "root"}, {"target", "lights/moon/color"}}})}}).find("lights/moon/color") !=
          std::string::npos);
    rig.ok("harmony.set", {{"bind", json::array({kLight})}});
    CHECK_FALSE(rig.refused({{"wheels", json::array({{{"builtIn", "no such"}}})}}).empty());
    CHECK_FALSE(rig.refused({{"wheels", json::array()}}).empty());
    CHECK_FALSE(rig.refused({{"wheel", 4}}).empty());
    CHECK_FALSE(rig.refused({{"unbind", json::array({"lights/moon/color"})}}).empty());
}

TEST_CASE("While the person plays, an agent is told the chord is held back", "[harmony][tools][adr3342][adr3398]") {
    Rig rig(true);
    rig.ok("harmony.set", {{"bind", json::array({kLight})}});
    const json block = rig.ok("harmony.get").at("harmony");
    rig.keys(0x90, {62, 66, 69});
    rig.run(1.2);
    const params::IParameter* sun = rig.engine.params().find("lights/sun/color");
    REQUIRE(sun != nullptr);
    CHECK(sun->finalComponent(0) != sun->baseComponent(0)); // the picture has it
    const json seen = rig.ok("harmony.get");
    CHECK(seen.at("now") == "held back: live input");
    CHECK(seen.at("harmony") == block);
    CHECK(rig.ok("signal.list", {{"query", "chord.root"}}).at("signals").at(0).at("value") == "held back: live input");
}

TEST_CASE("A rehearsal lists the chords it heard and their colours", "[harmony][tools][rehearsal][adr3398]") {
    Rig rig;
    rig.ok("harmony.set", {{"bind", json::array({kLight})}, {"wheels", json::array({{{"builtIn", "semitones"}}})},
                           {"transition", 0.2}, {"hold", 0.2}});
    const auto wheel = params::builtInWheel("semitones");
    const auto color = [&](int pitch) {
        const glm::vec3 c = wheel->colors[static_cast<std::size_t>(pitch)];
        return json::array({c.r, c.g, c.b});
    };
    json notes = json::array();
    const auto chord = [&](double at, std::vector<int> keys) {
        for (const int k : keys) {
            notes.push_back({{"note", k}, {"at", at}, {"length", 1.4}});
        }
    };
    chord(0.0, {57, 60, 64}); // A minor
    chord(1.5, {55, 59, 62}); // G
    const fs::path copy = rig.root / "snapshot.json";
    REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
    const auto r = app::analyseRehearsal(copy, {{"notes", notes}}, nullptr);
    INFO((r ? std::string("ok") : r.error().message));
    REQUIRE(r.has_value());
    INFO(r->report.dump(1).substr(0, 4000));
    REQUIRE(r->report.contains("harmony"));
    const json& heard = r->report.at("harmony");
    CHECK(heard.at("changes") == 2);
    REQUIRE(heard.at("chords").size() == 2);
    CHECK(heard.at("chords").at(0).at("chord") == "A minor");
    CHECK(heard.at("chords").at(1).at("chord") == "G major");
    CHECK(near(heard.at("chords").at(0).at("colors").at("root"), color(9)));
    CHECK(near(heard.at("chords").at(1).at("colors").at("fifth"), color(2)));
}
