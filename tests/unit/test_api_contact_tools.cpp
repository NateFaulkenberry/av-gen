// The contact.* Session tools (ADR-3233): what touched what, over a range of time, answered without rendering and
// without regard to what has been played, with a reason when the answer is no.

#include "api/session.hpp"
#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const fs::path& scene) {
        REQUIRE(engine.loadFile(scene).has_value());
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    // Asks; when the piece has to be read first, waits for that and asks again, as the reply says to.
    json ask(const char* tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        if (r.result.value("state", std::string{}) == "scanning") {
            ++scans;
            const auto done = s->call("job.wait", json{{"id", r.result.at("job")}, {"timeoutMs", 120000}});
            INFO(done.result.dump());
            REQUIRE(done.success);
            r = s->call(tool, args);
            REQUIRE(r.success);
        }
        REQUIRE(r.result.value("state", std::string{}) != "scanning");
        return r.result;
    }
    ai::ToolError refusal(const char* tool, const json& args) {
        const auto r = s->call(tool, args);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error.has_value());
        return *r.error;
    }
    void frame(double seconds, double dt) {
        FrameTime t;
        t.renderTime = seconds;
        t.deltaTime = dt;
        engine.update(t);
    }
    int scans = 0;
};

fs::path clearingFile() {
    static const fs::path file = [] {
        fs::path f = test::contacts::scratch() / "clearing.scene.json";
        std::ofstream(f) << test::contacts::clearing().dump(1);
        return f;
    }();
    return file;
}

} // namespace

TEST_CASE("a question about contacts has the same answer after a play, a scrub and neither", "[contact][api][tools][adr3233]") {
    const json question{{"start", 2.0}, {"end", 8.0}, {"limit", 500}, {"state", "any"}};
    Rig fresh(clearingFile());
    const json neither = fresh.ask("contact.query", question);
    CHECK(neither.at("exact") == true);
    CHECK(neither.at("total").get<int>() > 20);
    CHECK(neither.at("summary").at("foot").get<int>() > 12);
    CHECK(fresh.scans == 1);

    Rig played(clearingFile());
    for (int f = 0; f <= 300; ++f) {
        played.frame(f / 60.0, f == 0 ? 0.0 : 1.0 / 60.0);
    }
    CHECK(played.ask("contact.query", question) == neither);
    played.engine.seekSeconds(1.5);
    played.frame(1.5, 0.0);
    CHECK(played.ask("contact.query", question) == neither);
    CHECK(played.scans == 1); // the second time it already knew

    // And the answer is what a play writes: the scan reads a copy of the project, on an engine of its own.
    app::Engine play(app::EngineMode::Offline);
    REQUIRE(play.loadFile(clearingFile()).has_value());
    play.composition()->setContactRecording(true);
    for (int f = 0; f <= 480; ++f) {
        FrameTime t;
        t.renderTime = f / 60.0;
        t.deltaTime = f == 0 ? 0.0 : 1.0 / 60.0;
        play.update(t);
    }
    CHECK(play.composition()->contacts()->log() == fresh.engine.contactScans()->latest()->log);
}

TEST_CASE("an answer says that a live show can differ where characters find their own way, and only there",
          "[contact][api][tools][adr3233]") {
    const json range{{"start", 1.0}, {"end", 3.0}};
    json why = range;
    why["entity"] = "ash";
    why["target"] = "field";
    json still = test::contacts::clearing();
    still["entities"] = json::array(); // three who stand
    const fs::path stillFile = test::contacts::scratch() / "still.scene.json";
    std::ofstream(stillFile) << still.dump();
    Rig steering(clearingFile());
    Rig standing(stillFile);
    for (const auto& [tool, args] : {std::pair{"contact.query", range}, std::pair{"contact.explain", why},
                                     std::pair{"contact.responses", range}, std::pair{"contact.summary", range}}) {
        INFO(tool);
        CHECK(steering.ask(tool, args).at("live").get<std::string>().find("live show can differ") != std::string::npos);
        CHECK_FALSE(standing.ask(tool, args).contains("live"));
    }
}

