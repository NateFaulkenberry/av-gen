// ADR-2680..2683: a document refusal teaches the next patch, and `document.schema` answers "what keys does this take".
//
// The owner's five refusals of 13 Dec, one request for "a basic test scene with a light that casts shadows, some clouds
// and volumetric light": each is still refused, and each refusal now carries the key, the place or the example that
// makes the next patch right. Then that suggestion, applied as the model would apply it, succeeds. Everything runs
// through a real api::Session over a real offline app::Engine.

#include "ai/tool_api.hpp"
#include "api/patch_guidance.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "scene/procedural.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <tuple>
#include <filesystem>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name) {
        root = fs::temp_directory_path() / ("avgen_guidance_" + name + "_" + std::to_string(getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "work");
        root = fs::weakly_canonical(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root / "work"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", "guidance/"}, {"scene", "empty"}});
        // An environment to patch into (the empty scene may not write one).
        ok("document.patch", json{{"document", "scene"},
                                  {"patch", json::array({{{"op", "add"}, {"path", "/environment"},
                                                          {"value", {{"volumeDensity", 0.001}}}}})}});
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult ok(const std::string& tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : std::string("ok")) << "\n" << args.dump().substr(0, 2000));
        REQUIRE(r.success);
        return r;
    }
    api::CallResult patch(const std::string& path, const json& value, bool dryRun = false) {
        json args{{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", path}, {"value", value}}})}};
        if (dryRun) {
            args["dryRun"] = true;
        }
        return s->call("document.patch", args);
    }
    json scene() { return ok("document.get", json{{"document", "scene"}}).result.at("content"); }
    // The refusal's first finding; the call must have been refused.
    json refusal(const api::CallResult& r) {
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error);
        CHECK(ai::toolErrorCodeName(r.error->code) == std::string("INVALID_ARGUMENTS"));
        INFO(r.error->message);
        REQUIRE(r.error->details.contains("findings"));
        return r.error->details.at("findings").at(0);
    }
};

bool has(const json& list, const std::string& v) { return std::find(list.begin(), list.end(), json(v)) != list.end(); }

const json kLobes = json::array({json{{"c", {0.0, 40.0, -120.0}}, {"r", 20.0}}});

} // namespace

TEST_CASE("Owner case 1: castShadow on a light is refused with didYouMean castsShadow, and the suggestion applies",
          "[api][documents][guidance][adr2680]") {
    Rig rig("castshadow");
    const json bad = {{"name", "key"}, {"type", "directional"}, {"castShadow", true}};
    const json f = rig.refusal(rig.patch("/lights", json::array({bad})));
    CHECK(f.at("code") == "scene.unknownKey");
    CHECK(f.at("pointer") == "/lights/0/castShadow");
    REQUIRE_FALSE(f.at("didYouMean").empty());
    CHECK(f.at("didYouMean").at(0) == "castsShadow");
    CHECK(has(f.at("validKeys"), "castsShadow"));
    const std::string m = f.at("message").get<std::string>();
    CHECK(m.find("Did you mean 'castsShadow'") != std::string::npos);
    CHECK(m.find("document.schema {pointer: \"/lights/*\"}") != std::string::npos);
    CHECK(f.at("example").at("pointer") == "/lights/0");
    CHECK(f.at("example").at("value").at("castsShadow") == true);

    json fixed = bad;
    fixed.erase("castShadow");
    fixed[f.at("didYouMean").at(0).get<std::string>()] = true;
    REQUIRE(rig.patch("/lights", json::array({fixed})).success);
    CHECK(rig.scene().at("lights").at(0).at("castsShadow") == true);
}

