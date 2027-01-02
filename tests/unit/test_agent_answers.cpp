// What Studio's agents get back from the listings, project.list and the asset refusals, as a real Studio session met
// them (2026-12-19):
//
//   - capability.list answered 104,961 characters, job.list 142,025 and asset.list / asset.search (limit 200) over 60,000.
//     Claude Code saves an answer over its limit to a file and hands the model the path, so each was lost. Every default
//     answer, and every page of the big listings, now fits one reply (api::kMcpAnswerBudgetChars), and anything else
//     over it is cut by the MCP shaper with a warning that says how to ask for less.
//   - project.list refused in Studio ("no folders it may write projects into"): Studio gives its agents no write roots.
//     It now lists the projects in the person's readable folders, read-only.
//   - asset.inspect on an .obj or .fbx said only "not a kind of asset this engine lists"; the recovery now says to
//     convert it to .glb (the art agent can, in Blender).

#include "ai/capabilities.hpp"
#include "ai/control_plane.hpp"
#include "ai/file_access.hpp"
#include "api/jobs.hpp"
#include "api/mcp_shaper.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <set>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Scratch {
    fs::path root;
    Scratch() {
        std::random_device rd;
        root = fs::canonical(fs::temp_directory_path()) / ("avgen-answers-" + std::to_string(rd()));
        fs::create_directories(root);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

// Studio's assistant session as Application::init builds it: the shipped examples and assets readable, no write root.
api::SessionOptions studioLike() {
    api::SessionOptions o = ai::studioSessionOptions();
    o.permissions.readRoots = {fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures", fs::path(AVGEN_SOURCE_DIR) / "assets"};
    return o;
}

std::size_t wireSize(const api::CallResult& r) { return r.toWire().dump().size(); }

} // namespace

TEST_CASE("Studio's agents: every default listing, and every page of one, fits one reply", "[ai][tools][answers]") {
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr, studioLike());
    plane.session().pump(); // this thread is the host thread
    api::Session& s = plane.session();

    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"capability.list", json::object()},
             {"capability.list_tools", json::object()},
             {"asset.list", json{{"source", "builtin"}, {"limit", 200}}},
             {"asset.list", json{{"query", "scene"}, {"source", "builtin"}, {"limit", 200}}},
             {"asset.search", json{{"query", "meshes/"}, {"limit", 200}}},
             {"asset.search", json{{"query", "scene"}, {"limit", 200}}}}) {
        INFO(tool << " " << args.dump());
        const api::CallResult r = s.call(tool, args);
        REQUIRE(r.success);
        CHECK(wireSize(r) <= api::kMcpAnswerBudgetChars);
    }

    SECTION("capability.list names each operation; one domain gives them described") {
        const api::CallResult all = s.call("capability.list");
        REQUIRE(all.success);
        for (const json& d : all.result.at("domains")) {
            CHECK_FALSE(d.contains("operations"));
            INFO(d.at("id").get<std::string>());
            // What a domain is for is how an agent picks one: a new domain needs a line in ai/capabilities.cpp.
            CHECK((d.contains("description") || d.contains("unsupportedReason")));
            for (const char* key : {"reads", "edits"}) {
                for (const json& op : d.value(key, json::array())) {
                    CHECK(op.is_string());
                }
            }
        }
        const api::CallResult one = s.call("capability.list", json{{"domain", "asset"}});
        REQUIRE(one.success);
        CHECK(wireSize(one) <= api::kMcpAnswerBudgetChars);
        REQUIRE_FALSE(one.result.at("domain").at("operations").empty());
        CHECK(one.result.at("domain").at("operations").at(0).contains("description"));
        const api::CallResult none = s.call("capability.list", json{{"domain", "no-such"}});
        CHECK(none.error->code == ai::ToolErrorCode::NotFound);
        CHECK(none.error->recovery.find("asset") != std::string::npos); // it names the domains there are
        for (const char* asked : {"effect", "effects"}) { // effects have no tools; the answer says where to look
            const api::CallResult effects = s.call("capability.list", json{{"domain", asked}});
            REQUIRE(effects.success);
            CHECK(effects.result.at("domain").at("description").get<std::string>().find("document.patch") !=
                  std::string::npos);
        }
    }
    SECTION("asset.list pages: nextOffset continues where the page stopped, and the pages cover every match") {
        const api::CallResult first = s.call("asset.list", json{{"source", "builtin"}, {"limit", 200}});
        REQUIRE(first.success);
        const std::size_t matches = first.result.at("matches").get<std::size_t>();
        REQUIRE(matches > first.result.at("assets").size()); // the shipped assets do not fit one reply
        std::set<std::string> ids;
        json page = first.result;
        int pages = 0;
        while (true) {
            for (const json& a : page.at("assets")) {
                ids.insert(a.at("id").get<std::string>());
            }
            ++pages;
            if (page.at("nextOffset").is_null() || pages > 500) {
                break;
            }
            const api::CallResult next =
                s.call("asset.list", json{{"source", "builtin"}, {"limit", 200}, {"offset", page.at("nextOffset")}});
            REQUIRE(next.success);
            CHECK(wireSize(next) <= api::kMcpAnswerBudgetChars);
            page = next.result;
        }
        CHECK(ids.size() == matches);
    }
    SECTION("job.list: newest first, short lines, a page that fits however many jobs and files there are") {
        json outputs = json::array();
        for (int i = 0; i < 400; ++i) {
            outputs.push_back(json{{"path", "/Users/someone/AV Gen/Forest/renders/seq/frame_" + std::to_string(i) + ".png"},
                                   {"frame", i},
                                   {"bytes", 123456},
                                   {"sha256", std::string(64, 'a')}});
        }
        std::vector<std::string> ids;
        for (int i = 0; i < 60; ++i) {
            const std::string id = s.jobs().create("render.start", "sequence", json{{"range", "0:10"}}, "");
            s.jobs().update(id, [&](api::JobRecord& r) {
                r.state = api::JobState::Succeeded;
                r.outputs = outputs;
                r.result = json{{"outputs", outputs}};
            });
            ids.push_back(id);
        }
        const api::CallResult list = s.call("job.list");
        REQUIRE(list.success);
        CHECK(wireSize(list) <= api::kMcpAnswerBudgetChars);
        CHECK(list.result.at("total") == 60);
        REQUIRE_FALSE(list.result.at("jobs").empty());
        CHECK(list.result.at("jobs").at(0).at("id") == ids.back()); // newest first
        CHECK(list.result.at("jobs").at(0).at("outputCount") == 400);
        CHECK_FALSE(list.result.at("nextOffset").is_null());
        const api::CallResult detail = s.call("job.list", json{{"detail", true}, {"limit", 50}});
        REQUIRE(detail.success);
        CHECK(wireSize(detail) <= api::kMcpAnswerBudgetChars);
        CHECK(detail.result.at("jobs").at(0).contains("request"));
    }
}

