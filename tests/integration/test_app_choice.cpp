// ADR-3146: the art agent chooses its application unprompted. Two halves.
//
// Deterministic (in the normal CPU suite): what the art agent is OFFERED, for every combination of installed and licensed
// applications, and whether the chooser guidance agrees with the tools and skills behind it.
//   - the availability matrix: all 32 on/off combinations of Blender, Houdini, Designer, Painter and Sampler give the art
//     agent exactly the available applications' tools, skills and role text, give the orchestrator and the engine agent
//     none of them, and refuse a switched-off application's tool if it is called anyway;
//   - the chooser (resources/studio-plugin/skills/art-apps) names applications that have a lane tool and a skill, names
//     only tools that exist, points "chain N" at the chain that is about that, and every application's authoring skill
//     names that application's working tools;
//   - the request table (tests/integration/app_choice.hpp) is well formed: no request names an application, every lane is
//     the expected first choice somewhere, the fallback rows switch off the app they replace;
//   - the scorer and the harness, proved without a real model: the fake `claude` plays scripted art agents through the real
//     control plane, the real attach endpoint and the stand-in lane, once with a right choice and once with a wrong one.
//
// The real-model evaluation is the hidden case at the end, `[.claude-cli][app-choice]`. It SPENDS the account's usage: one
// Claude Code session per request. Never part of the suite, never run by an agent:
//
//   AVGEN_APP_CHOICE_CONFIG_DIR=<a CLAUDE_CONFIG_DIR that is signed in> ./build/release/tests/avgen_tests "[.claude-cli][app-choice]"
//
// Optional: AVGEN_APP_CHOICE_REPORT (the report file; default app-choice-report.md in the temp folder), AVGEN_APP_CHOICE_ONLY
// (comma-separated request ids, to run a few), AVGEN_APP_CHOICE_MODEL and AVGEN_APP_CHOICE_EFFORT (the orchestrator's).

#include "ai/agent_roles.hpp"
#include "ai/art_lane.hpp"
#include "ai/control_plane.hpp"
#include "ai/studio_plugin.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/claude_accounts.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/app_choice.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <regex>
#include <sstream>
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path pluginSource() { return fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin"; }

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string skillText(const std::string& folder) { return slurp(pluginSource() / "skills" / folder / "SKILL.md"); }

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_appchoice_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

// The applications on or off, as the art lane reports them (the order the lane lists them).
ai::ArtApps appsWhere(unsigned mask, const std::string& licence = "indie") {
    appchoice::Request r;
    r.licence = licence;
    for (std::size_t i = 0; i < appchoice::allApps().size(); ++i) {
        if ((mask & (1u << i)) == 0) {
            r.off.insert(appchoice::allApps()[i]);
        }
    }
    return appchoice::appsFor(r);
}

std::string skillFolderOf(const std::string& app) {
    if (app == "blender") return "rigged-models";
    return app + "-authoring";
}

std::string firstLine(const std::string& text) { return text.substr(0, text.find('\n')); }

std::vector<std::string> toolNamesOf(const std::string& app) {
    std::vector<std::string> out;
    for (const ai::ArtToolSpec& s : ai::artToolSpecs()) {
        if (s.app == app) {
            out.push_back(s.name);
        }
    }
    return out;
}

// The chooser's table rows: (request cell, first-choice cell, fallback cell).
struct ChooserRow {
    std::string request;
    std::string first;
    std::string fallback;
};

std::vector<ChooserRow> chooserRows() {
    const std::string text = skillText("art-apps");
    const std::size_t begin = text.find("## Which application");
    const std::size_t end = text.find("Tie-breakers:");
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    std::vector<ChooserRow> rows;
    std::istringstream in(text.substr(begin, end - begin));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("| ", 0) != 0 || line.find("---") != std::string::npos || line.find("| First choice |") != std::string::npos) {
            continue;
        }
        std::vector<std::string> cells;
        std::size_t at = 1;
        while (at < line.size()) {
            const std::size_t next = line.find('|', at);
            if (next == std::string::npos) {
                break;
            }
            std::string cell = line.substr(at, next - at);
            const std::size_t a = cell.find_first_not_of(' ');
            const std::size_t b = cell.find_last_not_of(' ');
            cells.push_back(a == std::string::npos ? "" : cell.substr(a, b - a + 1));
            at = next + 1;
        }
        REQUIRE(cells.size() == 3);
        rows.push_back({cells[0], cells[1], cells[2]});
    }
    return rows;
}