TEST_CASE("Owner cases 2 and 3: clouds under environment or sky are refused with where clouds live",
          "[api][documents][guidance][adr2680]") {
    Rig rig("cloudsplace");
    for (const auto& [path, value, pointer] : std::vector<std::tuple<std::string, json, std::string>>{
             {"/environment/clouds", json{{"lobes", kLobes}}, "/environment/clouds"},
             {"/environment/sky", json{{"clouds", {{"lobes", kLobes}}}}, "/environment/sky/clouds"},
         }) {
        INFO(path);
        const json f = rig.refusal(rig.patch(path, value));
        CHECK(f.at("code") == "scene.unknownKey");
        CHECK(f.at("pointer") == pointer);
        REQUIRE_FALSE(f.at("elsewhere").empty());
        CHECK(f.at("elsewhere").at(0) == "/clouds");
        CHECK(f.at("message").get<std::string>().find("'clouds' is read at /clouds, not here") != std::string::npos);
        CHECK(f.at("example").at("pointer") == "/clouds"); // the block it belongs to, not the one it was put in
        CHECK(f.at("example").at("value").contains("lobes"));
    }
    // Applied: the same block at the pointer the refusal named.
    REQUIRE(rig.patch("/clouds", json{{"lobes", kLobes}}).success);
    CHECK(rig.scene().contains("clouds"));
}

TEST_CASE("Owner case 4: clouds without lobes is a loader refusal that carries the shape and a minimal example",
          "[api][documents][guidance][adr2680]") {
    Rig rig("cloudslobes");
    for (const bool dryRun : {true, false}) {
        INFO("dryRun " << dryRun);
        const auto r = rig.patch("/clouds", json::object(), dryRun);
        const json f = rig.refusal(r);
        CHECK(f.at("code") == "scene.parse");
        CHECK(f.at("pointer") == "/clouds");
        CHECK(r.error->details.at("pointer") == "/clouds");
        const std::string m = f.at("message").get<std::string>();
        CHECK(m.starts_with("clouds: 'lobes' (a lobes file path, or an array) is required unless there is a 'sea'."));
        CHECK(m.find("scene file ''") == std::string::npos);
        CHECK(m.find("A minimal example at /clouds:") != std::string::npos);
        CHECK(f.at("shape").get<std::string>().find("\"c\": [x, y, z]") != std::string::npos);
        CHECK(f.at("example").at("pointer") == "/clouds");
        CHECK(f.at("example").at("value").contains("lobes"));
    }
    const json f = rig.refusal(rig.patch("/clouds", json::object()));
    REQUIRE(rig.patch(f.at("example").at("pointer").get<std::string>(), f.at("example").at("value")).success);
}

TEST_CASE("Owner case 5: a lobe without c and r is a loader refusal with the lobe's shape and a clouds example",
          "[api][documents][guidance][adr2680]") {
    Rig rig("lobecr");
    const json bad = {{"lobes", json::array({json{{"center", {0, 40, -120}}, {"radius", 20}}})}};
    const json f = rig.refusal(rig.patch("/clouds", bad));
    CHECK(f.at("code") == "scene.parse");
    CHECK(f.at("pointer") == "/clouds/lobes");
    const std::string m = f.at("message").get<std::string>();
    CHECK(m.starts_with("clouds: a lobe needs 'c' (centre) and 'r' (radius)."));
    CHECK(f.at("shape").get<std::string>().find("`c` (centre, [x, y, z] in metres) and `r`") != std::string::npos);
    // The example is the whole block, so it applies where the refused patch was going.
    CHECK(f.at("example").at("pointer") == "/clouds");
    REQUIRE(rig.patch(f.at("example").at("pointer").get<std::string>(), f.at("example").at("value")).success);
}