TEST_CASE("The list of what AV Gen can do comes in pages when it outgrows one reply", "[ai][tools][answers]") {
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr, studioLike());
    plane.session().pump();
    const json now = ai::capabilityAnswer(plane.session().tools(), engine, "");
    json grown = now; // the same build with sixty more domains
    for (int i = 0; i < 60; ++i) {
        grown.at("domains").push_back({{"id", "later" + std::to_string(i)}, {"title", "Later"}, {"supported", true},
                                       {"description", std::string(200, 'x')}, {"edits", {"later.do", "later.undo"}}});
    }
    REQUIRE(grown.dump().size() > api::kMcpAnswerBudgetChars);
    std::vector<std::string> ids;
    std::size_t offset = 0;
    int pages = 0;
    while (true) {
        REQUIRE(++pages < 10);
        const json page = ai::capabilityPage(grown, offset);
        CHECK(page.dump().size() <= ai::kCapabilityPageChars);
        CHECK(page.contains("features") == (offset == 0));
        REQUIRE_FALSE(page.at("domains").empty());
        for (const json& d : page.at("domains")) {
            ids.push_back(d.at("id").get<std::string>());
        }
        if (page.at("nextOffset").is_null()) {
            CHECK_FALSE(page.contains("moreDomains"));
            break;
        }
        offset = page.at("nextOffset").get<std::size_t>();
        CHECK(offset == ids.size());
        CHECK(page.at("moreDomains").size() + ids.size() == grown.at("domains").size()); // one page names all of them
        CHECK(page.at("moreDomains").at(0) == grown.at("domains").at(offset).at("id"));
    }
    CHECK(pages > 1);
    REQUIRE(ids.size() == grown.at("domains").size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        CHECK(ids[i] == grown.at("domains").at(i).at("id").get<std::string>());
    }
    const json past = ai::capabilityPage(grown, 1000);
    CHECK(past.at("domains").empty());
    CHECK(past.at("nextOffset").is_null());
    const json small = ai::capabilityPage(grown, 0, 10); // a budget nothing fits still moves on
    CHECK(small.at("domains").size() == 1);
    CHECK(small.at("nextOffset") == 1);
}

