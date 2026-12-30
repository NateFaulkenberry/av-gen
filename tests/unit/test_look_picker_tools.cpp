// The look picker tools (ADR-3391, ADR-3392): what an agent can make, what it is told, one undo step for each edit, and the
// performer's hands, which change no project.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kSun = "post/bloom/intensity";

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    double seconds = 0.0;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_lp_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        REQUIRE(s->call("project.create", json{{"path", "looks/"}, {"scene", "empty"}}).success);
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const char* tool, const json& args) { return s->call(tool, args); }
    json ok(const char* tool, const json& args) {
        const auto r = call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    }
    json refused(const char* tool, const json& args) {
        const auto r = call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        return r.toWire();
    }
    json now() { return ok("look_picker.list", json::object()).at("pickers").at(0).at("now"); }
};

json light(const json& more = json::object()) {
    json j{{"name", "main"},
           {"slots",
            {{{"name", "sun"},
              {"kind", "values"},
              {"parameter", kSun},
              {"options", {{{"value", 0.5}, {"name", "dim"}}, {{"value", 1.0}, {"name", "day"}}, {{"value", 2.0}, {"name", "bright"}}}}},
             {{"name", "turn"}, {"kind", "range"}, {"parameter", "camera/exposure/compensation"}, {"min", 0.0}, {"max", 1.0}}}},
           {"every", 30.0},
           {"transition", 0.0},
           {"start", {{"sun", "day"}, {"turn", 0.5}}}};
    j.update(more);
    return j;
}

} // namespace

TEST_CASE("look_picker.set makes a picker, then changes only the fields it is given", "[looks][look-picker-tool][api][adr3391]") {
    Rig rig("set");
    const json dry = rig.ok("look_picker.set", light({{"dryRun", true}}));
    CHECK(dry.at("dryRun") == true);
    CHECK(dry.at("changed") == false);
    CHECK(rig.engine.lookPickers().empty());

    const json made = rig.ok("look_picker.set", light());
    CHECK(made.at("created") == true);
    CHECK(made.at("changed") == true);
    CHECK(made.at("looks") == 24); // three values, eight steps
    REQUIRE(rig.engine.lookPickers().spec("main") != nullptr);

    const json changed = rig.ok("look_picker.set", {{"name", "main"}, {"minHold", 3.0}});
    CHECK(changed.at("created") == false);
    CHECK(changed.at("changed") == true);
    const auto* spec = rig.engine.lookPickers().spec("main");
    REQUIRE(spec != nullptr);
    CHECK(spec->minHold == Approx(3.0f));
    CHECK(spec->slots.size() == 2);
    CHECK(spec->every == Approx(30.0f));
    CHECK(rig.ok("look_picker.set", {{"name", "main"}, {"minHold", 3.0}}).at("changed") == false);
}

TEST_CASE("look_picker.set refuses what cannot work and changes nothing", "[looks][look-picker-tool][api][adr3391]") {
    Rig rig("refuse");
    rig.refused("look_picker.set", {{"name", "main"}, {"every", 5.0}}); // a new one needs slots
    json lost = light();
    lost["slots"][0]["parameter"] = "lights/none/here";
    CHECK(rig.refused("look_picker.set", lost).dump().find("lights/none/here") != std::string::npos);
    const json layer{{"name", "main"}, {"slots", {{{"name", "l"}, {"kind", "layers"}, {"options", {{{"layer", "ghost"}}}}}}}};
    CHECK(rig.refused("look_picker.set", layer).dump().find("ghost") != std::string::npos);
    // The other picker already drives the sun.
    rig.ok("look_picker.set", light());
    json second = light();
    second["name"] = "other";
    rig.refused("look_picker.set", second);
    CHECK(rig.engine.lookPickers().specs().size() == 1);
}

TEST_CASE("look_picker.set says what may not do what is expected", "[looks][look-picker-tool][api][adr3391]") {
    Rig rig("warn");
    const auto has = [](const json& out, const char* words) { return out.at("warnings").dump().find(words) != std::string::npos; };
    const json small = rig.ok("look_picker.set", light({{"every", 0.0}, {"noRepeat", 40}, {"dryRun", true}}));
    CHECK(has(small, "only 24 different looks"));
    CHECK(has(small, "nothing changes the look by itself"));
    const json lost = rig.ok("look_picker.set", light({{"triggers", {{{"signal", "no.such"}}}}, {"noRepeat", 8}, {"dryRun", true}}));
    CHECK(has(lost, "no.such"));
    CHECK_FALSE(has(lost, "nothing changes"));
    CHECK(rig.ok("look_picker.set", light({{"noRepeat", 8}, {"dryRun", true}})).at("warnings").empty());
}