TEST_CASE("Owner case 6: /volumetric is refused with each light's volumetric and environment.volumetricLight",
          "[api][documents][guidance][adr2680]") {
    Rig rig("volumetric");
    const json f = rig.refusal(rig.patch("/volumetric", json{{"enabled", true}}));
    CHECK(f.at("code") == "scene.unknownKey");
    CHECK(f.at("pointer") == "/volumetric");
    CHECK(f.at("didYouMean").empty());
    CHECK(f.at("elsewhere").at(0) == "/lights/*/volumetric");
    CHECK(has(f.at("elsewhere"), "/environment/volumetricLight"));
    const std::string m = f.at("message").get<std::string>();
    CHECK(m.find("'volumetric' is not a key the engine reads at the scene's top level.") == 0);
    INFO(m);
    CHECK(m.find("'volumetric' is read at /lights/*/volumetric") != std::string::npos);
    CHECK(f.at("example").at("pointer") == "/environment/volumetricLight");
    REQUIRE(rig.patch(f.at("example").at("pointer").get<std::string>(), f.at("example").at("value")).success);
    CHECK(rig.scene().at("environment").at("volumetricLight").at("enabled") == true);
}

TEST_CASE("A key with nothing near it lists the object's valid keys, bounded; advice is deterministic",
          "[api][documents][guidance][adr2680]") {
    Rig rig("validkeys");
    const auto first = rig.patch("/lights", json::array({json{{"name", "k"}, {"zzqx", 1}}}));
    const json f = rig.refusal(first);
    CHECK(f.at("didYouMean").empty());
    CHECK(f.at("elsewhere").empty());
    CHECK(has(f.at("validKeys"), "castsShadow"));
    CHECK(f.at("validKeys").size() <= api::kMaxValidKeys);
    CHECK(f.at("message").get<std::string>().find("The keys here: angularRadius, castsShadow,") != std::string::npos);
    // The environment has more keys than the bound.
    const json e = rig.refusal(rig.patch("/environment/zzqx", 1));
    CHECK(e.at("validKeys").size() == api::kMaxValidKeys);
    CHECK(e.at("validKeysTruncated") == true);
    // The same refusal twice is the same finding, byte for byte.
    const auto second = rig.patch("/lights", json::array({json{{"name", "k"}, {"zzqx", 1}}}));
    CHECK(first.error->details.dump() == second.error->details.dump());
}

TEST_CASE("document.validate carries the same advice for an unknown key", "[api][documents][guidance][adr2680]") {
    Rig rig("validate");
    json doc = rig.scene();
    doc["lights"] = json::array({json{{"name", "k"}, {"castShadow", true}}});
    const auto r = rig.ok("document.validate", json{{"document", "scene"}, {"content", doc}});
    bool found = false;
    for (const json& f : r.result.at("findings")) {
        if (f.at("code") == "scene.unknownKey" && f.at("pointer") == "/lights/0/castShadow") {
            found = true;
            CHECK(f.at("didYouMean").at(0) == "castsShadow");
        }
    }
    CHECK(found);
}

namespace {

std::vector<std::string> unknownKeysOf(Rig& rig, const json& scene) {
    std::vector<std::string> out;
    const auto r = rig.ok("document.validate", json{{"document", "scene"}, {"content", scene}});
    for (const json& f : r.result.at("findings")) {
        if (f.at("code") == "scene.unknownKey") {
            out.push_back(f.at("pointer").get<std::string>());
        }
    }
    return out;
}

} // namespace