TEST_CASE("Studio's agents: every read tool's answer to no arguments fits one reply, or the shaper cuts it",
          "[ai][tools][answers][sweep]") {
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr, studioLike());
    plane.session().pump(); // this thread is the host thread
    api::Session& s = plane.session();
    std::vector<std::string> over;
    for (const ai::Tool* tool : s.tools().all()) {
        const ai::ToolDefinition& d = tool->definition;
        if (!d.annotations.readOnly || d.annotations.expensive || (d.annotations.executionClass && *d.annotations.executionClass != ai::ExecutionClass::Read)) {
            continue;
        }
        const api::CallResult r = s.call(d.name, json::object());
        if (r.success && wireSize(r) > api::kMcpAnswerBudgetChars) {
            over.push_back(d.name + " " + std::to_string(wireSize(r)));
        }
        // Whatever it answered, what MCP hands over fits.
        CHECK(api::mcpCallToolResult(r.toWire(), d.inputSchema).at("structuredContent").dump().size() <=
              api::kMcpAnswerBudgetChars + 2000);
    }
    INFO(json(over).dump());
    CHECK(over.empty());
}

TEST_CASE("The MCP shaper never hands over an answer bigger than one reply", "[api][mcp][answers]") {
    api::CallResult big;
    big.result = json{{"items", std::string(api::kMcpAnswerBudgetChars * 3, 'x')}, {"applied", true}, {"total", 7}};
    big.summary = "lots";
    const json schema{{"type", "object"}, {"properties", {{"limit", {{"type", "integer"}}}, {"offset", {{"type", "integer"}}}}}};
    const json shaped = api::mcpCallToolResult(big.toWire(), schema);
    const json& envelope = shaped.at("structuredContent");
    CHECK(envelope.dump().size() <= api::kMcpAnswerBudgetChars);
    CHECK(shaped.at("content").at(0).at("text").get<std::string>().size() <= api::kMcpAnswerBudgetChars + 200);
    CHECK(envelope.at("success") == true); // what the call did is not changed by how much of it is sent
    CHECK(shaped.at("isError") == false);
    // ADR-3420: the first part of the result, its short fields whole.
    CHECK(envelope.at("result").at("applied") == true);
    CHECK(envelope.at("result").at("total") == 7);
    CHECK(envelope.at("result").at("items").get<std::string>().size() > 10'000);
    REQUIRE_FALSE(envelope.at("warnings").empty());
    const json& warning = envelope.at("warnings").back();
    CHECK(warning.at("code") == "ANSWER_TOO_LARGE");
    const std::string message = warning.at("message").get<std::string>();
    CHECK(message.find("limit") != std::string::npos);
    CHECK(message.find("offset") != std::string::npos);
    // A cut answer still says what the call did, and what is missing.
    CHECK(message.find("succeeded") != std::string::npos);
    CHECK(warning.at("leftOut").at(0).at("part") == "/result/items");
    CHECK(warning.at("leftOut").at(0).at("of") == api::kMcpAnswerBudgetChars * 3);
    api::CallResult refused;
    refused.success = false;
    refused.result = nullptr;
    ai::ToolError error;
    error.code = ai::ToolErrorCode::InvalidArguments;
    error.message = "refused";
    error.details = json{{"findings", std::string(api::kMcpAnswerBudgetChars * 3, 'x')}};
    refused.error = error;
    const json refusedEnvelope = api::mcpCallToolResult(refused.toWire(), schema).at("structuredContent");
    CHECK(refusedEnvelope.at("success") == false);
    CHECK(refusedEnvelope.dump().size() <= api::kMcpAnswerBudgetChars);
    CHECK(refusedEnvelope.at("error").at("message") == "refused");
    CHECK(refusedEnvelope.at("warnings").back().at("message").get<std::string>().find("did not succeed") != std::string::npos);
    // An answer that fits is untouched.
    api::CallResult small;
    small.result = json{{"x", 1}};
    CHECK(api::mcpCallToolResult(small.toWire(), schema).at("structuredContent") == small.toWire());
}

TEST_CASE("project.list in Studio: the projects in the readable folders, read-only, never a refusal",
          "[ai][tools][project][answers]") {
    Scratch t;
    const fs::path home = t.root / "home";
    const fs::path library = home / "Documents" / "AV Gen";
    put(library / "Neon Dreams" / "Neon Dreams.json", "{}");
    put(library / "Glowmere" / "Glowmere.json", "{}");
    put(library / "Not A Project" / "notes.txt", "x");
    put(home / "Desktop" / "Forest" / "Forest.json", "{}");
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr);
    plane.session().pump(); // this thread is the host thread
    ai::FileAccessEnv env{home, home, t.root / "prefs", t.root / "tmp"};
    fs::create_directories(env.prefsDir);
    plane.setReadableFolders({"~/Desktop", "~/Documents/AV Gen"}, env);

    const api::CallResult r = plane.session().call("project.list");
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("projects") == json::array({"Forest", "Glowmere", "Neon Dreams"}));
    CHECK(r.result.at("writable") == json::array({false, false, false}));
    CHECK(r.result.at("files").at(2) == (library / "Neon Dreams" / "Neon Dreams.json").string());
    CHECK(r.result.at("root").is_null());
    CHECK(r.result.at("readOnlyRoots") == json::array({(home / "Desktop").string(), library.string()}));
    // Listing is no way in: another project may be looked at and copied from (ADR-3192), never opened from here.
    const api::CallResult open = plane.session().call("project.open", json{{"path", (library / "Neon Dreams" / "Neon Dreams.json").string()}});
    REQUIRE_FALSE(open.success);
    REQUIRE(open.error);
    CHECK(open.error->code == ai::ToolErrorCode::PermissionDenied);

    SECTION("no readable folders: an empty list, still not a refusal") {
        plane.setReadableFolders({}, env);
        const api::CallResult none = plane.session().call("project.list");
        REQUIRE(none.success);
        CHECK(none.result.at("projects").empty());
    }
}