TEST_CASE("a shorter question needs no new reading, an edit does", "[contact][api][tools][adr3233]") {
    Rig rig(clearingFile());
    (void)rig.ask("contact.summary", json{{"end", 6.0}});
    (void)rig.ask("contact.query", json{{"start", 1.0}, {"end", 3.0}});
    CHECK(rig.scans == 1);
    const auto moved = rig.s->call("scene.set_node_transform", json{{"name", "ash"}, {"position", json::array({-20.0, 0.0, -20.0})}});
    INFO((moved.error ? moved.error->message : std::string{}));
    REQUIRE(moved.success);
    const json after = rig.ask("contact.query", json{{"entity", "ash"}, {"end", 6.0}, {"kind", "foot"}});
    CHECK(rig.scans == 2);
    REQUIRE(after.at("total").get<int>() > 0);
    CHECK(after.at("contacts")[0].at("point")[0].get<double>() < -15.0);
}

TEST_CASE("an explanation says yes, no and why not", "[contact][api][tools][adr3233]") {
    json doc = test::contacts::clearing();
    doc["nodes"].push_back(test::contacts::walker("dove", {10.0f, 0.25f, 10.0f})); // stands a hand's breadth up
    doc["nodes"].push_back(test::contacts::walker("elder", {-10.0f, 40.0f, 10.0f})); // and one with nothing beneath
    const fs::path file = test::contacts::scratch() / "explained.scene.json";
    std::ofstream(file) << doc.dump(1);
    Rig rig(file);
    const json steps = rig.ask("contact.query", json{{"entity", "ash"}, {"part", "left_foot"}, {"start", 1.0}, {"end", 6.0}});
    REQUIRE(steps.at("total").get<int>() >= 2);
    const json& first = steps.at("contacts")[0];
    const json& second = steps.at("contacts")[1];
    const double down = 0.5 * (first.at("begin").get<double>() + first.at("end").get<double>());
    const double up = 0.5 * (first.at("end").get<double>() + second.at("begin").get<double>());

    const json yes = rig.ask("contact.explain", json{{"entity", "ash"}, {"part", "left_foot"}, {"at", down}});
    CHECK(yes.at("answer") == "yes");
    CHECK(yes.at("contact").at("id") == first.at("id"));
    const json air = rig.ask("contact.explain", json{{"entity", "ash"}, {"part", "left_foot"}, {"at", up}});
    CHECK(air.at("answer") == "no");
    CHECK(air.at("state") == "in_the_air");
    CHECK(air.at("lastContact").at("id") == first.at("id"));
    CHECK(air.at("nextContact").at("id") == second.at("id"));

    const json near = rig.ask("contact.explain", json{{"entity", "dove"}, {"part", "left_foot"}, {"at", 0.2}});
    CHECK(near.at("answer") == "no");
    CHECK(near.at("state") == "near_miss");
    CHECK(near.at("reason") == "above_ground");
    CHECK(std::abs(near.at("gap").get<double>() - 0.25) < 0.01);
    CHECK(near.at("detail").get<std::string>().find("25.0 cm above the snow") != std::string::npos);
    CHECK(near.contains("suggest"));
    const json none = rig.ask("contact.explain", json{{"entity", "elder"}, {"part", "left_foot"}, {"at", 0.2}});
    CHECK(none.at("answer") == "no");
    CHECK(none.at("reason") == "no_ground");

    const json reach = rig.ask("contact.explain", json{{"entity", "ash"}, {"part", "right_hand"}, {"target", "bush"}, {"end", 6.0}});
    CHECK(reach.at("answer") == "not attempted");
    CHECK(reach.at("nearest").at("gap").get<double>() > 0.0);
    const json past = rig.ask("contact.explain", json{{"entity", "dove"}, {"target", "ash"}, {"end", 6.0}});
    CHECK(past.at("answer") == "not touched");
    CHECK(past.at("nearest").at("gap").get<double>() > 5.0);
    const json touched = rig.ask("contact.explain", json{{"entity", "ash"}, {"target", "field"}, {"end", 6.0}});
    CHECK(touched.at("answer") == "touched");

    const json quiet = rig.ask("contact.query", json{{"surface", "water"}, {"end", 6.0}});
    CHECK(quiet.at("total") == 0);
    CHECK(quiet.at("why").get<std::string>().find("moss") != std::string::npos);
    const json answered = rig.ask("contact.responses", json{{"surface", "water"}, {"end", 6.0}});
    CHECK(answered.at("fired") == 0);
    CHECK(answered.at("contacts") == 0);
    CHECK(rig.scans == 1);
}