// A geometry is written with every kind's settings, whichever kind it is, and read the same way. A box placed once was
// checked against the box's own handful of keys, so a scene the engine had written was full of keys "the engine does not
// read", and any patch that moved such a node (the removal of an earlier one) was refused.
TEST_CASE("Every key the engine writes for a geometry is one it says it reads", "[api][documents][guidance][patch-known-keys]") {
    Rig rig("written");
    json scene = rig.scene();
    json nodes = json::array();
    const auto add = [&](json geometry) {
        geometry["source"]["kind"] = "box"; // the kinds whose keys are listed
        geometry["distribution"]["kind"] = "single";
        nodes.push_back(json{{"name", "n" + std::to_string(nodes.size())}, {"kind", "procedural"}, {"procedural", geometry}});
    };
    for (const scene::PrimitiveKind k : scene::allPrimitiveKinds()) {
        scene::ProceduralGeometry g;
        g.source.kind = k;
        add(g.toJson());
    }
    for (const scene::DistributionKind k : scene::allDistributionKinds()) {
        scene::ProceduralGeometry g;
        g.distribution.kind = k;
        add(g.toJson());
    }
    scene::ProceduralGeometry glossy;
    glossy.material.thinFilm.thickness = 400.0f;
    glossy.material.anisotropy.strength = 0.5f;
    glossy.material.refraction.strength = 0.5f;
    const json material = glossy.toJson().at("material");
    REQUIRE((material.contains("thinFilm") && material.contains("anisotropy") && material.contains("refraction")));
    add(glossy.toJson());
    scene["nodes"] = nodes;
    CHECK(unknownKeysOf(rig, scene) == std::vector<std::string>{});

    // A key no reader has is still found, in both blocks.
    scene["nodes"][0]["procedural"]["source"]["assett"] = "x";
    scene["nodes"][1]["procedural"]["distribution"]["alignSpline"] = true;
    CHECK(unknownKeysOf(rig, scene) == std::vector<std::string>{"/nodes/0/procedural/source/assett",
                                                                "/nodes/1/procedural/distribution/alignSpline"});
}

TEST_CASE("A node can be removed from before a box placed once", "[api][documents][guidance][patch-known-keys]") {
    Rig rig("shift");
    const auto box = [](const char* name) {
        return json{{"name", name}, {"kind", "procedural"},
                    {"procedural", {{"source", {{"kind", "box"}}}, {"distribution", {{"kind", "single"}}}}}};
    };
    REQUIRE(rig.patch("/nodes", json::array({json{{"name", "first"}, {"kind", "group"}}, box("a"), box("b")})).success);
    const auto removed = rig.s->call("document.patch", json{{"document", "scene"},
                                                            {"patch", json::array({{{"op", "remove"}, {"path", "/nodes/0"}}})}});
    INFO((removed.error ? removed.error->message : std::string("ok")));
    CHECK(removed.success);
    // And a copy of a node as the engine writes it, which is how a scene is read and edited.
    const auto copied = rig.patch("/nodes/-", [&] {
        json n = rig.scene().at("nodes").back();
        n["name"] = "c";
        return n;
    }());
    INFO((copied.error ? copied.error->message : std::string("ok")));
    CHECK(copied.success);
}

// ---- the guide table ------------------------------------------------------------------------------------------------

namespace {

// `value` placed at a writable pointer of `doc`, making missing parents ("-" appends).
void place(json& doc, const std::string& pointer, const json& value) {
    if (pointer.empty()) {
        for (const auto& [k, v] : value.items()) {
            doc[k] = v;
        }
        return;
    }
    json* at = &doc;
    std::size_t i = 1;
    while (true) {
        const std::size_t end = pointer.find('/', i);
        const std::string token = pointer.substr(i, end == std::string::npos ? std::string::npos : end - i);
        const bool last = end == std::string::npos;
        if (token == "-") {
            if (!at->is_array()) {
                *at = json::array();
            }
            at->push_back(last ? value : json::object());
            at = &at->back();
        } else {
            if (!at->is_object()) {
                *at = json::object();
            }
            if (last) {
                (*at)[token] = value;
            }
            at = &(*at)[token];
        }
        if (last) {
            return;
        }
        i = end + 1;
    }
}

} // namespace

TEST_CASE("Every guide's example is a value the engine accepts where the guide puts it", "[api][documents][guidance][adr2681]") {
    Rig rig("tests/fixtures");
    const json base = rig.scene();
    for (const api::BlockGuide& g : api::blockGuides()) {
        INFO("guide " << g.pointer);
        const auto described = rig.ok("document.schema", json{{"pointer", g.pointer}}).result;
        REQUIRE(described.contains("example"));
        json doc = base;
        place(doc, described.at("example").at("pointer").get<std::string>(), described.at("example").at("value"));
        const auto r = rig.ok("document.validate", json{{"document", "scene"}, {"content", doc}});
        INFO(r.result.at("findings").dump(2));
        CHECK(r.result.at("valid") == true);
        for (const json& f : r.result.at("findings")) {
            CHECK(f.at("code") != "scene.unknownKey");
        }
        CHECK(r.result.at("parameters").get<int>() > 0);
    }
}