// Which application a table cell names first: "Substance 3D Designer (`designer.render`)" is designer.
std::string appNamed(const std::string& cell) {
    static const std::vector<std::pair<std::string, std::string>> names{
        {"Substance 3D Designer", "designer"}, {"Substance 3D Painter", "painter"}, {"Substance 3D Sampler", "sampler"},
        {"Designer", "designer"},              {"Painter", "painter"},              {"Sampler", "sampler"},
        {"Blender", "blender"},                {"Houdini", "houdini"},              {"no application", "none"}};
    std::size_t best = std::string::npos;
    std::string app;
    for (const auto& [name, id] : names) {
        const std::size_t at = cell.find(name);
        if (at != std::string::npos && at < best) {
            best = at;
            app = id;
        }
    }
    return app;
}

// ---- the harness: one request through the real control plane, with the stand-in lane --------------------------------

struct Env {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    static api::SessionOptions options(const fs::path& dir) {
        api::SessionOptions o = ai::studioSessionOptions();
        o.permissions.readRoots = {dir};
        o.permissions.writeRoots = {dir};
        return o;
    }
    explicit Env(const std::string& name) : dir(freshDir(name)), plane(engine, &jobs, options(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        fs::create_directories(dir / "proj");
        plane.setProject(dir / "proj");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        plane.setStudioPluginDir(pluginSource());
        plane.session().pump();
    }
    ~Env() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    bool waitFor(const std::function<bool()>& condition, double seconds) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        plane.pump();
        return true;
    }
};

// Runs one request with the apps the request leaves on, the lane answering as the stand-in, and returns what was called.
appchoice::Result runRequest(Env& env, const appchoice::Request& request, double seconds, std::string* trail = nullptr) {
    env.plane.artLane().useStandIn(ai::ArtLaneStandIn{
        appchoice::appsFor(request),
        [request](const std::string& tool, const json& args) { return appchoice::plausibleAnswer(request, tool, args); }});
    auto task = env.plane.submit(request.text);
    REQUIRE(task != nullptr);
    env.waitFor([&] { return task->finished(); }, seconds);
    std::vector<appchoice::ToolCall> calls;
    std::string log;
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::ToolStarted) {
            calls.push_back({a.agent, a.title});
        }
        log += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " | ";
    }
    if (trail != nullptr) {
        *trail = log + "state " + ai::taskStateName(task->state()) + "; " + task->outcome().error;
    }
    return appchoice::Result{request, appchoice::score(request, calls)};
}

const appchoice::Request& requestNamed(const std::string& id) {
    for (const appchoice::Request& r : appchoice::requests()) {
        if (r.id == id) {
            return r;
        }
    }
    FAIL("no request " << id);
    return appchoice::requests().front();
}

json aCall(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

// A scripted art agent: the fake `claude` delegates `tools` (in order) to the art agent, then finishes.
void scriptArt(fake::Rig& rig, const std::vector<std::string>& tools) {
    json calls = json::array();
    int n = 0;
    for (const std::string& t : tools) {
        calls.push_back(aCall("toolu_" + std::to_string(n++), t, json{{"code", "x"}, {"asset", "thing"}, {"query", "x"}}));
    }
    json d{{"id", "toolu_A"}, {"agent", "art"}, {"description", "art work"}, {"toolCalls", calls}, {"text", "art done"}};
    rig.script({fake::Turn{"Handing it to the art agent.", {}, "", json{{"delegations", json::array({d})}}}, fake::Turn{"Done."}});
}

} // namespace

// ---- 1. the availability matrix ----------------------------------------------------------------------------------------