TEST_CASE("an answer says which plants bent, how far and which stood firm", "[contact][api][tools][adr3235]") {
    Rig rig(clearingFile());
    const json q = rig.ask("contact.query", json{{"end", 6.0}, {"with", "plant"}});
    INFO(q.dump());
    REQUIRE_FALSE(q.at("plants").empty());
    double most = 0.0;
    for (const json& p : q.at("plants")) {
        most = std::max(most, p.at("bend").get<double>());
        if (p.at("bend").get<double>() >= 0.02) {
            CHECK(p.at("uprightAt").get<double>() > 0.0);
        }
    }
    CHECK(most > 0.05);
    CHECK(most <= 1.0);
    const json r = rig.ask("contact.responses", json{{"end", 6.0}});
    INFO(r.dump());
    CHECK(r.at("fired").get<int>() > 0);
    CHECK(r.at("fired").get<int>() + r.at("suppressed").get<int>() == rig.ask("contact.query", json{{"end", 6.0}, {"with", "plant"}, {"limit", 0}}).at("total").get<int>());
    for (const json& one : r.at("responses")) {
        CHECK(one.at("do") == "bend");
        CHECK(one.contains(one.at("fired").get<bool>() ? "bend" : "reason"));
    }
    CHECK(rig.scans == 1);
}

TEST_CASE("a refusal says what to ask instead", "[contact][api][tools][adr3233]") {
    Rig rig(clearingFile());
    CHECK(rig.refusal("contact.query", json::object()).recovery.find("end") != std::string::npos); // no sound, no shots
    CHECK(rig.refusal("contact.query", json{{"shot", "meadow"}}).recovery.find("start and end") != std::string::npos);
    CHECK(rig.refusal("contact.query", json{{"start", 5.0}, {"end", 2.0}}).recovery.find("start first") != std::string::npos);
    CHECK(rig.refusal("contact.explain", json{{"entity", "ash"}, {"end", 6.0}}).recovery.find("'at'") != std::string::npos);
    (void)rig.ask("contact.summary", json{{"end", 2.0}});
    CHECK(rig.refusal("contact.query", json{{"entity", "ashe"}, {"end", 2.0}}).recovery.find("ash, birch, cedar") != std::string::npos);
    CHECK(rig.refusal("contact.explain", json{{"entity", "ash"}, {"part", "tail"}, {"at", 1.0}}).recovery.find("left_foot") != std::string::npos);
    CHECK(rig.refusal("contact.explain", json{{"entity", "ash"}, {"target", "lantern"}, {"end", 2.0}}).recovery.find("scene.get_summary") != std::string::npos);
}