TEST_CASE("Every guide's loader prefix matches a message the loader writes", "[api][documents][guidance][adr2681]") {
    Rig rig("prefixes");
    // One refusal per guided block, each through the real loader: the advice must name the guide's block.
    for (const auto& [path, value, block] : std::vector<std::tuple<std::string, json, std::string>>{
             {"/clouds", json::object(), "/clouds"},
             {"/clouds", json{{"lobes", json::array({json{{"r", 3}}})}}, "/clouds/lobes"},
             {"/lights", json::array({json{{"type", "point"}}}), "/lights"},
             {"/environment/volumetricLight", 3, "/environment/volumetricLight"},
         }) {
        INFO(path << " " << value.dump());
        const auto r = rig.patch(path, value);
        REQUIRE_FALSE(r.success);
        const json f = r.error->details.at("findings").at(0);
        if (f.at("code") == "scene.parse") {
            CHECK(f.at("pointer") == block);
            CHECK(f.contains("example"));
        } else {
            CHECK(f.at("code").get<std::string>().starts_with("schema.")); // the schema caught it first
        }
    }
}

// ---- document.schema ------------------------------------------------------------------------------------------------

TEST_CASE("document.schema describes a light, clouds, their lobes and volumetric light, with defaults and examples",
          "[api][documents][guidance][adr2681]") {
    Rig rig("lookup");
    const auto keyOf = [](const json& d, const std::string& k) {
        for (const json& e : d.at("keys")) {
            if (e.at("key") == k) {
                return e;
            }
        }
        FAIL("no key " << k << " in " << d.dump().substr(0, 2000));
        return json();
    };

    SECTION("a light, by index, by star and by its array") {
        for (const std::string p : {"/lights/0", "/lights/*", "/lights"}) {
            INFO(p);
            const json d = rig.ok("document.schema", json{{"pointer", p}}).result;
            CHECK(d.at("pointer") == "/lights/*");
            CHECK(keyOf(d, "castsShadow").at("type") == "boolean");
            CHECK(keyOf(d, "castsShadow").at("default") == false);
            CHECK(keyOf(d, "volumetric").at("default") == 1.0);
            CHECK(keyOf(d, "name").at("required") == true);
            CHECK(keyOf(d, "type").at("enum").size() == 7);
            CHECK(keyOf(d, "direction").at("type") == "number[3]");
            CHECK(d.at("keys").at(0).at("key") == "name"); // required first
            CHECK(d.at("example").at("pointer") == "/lights/-");
            CHECK(d.at("typedBySchema") == true);
        }
        CHECK(rig.ok("document.schema", json{{"pointer", "/lights"}}).result.at("array") == true);
    }
    SECTION("clouds: untyped by the schema, described by the guide and the engine's defaults") {
        const json d = rig.ok("document.schema", json{{"pointer", "/clouds"}}).result;
        CHECK(d.at("typedBySchema") == false);
        CHECK(keyOf(d, "lobes").at("required") == true);
        CHECK(keyOf(d, "extinction").contains("default"));
        CHECK(d.at("example").at("pointer") == "/clouds");
        const json lobes = rig.ok("document.schema", json{{"pointer", "/clouds/lobes"}}).result;
        CHECK(lobes.at("array") == true);
        CHECK(lobes.at("pointer") == "/clouds/lobes/*");
        CHECK(keyOf(lobes, "c").at("required") == true);
        CHECK(keyOf(lobes, "r").at("required") == true);
        CHECK(keyOf(lobes, "soft").at("default").is_number());
        // A key a lobe does not have is refused with the one it meant.
        const auto bad = rig.s->call("document.schema", json{{"pointer", "/clouds/lobes/0/centre"}});
        REQUIRE_FALSE(bad.success);
        CHECK(bad.error->details.at("didYouMean").empty());
        const auto lobz = rig.s->call("document.schema", json{{"pointer", "/clouds/lobess"}});
        REQUIRE_FALSE(lobz.success);
        CHECK(has(lobz.error->details.at("didYouMean"), "lobes"));
    }
    SECTION("volumetric light") {
        const json d = rig.ok("document.schema", json{{"pointer", "/environment/volumetricLight"}}).result;
        CHECK(keyOf(d, "enabled").at("default") == false);
        CHECK(keyOf(d, "distance").at("default") == 200.0);
        CHECK(d.at("summary").get<std::string>().find("volumeDensity") != std::string::npos);
    }
    SECTION("the top level carries a basic test scene") {
        const json d = rig.ok("document.schema", json{{"pointer", ""}}).result;
        CHECK(keyOf(d, "clouds").at("type").get<std::string>().starts_with("object"));
        const json& ex = d.at("example").at("value");
        CHECK(ex.at("lights").at(0).at("castsShadow") == true);
        CHECK(ex.at("environment").at("volumetricLight").at("enabled") == true);
        CHECK(ex.at("clouds").contains("lobes"));
    }
    SECTION("a pointer the document does not have says where the key is read") {
        const auto r = rig.s->call("document.schema", json{{"pointer", "/environment/clouds"}});
        REQUIRE_FALSE(r.success);
        CHECK(ai::toolErrorCodeName(r.error->code) == std::string("NOT_FOUND"));
        CHECK(r.error->details.at("elsewhere").at(0) == "/clouds");
        CHECK(r.error->message.find("'clouds' is read at /clouds, not here") != std::string::npos);
        const auto typo = rig.s->call("document.schema", json{{"pointer", "/lights/*/castShadow"}});
        REQUIRE_FALSE(typo.success);
        CHECK(typo.error->details.at("didYouMean").at(0) == "castsShadow");
    }
    SECTION("the project document too, without guides") {
        const json d = rig.ok("document.schema", json{{"pointer", ""}, {"document", "project"}}).result;
        CHECK_FALSE(d.at("keys").empty());
        CHECK_FALSE(d.contains("example"));
    }
}