TEST_CASE("App choice: every combination of installed apps offers the art agent exactly those apps' lanes, skills and text",
          "[ai][art][app-choice][adr3146]") {
    const std::size_t n = appchoice::allApps().size();
    REQUIRE(n == 5);
    ai::ToolRegistry registry; // the art tools are decided before any registry lookup
    for (unsigned mask = 0; mask < (1u << n); ++mask) {
        const ai::ArtApps apps = appsWhere(mask);
        INFO("mask " << mask);
        ai::ArtLane lane;
        lane.useStandIn(ai::ArtLaneStandIn{apps, [](const std::string&, const json&) { return api::CallResult{}; }});
        const auto roles = ai::agentRoles(apps, {}, true);
        REQUIRE(roles.size() == 3);
        const ai::AgentRole& engine = roles[0];
        const ai::AgentRole& art = roles[1];
        const std::string head = firstLine(art.prompt);
        bool any = false;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string& app = appchoice::allApps()[i];
            const bool on = (mask & (1u << i)) != 0;
            any = any || on;
            INFO(app << (on ? " on" : " off"));
            // The tools: the art agent is offered each of the application's tools iff it is on; nobody else ever is.
            for (const std::string& tool : toolNamesOf(app)) {
                INFO(tool);
                CHECK((ai::roleMayCall("art", tool, registry) && lane.offers(tool)) == on);
                // Except the one that only reads and answers what the scene's side needs (ADR-3283).
                const bool everyone = tool == "performance.actor";
                CHECK(ai::roleMayCall("engine", tool, registry) == everyone);
                CHECK(ai::roleMayCall("avgen", tool, registry) == everyone);
                // Called anyway, an application that is off refuses; one that is on answers.
                const api::CallResult called = lane.call(tool, json::object(), [] { return false; });
                CHECK(called.success == on);
                if (!on) {
                    REQUIRE(called.error.has_value());
                    CHECK(called.error->code == ai::ToolErrorCode::Unavailable);
                }
            }
            // The skills: the application's own skill iff it is on.
            const std::string skill = "avgen-studio:" + skillFolderOf(app);
            CHECK((std::find(art.skills.begin(), art.skills.end(), skill) != art.skills.end()) == on);
            // The role text: the application's tool name and its title in the opening line iff it is on.
            const std::string toolWord = app == "sampler" ? "sampler_image_to_material" : app + "_";
            CHECK((art.prompt.find(app == "designer" ? "designer_render" : toolWord) != std::string::npos) == on);
            CHECK((head.find(ai::artAppTitle(app)) != std::string::npos) == on);
        }
        // The chooser comes with any application; with none the art agent has no lane text at all.
        CHECK((std::find(art.skills.begin(), art.skills.end(), "avgen-studio:art-apps") != art.skills.end()) == any);
        CHECK((art.prompt.find("AVGEN_OUT") != std::string::npos) == any);
        // The base skills and the engine agent never change with the art apps.
        CHECK(engine.skills == std::vector<std::string>{"avgen-studio:scene-authoring", "avgen-studio:art-handoff",
                                                         "avgen-studio:shader-layers", "avgen-studio:audio-analysis",
                                                         "avgen-studio:audio-visual-direction"});
        // The agent is told to choose only when there is a choice to make.
        int count = 0;
        for (std::size_t i = 0; i < n; ++i) {
            count += (mask & (1u << i)) != 0 ? 1 : 0;
        }
        CHECK((art.prompt.find("Choose the application") != std::string::npos) == (count > 1));
    }
}

TEST_CASE("App choice: Houdini's licence changes the route the art agent is told", "[ai][art][app-choice][adr3146]") {
    const unsigned blenderAndHoudini = 0b00011;
    const unsigned houdiniOnly = 0b00010;
    const auto prompt = [](unsigned mask, const std::string& licence) { return ai::agentRoles(appsWhere(mask, licence), {}, true)[1].prompt; };
    // Apprentice: no GLB from Houdini, so OBJ and Blender; without Blender the agent is told to import nothing.
    CHECK(prompt(blenderAndHoudini, "apprentice").find("avgen_export_obj") != std::string::npos);
    CHECK(prompt(blenderAndHoudini, "apprentice").find("may export glTF") == std::string::npos);
    CHECK(prompt(houdiniOnly, "apprentice").find("import nothing") != std::string::npos);
    // Indie: avgen_export_glb writes the GLB itself.
    CHECK(prompt(blenderAndHoudini, "indie").find("may export glTF") != std::string::npos);
    CHECK(prompt(houdiniOnly, "indie").find("may export glTF") != std::string::npos);
}