TEST_CASE("A model AV Gen cannot load: the refusal says to convert it to .glb", "[ai][tools][assets][answers]") {
    Scratch t;
    put(t.root / "refs" / "BigTree.obj", "o tree\nv 0 0 0\n");
    put(t.root / "refs" / "AnimatedUnicorn" / "unicorn.fbx", "Kaydara FBX Binary");
    put(t.root / "refs" / "notes.xyz", "x");
    app::Engine engine(app::EngineMode::Offline);
    api::SessionOptions o = ai::studioSessionOptions();
    o.permissions.readRoots = {t.root / "refs"};
    ai::ControlPlane plane(engine, nullptr, o);
    plane.session().pump(); // this thread is the host thread
    for (const fs::path file : {t.root / "refs" / "BigTree.obj", t.root / "refs" / "AnimatedUnicorn" / "unicorn.fbx"}) {
        for (const char* tool : {"asset.inspect", "asset.get"}) {
            INFO(tool << " " << file);
            const api::CallResult r = plane.session().call(tool, json{{"id", file.string()}});
            REQUIRE_FALSE(r.success);
            REQUIRE(r.error.has_value());
            CHECK(r.error->code == ai::ToolErrorCode::Unsupported);
            CHECK(r.error->recovery.find(".glb") != std::string::npos);
            CHECK(r.error->recovery.find("Blender") != std::string::npos);
        }
    }
    // Any other unknown kind keeps the general recovery.
    const api::CallResult other = plane.session().call("asset.get", json{{"id", (t.root / "refs" / "notes.xyz").string()}});
    REQUIRE(other.error.has_value());
    CHECK(other.error->recovery.find("Blender") == std::string::npos);
}