TEST_CASE("An unknown material key is not sent to an unrelated block by a loose spelling match",
          "[api][documents][guidance]") {
    // The owner's session, 2026-12-19: a dry run adding procedural/material/bogus was told "Related keys elsewhere:
    // /clouds/bobs" and shown a clouds example. 'bogus' is two edits from 'bobs' and means nothing like it.
    Rig rig("bogus");
    const json node{{"name", "t"},
                    {"kind", "procedural"},
                    {"procedural", {{"source", {{"kind", "box"}, {"size", {1, 1, 1}}}}, {"material", {{"bogus", 1}}}}}};
    const json f = rig.refusal(rig.patch("/nodes/-", node, true));
    CHECK(f.at("code") == "scene.unknownKey");
    CHECK(f.at("pointer") == "/nodes/0/procedural/material/bogus");
    const std::string m = f.at("message").get<std::string>();
    INFO(m);
    CHECK(m.find("bobs") == std::string::npos);
    CHECK(m.find("/clouds") == std::string::npos);
    CHECK_FALSE(has(f.at("elsewhere"), "/clouds/bobs"));
    if (f.contains("example") && f.at("example").is_object()) {
        CHECK(f.at("example").at("pointer").get<std::string>().rfind("/clouds", 0) != 0);
    }
    // What is offered instead: the material's own keys, and where to read them all.
    CHECK_FALSE(f.at("validKeys").empty());
    CHECK(m.find("The keys here:") != std::string::npos);
    CHECK(m.find("document.schema {pointer: \"/nodes/*/procedural/material\"}") != std::string::npos);
}