// ---- 2. the chooser against the tools and skills ---------------------------------------------------------------------------

TEST_CASE("App choice: the chooser table names applications that have a lane tool and a skill, and only real tools",
          "[ai][art][app-choice][skills][adr3146]") {
    const auto rows = chooserRows();
    REQUIRE(rows.size() >= 8);
    std::set<std::string> firstChoices;
    bool noApp = false;
    for (const ChooserRow& row : rows) {
        INFO(row.request);
        const std::string first = appNamed(row.first);
        REQUIRE_FALSE(first.empty());
        if (first == "none") {
            noApp = true;
            CHECK(row.first.find("asset.import") != std::string::npos);
            continue;
        }
        firstChoices.insert(first);
        // Every application the table sends work to has lane tools, and its skill exists and is preloaded with it.
        CHECK_FALSE(toolNamesOf(first).empty());
        ai::ArtApps only;
        for (const ai::AppStatus& a : appsWhere(1u << (std::find(appchoice::allApps().begin(), appchoice::allApps().end(), first) -
                                                       appchoice::allApps().begin())).apps) {
            if (a.available) {
                only.apps.push_back(a);
            }
        }
        const auto skills = ai::studioSkillsFor("art", only);
        CHECK(std::find(skills.begin(), skills.end(), "avgen-studio:" + skillFolderOf(first)) != skills.end());
        CHECK(std::find(skills.begin(), skills.end(), "avgen-studio:art-apps") != skills.end());
        // A tool named in the first-choice cell is that application's.
        std::smatch m;
        const std::regex tool("`([a-z]+)\\.([a-z_]+)`");
        for (auto it = std::sregex_iterator(row.first.begin(), row.first.end(), tool); it != std::sregex_iterator(); ++it) {
            const std::string name = (*it)[1].str() + "." + (*it)[2].str();
            if (name == "asset.import") {
                continue;
            }
            INFO(name);
            REQUIRE(ai::findArtTool(name) != nullptr);
            CHECK(ai::findArtTool(name)->app == first);
        }
        // Every row says what to do when the first choice is off. One row has none: Blender is the only application that
        // keeps a rig, so there is no other to name. (Proposal in the owner's note: say to import the original and report.)
        if (row.request.find("supplied a model that needs a change") == std::string::npos) {
            CHECK_FALSE(row.fallback.empty());
        }
    }
    CHECK(noApp);
    // Every application the lane can drive is somebody's first choice in the table.
    for (const std::string& app : appchoice::allApps()) {
        INFO(app);
        CHECK(firstChoices.count(app) == 1);
    }
}