TEST_CASE("a crowd's contacts are counted", "[contact][api][tools][crowd][adr3233]") {
    if (!fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf")) {
        SKIP("the crowd lab's model is not here");
    }
    Rig rig(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd" / "e03-bottleneck.scene.json");
    const json all = rig.ask("contact.summary", json{{"end", 6.0}});
    const json& crowd = all.at("crowd");
    INFO(crowd.dump());
    CHECK(crowd.at("people") == 200);
    CHECK(crowd.at("area").get<double>() > 50.0);
    const json early = rig.ask("contact.query", json{{"end", 2.9}});
    const json late = rig.ask("contact.query", json{{"start", 3.0}, {"end", 6.0}});
    // Counted by the second, so two halves make the whole.
    CHECK(early.at("crowd").at("footfalls").get<int>() + late.at("crowd").at("footfalls").get<int>() == crowd.at("footfalls").get<int>());
    // Two hundred people who walk most of the time take one to three steps a second each.
    CHECK(crowd.at("footfalls").get<int>() > 200 * 3);
    CHECK(crowd.at("footfalls").get<int>() < 200 * 18);
}

TEST_CASE("rules are made, changed for a shot, answered for and taken away with tools", "[contact][api][tools][adr3238]") {
    json doc = test::contacts::ruledClearing();
    doc.erase("contacts");
    const fs::path file = test::contacts::scratch() / "tools.scene.json";
    std::ofstream(file) << doc.dump(1);
    Rig rig(file);
    const json range{{"start", 0.0}, {"end", 8.0}, {"limit", 500}};
    const json before = rig.ask("contact.responses", range);
    CHECK(before.at("detail").get<std::string>().find("no contact rules") != std::string::npos);
    CHECK(before.at("rules").empty());

    const auto set = [&](const char* tool, const json& args) {
        const auto r = rig.s->call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    };
    set("contact.set_surface", {{"name", "carpet"}, {"match", {{"material", "moss"}}}});
    set("contact.set_rule", {{"name", "steps"}, {"when", {{"kind", "foot"}, {"surface", "carpet"}}},
                             {"do", {{{"glow", {{"radius", 1.0}}}}, {{"signal", {{"name", "contact.carpet"}}}}}}});
    set("contact.set_rule", {{"name", "stomps"}, {"when", {{"kind", "foot"}, {"minIntensity", 1.0}}}, {"do", {{{"burst", json::object()}}}}});
    set("contact.set_rule", {{"name", "nowhere"}, {"when", {{"kind", "foot"}}}, {"do", {{{"pulse", {{"parameter", "lights/none/intensity"}}}}}}});
    set("contact.set_rule", {{"name", "never"}, {"when", {{"kind", "landing"}}}, {"do", {{{"burst", json::object()}}}}});
    set("contact.set_override", {{"rule", "steps"}, {"from", 4.0}, {"to", 8.0}, {"enabled", false}});
    const json after = rig.ask("contact.responses", range);
    INFO(after.dump());
    CHECK(rig.scans == 2);
    CHECK(after.at("signals").at("contact.carpet").size() > 3);
    std::map<std::string, std::set<std::string>> reasons;
    for (const json& one : after.at("responses")) {
        if (one.value("rule", std::string{}).empty()) {
            continue;
        }
        const bool fired = one.at("fired").get<bool>();
        // Whatever is held back says why.
        CHECK((fired || one.contains("reason")));
        CHECK(one.contains("contact"));
        reasons[one.at("rule").get<std::string>()].insert(fired ? "fired" : one.at("reason").get<std::string>());
        if (one.at("rule") == "steps") {
            CHECK(fired == (one.at("at").get<double>() < 4.0));
        }
    }
    CHECK(reasons["steps"] == std::set<std::string>{"fired", "off"});
    CHECK(reasons["stomps"] == std::set<std::string>{"too_light"});
    CHECK(reasons["nowhere"] == std::set<std::string>{"no_parameter"});
    CHECK(after.at("detail").get<std::string>().find("never") != std::string::npos); // nothing landed
    CHECK(after.at("sound").get<std::string>().find("No rule plays a sound") != std::string::npos);

    // Too many at once: the newest keep their place, and the others say what took it.
    set("contact.set_override", {{"rule", "steps"}, {"from", 4.0}, {"to", 8.0}, {"remove", true}});
    set("contact.set_tier", {{"budgets", {{"glow", {{"featured", 1}}}}}});
    std::size_t cut = 0;
    for (const json& one : rig.ask("contact.responses", range).at("responses")) {
        cut += one.value("reason", std::string{}) == "budget" ? 1u : 0u;
    }
    CHECK(cut > 3);

    // What is wrong is said, with what is right, and changes nothing.
    const json kept = rig.engine.composition()->toJson().at("contacts");
    CHECK(rig.refusal("contact.set_rule", {{"name", "steps"}, {"do", {{{"pulse", {{"parameter", "nodes/ash/position"}}}}}}}).message.find("cannot move") !=
          std::string::npos);
    CHECK(rig.refusal("contact.set_rule", {{"name", "gone"}, {"remove", true}}).recovery.find("steps") != std::string::npos);
    CHECK(rig.refusal("contact.set_override", {{"rule", "steps"}, {"shot", "act two"}, {"enabled", false}}).message.find("act two") !=
          std::string::npos);
    CHECK(rig.engine.composition()->toJson().at("contacts") == kept);
    set("contact.set_rule", {{"name", "steps"}, {"remove", true}});
    CHECK(rig.engine.composition()->contactRules().find("steps") == nullptr);
}

TEST_CASE("the moss lab answers its visitor, its crowd and its pool", "[contact][api][tools][crowd][adr3238]") {
    if (!fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf")) {
        SKIP("the lab's visitor is not here");
    }
    Rig rig(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "contact" / "contact-moss.scene.json");
    const json said = rig.ask("contact.responses", json{{"end", 16.0}, {"limit", 500}});
    INFO(said.at("rules").dump(1));
    REQUIRE(said.at("rules").size() == 4);
    for (const json& rule : said.at("rules")) {
        CHECK(rule.value("fired", 0) > 0);
    }
}