TEST_CASE("each look picker edit is one undo step", "[looks][look-picker-tool][api][undo][adr3391]") {
    Rig rig("undo");
    ui::EditHistory history;
    const auto edit = [&](const char* tool, const json& args) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        rig.ok(tool, args);
        history.push(capture.finish(rig.engine, tool));
    };
    edit("look_picker.set", light());
    edit("look_picker.save_favourite", {{"favourite", "dusk"}});
    edit("look_picker.remove", {{"name", "main"}});
    REQUIRE(history.undoSize() == 3);
    CHECK(rig.engine.lookPickers().empty());
    REQUIRE(history.undo(rig.engine).ok());
    REQUIRE(rig.engine.lookPickers().spec("main") != nullptr);
    CHECK(rig.engine.lookPickers().spec("main")->favourites.size() == 1);
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.lookPickers().spec("main")->favourites.empty());
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.lookPickers().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.engine.lookPickers().spec("main") != nullptr);
}

TEST_CASE("look_picker.control plays a picker and changes no project", "[looks][look-picker-tool][api][adr3392]") {
    Rig rig("control");
    rig.ok("look_picker.set", light());
    rig.ok("look_picker.save_favourite", {{"favourite", "blaze"}, {"look", {{"sun", "bright"}, {"turn", 0.9}}}});
    double t = 0.0;
    const auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            t += 1.0 / 60.0;
            rig.engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        }
    };
    run(3);
    const json before = rig.engine.projectBlock("lookPickers");
    CHECK(rig.now().at("look").at("sun") == "day");

    rig.ok("look_picker.control", {{"action", "favourite"}, {"favourite", "blaze"}});
    run(3);
    CHECK(rig.now().at("look").at("sun") == "bright");
    CHECK(rig.engine.params().find(kSun)->finalComponent(0) == Approx(2.0f));
    CHECK(rig.engine.params().find(kSun)->baseComponent(0) != Approx(2.0f)); // only what shows

    rig.ok("look_picker.control", {{"action", "lock"}, {"slot", "sun"}});
    const json was = rig.now().at("look");
    rig.ok("look_picker.control", {{"action", "next"}});
    run(3);
    CHECK(rig.now().at("look").at("sun") == "bright");
    CHECK(rig.now().at("look") != was); // the other slot moved
    CHECK(rig.now().at("locked") == json::array({"sun"}));
    rig.ok("look_picker.control", {{"action", "unlock"}, {"slot", "sun"}});

    rig.ok("look_picker.control", {{"action", "hold"}});
    run(2);
    CHECK(rig.now().at("hold") == true);
    rig.ok("look_picker.control", {{"action", "release"}});
    run(2);
    CHECK(rig.now().at("hold") == false);
    rig.ok("look_picker.control", {{"action", "forget"}});
    run(2);
    CHECK(rig.now().at("remembered").get<int>() <= 1);

    rig.refused("look_picker.control", {{"action", "favourite"}, {"favourite", "nope"}});
    rig.refused("look_picker.control", {{"action", "lock"}, {"slot", "nope"}});
    rig.refused("look_picker.control", {{"name", "nobody"}, {"action", "next"}});
    CHECK(rig.engine.projectBlock("lookPickers") == before);
}

TEST_CASE("during a show the pickers are played, not edited", "[looks][look-picker-tool][api][live][adr3392]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    REQUIRE(engine.applyProjectBlocks({{"lookPickers", json::array({light()})}}).has_value());
    host.setShowPredicate([] { return true; }, [] { return std::optional<double>(3.0); });
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Mcp, "k", "1"};
    o.policy = api::HostPolicy::Live;
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{{"look_picker.set", {{"name", "main"}, {"minHold", 2.0}}},
                                                                              {"look_picker.save_favourite", {{"name", "main"}}},
                                                                              {"look_picker.remove", {{"name", "main"}}}}) {
        const auto r = (*s)->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
    }
    CHECK((*s)->call("look_picker.control", json{{"action", "next"}}).success);
    CHECK((*s)->call("look_picker.list", json::object()).success);
}