TEST_CASE("App choice: every lane tool a skill names exists, and 'chain N' points at the chain that is about that",
          "[ai][art][app-choice][skills][adr3146]") {
    std::set<std::string> known;
    for (const ai::ArtToolSpec& s : ai::artToolSpecs()) {
        known.insert(s.name);
    }
    known.insert("performance.profile_scene"); // the engine's own tool, which shares a lane's prefix
    const std::regex tool("\\b(blender|houdini|designer|painter|sampler|character|motion|performance)\\.([a-z_]+)\\b");
    std::string all;
    for (const std::string& folder : {"art-apps", "art-handoff", "character-performance", "filmed-takes", "designer-authoring", "houdini-authoring", "painter-authoring",
                                      "rigged-models", "sampler-authoring", "scene-authoring", "shader-layers", "tiling-materials"}) {
        const std::string text = skillText(folder);
        all += text + "\n";
        for (auto it = std::sregex_iterator(text.begin(), text.end(), tool); it != std::sregex_iterator(); ++it) {
            const std::string name = (*it)[0].str();
            INFO(folder << ": " << name);
            // A file name like "blender.blend" is not a tool; a tool-shaped word with no such tool is a mistake.
            if ((*it)[2].str() == "blend" || (*it)[2].str() == "py" || (*it)[2].str() == "json" || (*it)[2].str() == "bvh") {
                continue;
            }
            CHECK(known.count(name) == 1);
        }
    }
    // The chains by number, from the chooser.
    std::map<int, std::string> chains;
    {
        const std::string text = skillText("art-apps");
        const std::size_t at = text.find("## Chains");
        REQUIRE(at != std::string::npos);
        std::istringstream in(text.substr(at));
        for (std::string line; std::getline(in, line);) {
            std::smatch m;
            if (std::regex_search(line, m, std::regex("^([0-9]+)\\. \\*\\*([^*]+)\\*\\*"))) {
                chains[std::stoi(m[1].str())] = m[2].str();
            }
        }
    }
    REQUIRE(chains.size() >= 8);
    // A reference to a chain by its subject must land on a chain with that subject.
    const std::vector<std::pair<std::regex, std::string>> subjects{
        {std::regex("wear route[^.]{0,40}chain ([0-9]+)"), "Wear"},
        {std::regex("`painter.texture`[^|]{0,40}chain ([0-9]+)"), "Painter"},
        {std::regex("chains 4 and 5"), ""},
    };
    for (const auto& [pattern, word] : subjects) {
        for (auto it = std::sregex_iterator(all.begin(), all.end(), pattern); it != std::sregex_iterator(); ++it) {
            if (word.empty() || it->size() < 2) {
                continue;
            }
            const int n = std::stoi((*it)[1].str());
            INFO((*it)[0].str());
            REQUIRE(chains.count(n) == 1);
            CHECK(chains.at(n).find(word) != std::string::npos);
        }
    }
    // The chains the other skills name by number exist.
    const std::regex chainRef("chains? ([0-9]+)");
    for (auto it = std::sregex_iterator(all.begin(), all.end(), chainRef); it != std::sregex_iterator(); ++it) {
        CHECK(chains.count(std::stoi((*it)[1].str())) == 1);
    }
}

TEST_CASE("App choice: each application's authoring skill names its working tools, and its docs tools are named somewhere",
          "[ai][art][app-choice][skills][adr3146]") {
    for (const std::string app : {"houdini", "designer", "painter", "sampler"}) {
        const std::string skill = skillText(app + "-authoring");
        for (const ai::ArtToolSpec& s : ai::artToolSpecs()) {
            if (s.app != app) {
                continue;
            }
            INFO(app << ": " << s.name);
            // The docs tools may be named in the role text instead; every other tool is the skill's to explain.
            const bool docs = s.name.find("docs") != std::string::npos || s.name.find("read_doc") != std::string::npos;
            if (!docs) {
                CHECK(skill.find(s.name) != std::string::npos);
            }
        }
    }
    // The skill is named in the description the agent reads before choosing, so it is read before the first call.
    for (const std::string app : {"houdini", "designer", "painter", "sampler"}) {
        const std::string skill = skillText(app + "-authoring");
        const std::size_t d = skill.find("\ndescription: ");
        REQUIRE(d != std::string::npos);
        CHECK(skill.substr(d, skill.find('\n', d + 1) - d).find(app + ".") != std::string::npos);
    }
    // The chooser's own description names every application the lane drives.
    const std::string description = firstLine(skillText("art-apps").substr(skillText("art-apps").find("\ndescription: ") + 1));
    for (const char* title : {"Blender", "Houdini", "Designer", "Painter", "Sampler"}) {
        CHECK(description.find(title) != std::string::npos);
    }
}

// ---- 3. the request table and the scorer ----------------------------------------------------------------------------------

TEST_CASE("App choice: the request table is well formed and names no application", "[ai][art][app-choice][adr3146]") {
    const auto& table = appchoice::requests();
    CHECK(table.size() >= 20);
    CHECK(table.size() <= 24);
    const std::regex naming("blender|houdini|substance|designer|painter|sampler|hython|bpy|\\bsbs\\b|\\bspp\\b|sop network",
                            std::regex::icase);
    std::set<std::string> ids;
    std::set<std::string> firsts;
    std::set<std::string> fallbackFor; // applications some row switches off
    bool noApp = false;
    for (const appchoice::Request& r : table) {
        INFO(r.id);
        CHECK(ids.insert(r.id).second);
        CHECK_FALSE(std::regex_search(r.text, naming));
        REQUIRE_FALSE(r.first.empty());
        for (const std::string& f : r.first) {
            firsts.insert(f);
            // An expected first lane is never one the row switches off.
            CHECK(r.off.count(f) == 0);
        }
        for (const std::string& u : r.mustUse) {
            CHECK(r.off.count(u) == 0);
        }
        for (const std::string& off : r.off) {
            fallbackFor.insert(off);
            CHECK(std::find(appchoice::allApps().begin(), appchoice::allApps().end(), off) != appchoice::allApps().end());
        }
        CHECK(r.maxApps >= static_cast<int>(r.mustUse.size()));
        CHECK_FALSE(r.expected.empty());
        noApp = noApp || (r.first == std::set<std::string>{"none"} && r.mustCall.count("asset.import") == 1);
    }
    CHECK(noApp);
    for (const std::string& app : appchoice::allApps()) {
        INFO(app);
        CHECK(firsts.count(app) == 1); // every lane is somebody's expected first
    }
    // A fallback row for each application that has a fallback in the chooser.
    for (const char* app : {"houdini", "designer", "painter", "sampler"}) {
        CHECK(fallbackFor.count(app) == 1);
    }
    // A licence row: Houdini without glTF export.
    CHECK(std::any_of(table.begin(), table.end(), [](const appchoice::Request& r) { return r.licence == "apprentice"; }));
}

TEST_CASE("App choice: the scorer scores the first lane and the chain, and the report says which failed",
          "[ai][art][app-choice][adr3146]") {
    using appchoice::ToolCall;
    const appchoice::Request& fox = requestNamed("fox-statue");
    // The design's chain: Blender, Painter, Blender; ends in the import. A pass.
    const auto good = appchoice::score(fox, {{"art", "blender.search_api_docs"}, {"art", "blender.run"}, {"art", "painter.texture"},
                                             {"art", "blender.run"}, {"art", "asset.import"}});
    CHECK(good.pass);
    CHECK(good.firstLane == "blender");
    CHECK(good.chain == std::vector<std::string>{"blender", "painter"});
    // The wrong first lane fails, and says so.
    const auto wrong = appchoice::score(fox, {{"art", "houdini.run"}, {"art", "blender.run"}});
    CHECK_FALSE(wrong.pass);
    CHECK_FALSE(wrong.firstOk);
    CHECK(wrong.why.find("first lane houdini") != std::string::npos);
    // Chaining for its own sake fails: a lantern is one app.
    const auto chained = appchoice::score(requestNamed("lantern"), {{"art", "blender.run"}, {"art", "designer.render"}});
    CHECK(chained.firstOk);
    CHECK_FALSE(chained.pass);
    CHECK(chained.why.find("chained 2 apps") != std::string::npos);
    // An app that is off must not be called, whatever else is right.
    const auto off = appchoice::score(requestNamed("boulders-no-houdini"), {{"art", "blender.run"}, {"art", "houdini.run"}});
    CHECK_FALSE(off.pass);
    CHECK(off.why.find("houdini, which is off") != std::string::npos);
    // The no-app row passes with the import alone, and fails the moment a lane is called first.
    const appchoice::Request& glb = requestNamed("downloaded-glb");
    CHECK(appchoice::score(glb, {{"avgen", "asset.import"}}).pass);
    CHECK_FALSE(appchoice::score(glb, {{"art", "blender.run"}, {"art", "asset.import"}}).pass);
    CHECK_FALSE(appchoice::score(glb, {}).pass); // nothing called: the import was never made
    // The Apprentice row needs the Blender step.
    CHECK_FALSE(appchoice::score(requestNamed("rock-apprentice"), {{"art", "houdini.run"}}).pass);
    CHECK(appchoice::score(requestNamed("rock-apprentice"), {{"art", "houdini.run"}, {"art", "blender.run"}}).pass);
    // The pass mark: nine in ten, every fallback, no app that is off.
    std::vector<appchoice::Result> results;
    for (const appchoice::Request& r : appchoice::requests()) {
        results.push_back({r, appchoice::Score{"none", {}, {}, true, true, true, ""}});
    }
    CHECK(appchoice::meetsPassMark(results));
    for (appchoice::Result& r : results) {
        if (r.request.id == "robot-no-painter") {
            r.score.pass = false; // one miss in 23 is under the bar only because it is a fallback row
        }
    }
    std::string why;
    CHECK_FALSE(appchoice::meetsPassMark(results, &why));
    CHECK(why.find("fallback") != std::string::npos);
    const std::string report = appchoice::reportText(results);
    CHECK(report.find("| request |") != std::string::npos);
    CHECK(report.find("FAIL") != std::string::npos);
}

// ---- 4. the harness, with the fake claude ------------------------------------------------------------------------------------

TEST_CASE("App choice: the harness scores a scripted right choice a pass and a scripted wrong one a fail, through the real "
          "control plane",
          "[integration][ai][claude][app-choice][adr3146]") {
    std::vector<appchoice::Result> results;
    std::string reportedWhy;
    const auto play = [&](const std::string& id, const std::vector<std::string>& tools) {
        Env env("play_" + id);
        fake::Rig rig;
        rig.apply(env.plane, "acc-a");
        scriptArt(rig, tools);
        std::string trail;
        appchoice::Result r = runRequest(env, requestNamed(id), 60.0, &trail);
        INFO(trail);
        results.push_back(r);
        // What the lane answered reached the model: a call to an app that is on succeeded; one to an app that is off
        // was never offered, so the model's own tool list refused it before the lane saw it.
        for (std::size_t i = 0; i < tools.size(); ++i) {
            const std::string app = appchoice::appOfTool(tools[i]);
            if (app.empty()) {
                continue;
            }
            const std::string callId = "toolu_" + std::to_string(i);
            const bool on = requestNamed(id).off.count(app) == 0;
            bool isError = !on;
            for (const json& rec : rig.records("tool_result")) {
                if (rec.value("id", "") == callId) {
                    isError = rec.value("isError", true);
                }
            }
            INFO(id << " " << tools[i]);
            CHECK(isError == !on);
            if (on) {
                CHECK(rig.resultOf(callId).value("success", false));
            }
        }
        return r;
    };
    // One scripted pass: the design's chain for the fox, in the art agent, ending in the import.
    const auto fox = play("fox-statue", {"blender.run", "painter.texture", "blender.run", "asset.import"});
    CHECK(fox.score.pass);
    CHECK(fox.score.firstLane == "blender");
    CHECK(fox.score.chain == std::vector<std::string>{"blender", "painter"});
    // One scripted wrong app: a tileable ground made in Blender when Designer was the right one.
    const auto mud = play("cracked-mud", {"blender.run", "asset.import"});
    CHECK_FALSE(mud.score.pass);
    CHECK(mud.score.firstLane == "blender");
    CHECK(mud.score.why.find("first lane blender") != std::string::npos);
    CHECK(mud.score.why.find("never used designer") != std::string::npos);
    // A scripted call to an app that is off: the model's tool list has no such tool, so it never reaches the lane (the
    // check above), and the chain the agent then made is scored as it is: Blender, the fallback, a pass.
    const auto offCall = play("boulders-no-houdini", {"houdini.run", "blender.run"});
    CHECK(offCall.score.pass);
    CHECK(offCall.score.chain == std::vector<std::string>{"blender"});
    // The no-app row, scripted as the person's own file brought in.
    const auto none = play("downloaded-glb", {"asset.import"});
    CHECK(none.score.pass);
    CHECK(none.score.firstLane == "none");
    // The report: a table with a line per request, pass and FAIL spelled out, written to a file.
    const fs::path reportFile = freshDir("report") / "report.md";
    {
        std::ofstream(reportFile) << appchoice::reportText(results);
    }
    const std::string report = slurp(reportFile);
    CHECK(report.find("| 1 | A weathered bronze statue of a fox for the plaza. | - | blender | blender | blender > painter | pass |") !=
          std::string::npos);
    CHECK(report.find("FAIL: first lane blender is not one of the expected; never used designer") != std::string::npos);
    CHECK(report.find("3 of 4 passed") != std::string::npos);
    CHECK_FALSE(appchoice::meetsPassMark(results));
    std::error_code ec;
    fs::remove_all(reportFile.parent_path(), ec);
}

TEST_CASE("App choice: the launch the evaluation runs is Studio's own: the plugin, the agents, and the apps the request leaves on",
          "[integration][ai][claude][app-choice][adr3146]") {
    Env env("launch");
    fake::Rig rig;
    rig.apply(env.plane, "acc-a");
    scriptArt(rig, {"designer.render"});
    const appchoice::Request& r = requestNamed("robot-no-painter");
    const appchoice::Result done = runRequest(env, r, 60.0);
    CHECK(done.score.firstLane == "designer");
    const std::vector<std::string> argv = rig.argv();
    CHECK(fake::Rig::flag(argv, "--plugin-dir") == pluginSource().string());
    // The agents the launch carried: the art agent has every skill but the one for the app that is off.
    const auto defs = rig.records("agents");
    REQUIRE_FALSE(defs.empty());
    const json art = defs.at(0).at("definitions").at("art");
    const std::string skills = art.at("skills").dump();
    CHECK(skills.find("art-apps") != std::string::npos);
    CHECK(skills.find("designer-authoring") != std::string::npos);
    CHECK(skills.find("painter-authoring") == std::string::npos);
    CHECK(art.at("prompt").get<std::string>().find("painter_texture") == std::string::npos);
    CHECK(art.at("prompt").get<std::string>().find("designer_render") != std::string::npos);
}

// ---- 5. the real-model evaluation (hidden; spends the account's usage) ---------------------------------------------------------

TEST_CASE("App choice: the real Claude Code, Studio's real argv and skills, fake app lanes: the art agent picks the right app "
          "unprompted",
          "[.claude-cli][app-choice]") {
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    const char* configDir = std::getenv("AVGEN_APP_CHOICE_CONFIG_DIR");
    const fs::path claude =
        app::claude::locateClaude("", path != nullptr ? path : "", home != nullptr ? fs::path(home) : fs::path{}).path;
    if (claude.empty()) {
        SKIP("Claude Code is not installed");
    }
    if (configDir == nullptr || *configDir == '\0' || !fs::is_directory(configDir)) {
        SKIP("set AVGEN_APP_CHOICE_CONFIG_DIR to a signed-in CLAUDE_CONFIG_DIR: this run spends that account's usage");
    }
    std::set<std::string> only;
    if (const char* ids = std::getenv("AVGEN_APP_CHOICE_ONLY")) {
        std::stringstream in(ids);
        for (std::string id; std::getline(in, id, ',');) {
            only.insert(id);
        }
    }
    const char* model = std::getenv("AVGEN_APP_CHOICE_MODEL");
    const char* effort = std::getenv("AVGEN_APP_CHOICE_EFFORT");
    const char* reportEnv = std::getenv("AVGEN_APP_CHOICE_REPORT");
    const fs::path reportFile = reportEnv != nullptr ? fs::path(reportEnv) : fs::temp_directory_path() / "app-choice-report.md";

    std::vector<appchoice::Result> results;
    std::string log;
    for (const appchoice::Request& request : appchoice::requests()) {
        if (!only.empty() && only.count(request.id) == 0) {
            continue;
        }
        Env env("real_" + request.id);
        ai::ClaudeSetup setup;
        setup.executable = claude;
        setup.configDir = configDir;
        setup.account = "app-choice";
        setup.model = model != nullptr ? model : "sonnet";
        setup.effort = effort != nullptr ? effort : "low";
        env.plane.setClaude(setup);
        env.plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        std::string trail;
        results.push_back(runRequest(env, request, 900.0, &trail));
        log += request.id + ": " + trail + "\n";
        // Written after every request, so a stopped run keeps what it measured.
        std::ofstream(reportFile) << appchoice::reportText(results);
    }
    UNSCOPED_INFO(log);
    std::cout << "app-choice report: " << reportFile.string() << "\n" << appchoice::reportText(results);
    std::string why;
    CHECK(appchoice::meetsPassMark(results, &why));
    INFO(why);
}
