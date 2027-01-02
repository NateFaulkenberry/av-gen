// ADR-3371: the reviewer (an agent that looks at the pictures and changes nothing), the list of what the person has
// approved, picture.crop, and where a reviewer's own pictures may go.

#include "ai/agent_roles.hpp"
#include "ai/approval_tools.hpp"
#include "ai/context.hpp"
#include "ai/studio_plugin.hpp"
#include "api/describe.hpp"
#include "api/picture_tools.hpp"
#include "api/session.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "assets/video_writer.hpp"
#include "params/approved_list.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_decision_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_reviewer_" + name + "_" + std::to_string(::getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root / "work");
        s = session(api::ClientKind::StudioAgent);
        const auto r = s->call("project.create", json{{"path", "show/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::weakly_canonical(fs::path(r.result.at("folder").get<std::string>()));
        project = fs::path(r.result.at("file").get<std::string>());
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    std::unique_ptr<api::Session> session(api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.permissions.writeRoots = {root / "work"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        (*made)->pump();
        return std::move(*made);
    }
    api::CallResult call(const char* tool, json args = json::object(), const api::CallOptions& o = {}) {
        return s->call(tool, std::move(args), o);
    }
    static api::CallOptions as(const char* role) {
        api::CallOptions o;
        o.actor = api::Actor{role, ""};
        return o;
    }
    json state() { return call("project.get_state").result; }
    json saved() { return json::parse(slurp(project)); }
};

const ai::AgentRole* roleNamed(const std::vector<ai::AgentRole>& roles, std::string_view name) {
    const auto it = std::ranges::find(roles, name, &ai::AgentRole::name);
    return it == roles.end() ? nullptr : &*it;
}

// 4 x 2: red, green, blue, white over black, black, black, black.
void smallPicture(const fs::path& at) {
    const std::vector<std::uint8_t> px{255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255,
                                       0,   0, 0, 255, 0, 0,   0, 255, 0, 0, 0,   255, 0,   0,   0,   255};
    fs::create_directories(at.parent_path());
    REQUIRE(assets::writePng(at, 4, 2, px).has_value());
}

} // namespace

// ---- the role --------------------------------------------------------------------------------------------------------

TEST_CASE("the reviewer is a third agent, on by default, after the engine and art agents", "[ai][reviewer][adr3371]") {
    const auto roles = ai::agentRoles(ai::ArtApps{}, {}, true);
    REQUIRE(roles.size() == 3);
    CHECK(roles[0].name == "engine");
    CHECK(roles[1].name == "art");
    CHECK(roles[2].name == "reviewer");
    CHECK(roles[2].model == "opus");
    CHECK(roles[2].effort == "high");
    CHECK(roles[2].server() == "avgen-reviewer");
    CHECK(roles[2].skills.empty()); // its method is its prompt: it needs none of the makers' skills
    ai::AgentPlan plan;
    plan.reviewer.enabled = false;
    CHECK(ai::agentRoles(ai::ArtApps{}, plan).size() == 2);
    plan.reviewer = {true, "sonnet", "low"};
    const auto changed = ai::agentRoles(ai::ArtApps{}, plan);
    REQUIRE(roleNamed(changed, "reviewer") != nullptr);
    CHECK(roleNamed(changed, "reviewer")->model == "sonnet");
    CHECK(roleNamed(changed, "reviewer")->effort == "low");
}

TEST_CASE("the reviewer may call its own short list of tools and nothing else", "[ai][reviewer][adr3371][security]") {
    const ai::ToolRegistry tools = api::makeCatalogueRegistry();
    // Every tool there is: one added later is closed to the reviewer until it is put here on purpose.
    const std::set<std::string> expected{
        "project.get_state", "scene.get_summary", "scene.find_nodes", "scene.get_node", "camera.get", "environment.get",
        "lighting.list", "material.list", "sequence.get_state", "sequencer.get_state", "render.probe", "asset.list", "asset.get",
        "document.read", "output.list", "job.status", "job.wait", "render.capture", "picture.crop", "footage.look",
        "session.read_answer"}; // ADR-3420: the rest of a long answer it was sent, or of a job it may already read
    std::set<std::string> allowed;
    for (const ai::Tool* tool : tools.all()) {
        if (ai::roleMayCall("reviewer", tool->definition.name, tools)) {
            allowed.insert(tool->definition.name);
            CHECK_FALSE(tool->definition.annotations.mutatesProject);
        }
    }
    CHECK(allowed == expected);
    for (const char* never : {"blender.run", "performance.actor", "project.save", "project.changes", "transaction.begin", "no.such_tool"}) {
        INFO(never);
        CHECK_FALSE(ai::roleMayCall("reviewer", never, tools));
    }
}

TEST_CASE("the reviewer reads the project's files and has no web, search in files, or writing", "[ai][reviewer][adr3371][security]") {
    const auto roles = ai::agentRoles(ai::ArtApps{});
    const std::map<std::string, std::string> tickets{{"engine", "a"}, {"art", "b"}, {"reviewer", "c"}};
    const json file = json::parse(ai::agentsFileText(roles, "/app/avgen", {"mcp", "--attach"}, "/run/s", tickets, "guard-command"));
    REQUIRE(file.contains("reviewer"));
    const json& r = file.at("reviewer");
    CHECK(r.at("tools") == json::array({"mcp__avgen-reviewer__*", "Read", "Glob"}));
    CHECK(r.at("background") == true);
    CHECK(r.at("mcpServers")[0].at("avgen-reviewer").at("env").at("AVGEN_ATTACH_TICKET") == "c");
    // Held to the project folder, as the art agent is.
    REQUIRE(r.contains("hooks"));
    CHECK(r.at("hooks") == file.at("art").at("hooks"));
}

TEST_CASE("the reviewer is told how to look, and in whose words nothing is explained away", "[ai][reviewer][adr3371][text]") {
    const auto roles = ai::agentRoles(ai::ArtApps{});
    const ai::AgentRole* r = roleNamed(roles, "reviewer");
    REQUIRE(r != nullptr);
    const std::string& p = r->prompt;
    for (const char* says : {"whole picture first", "picture.crop", "every distinct thing", "stranger", "every view", "pass through",
                             "consecutive frames", "Motion not checked", "At most 5", "approved", "Approved earlier",
                             "PASS", "NOT YET", "references", "flows, scrolls or loops", "evenly spaced frames",
                             "at least 5 to 6 seconds", "travels or comes back", "Flow not checked",
                             // the motion check
                             "footage.look", "contact sheet of frames far apart is not a motion check", "every frame in turn",
                             "camera passes close", "fade in, sharpen or pop", "parts the fixes touched", "a moving shot whose clip you did not check is NOT YET",
                             // what is listed and what decides
                             "Must fix", "at most 5", "say how many", "Small things", "empty is PASS",
                             "Outside the request", "A SECOND LOOK", "Do not hunt for new faults"}) {
        INFO(says);
        CHECK(p.find(says) != std::string::npos);
    }
    for (const char* gone : {"At most 20", "When you are not sure", "What is wrong, worst first"}) {
        INFO(gone);
        CHECK(p.find(gone) == std::string::npos);
    }
    // No developer wording for a person or an agent to meet, in this text or the orchestrator's.
    const std::string orchestrator = ai::delegationRoleText(roles, 2);
    for (const std::string* text : {&p, &r->description, &orchestrator}) {
        CHECK_FALSE(std::regex_search(*text, std::regex("ADR|[a-z]+_logic|\\.cpp")));
    }
}

TEST_CASE("the orchestrator is told when to have a review, what to leave out, and when to stop", "[ai][reviewer][adr3371][text]") {
    const std::string on = ai::delegationRoleText(ai::agentRoles(ai::ArtApps{}), 2);
    for (const char* says : {"REVIEW", "Do not tell it what was changed", "no longer lists it", "second review", "Must fix",
                             "Small things", "second look", "word for word", "Two rounds, then the person", "No third review",
                             "ask before anyone fixes", "give the clip", "record with project.approve", "nothing more about that",
                             "since that review was not independently checked",
                             "whole camera path", "project.approve", "No review is needed", "flows, scrolls or loops",
                             "at least 6 seconds", "evenly spaced frames"}) {
        INFO(says);
        CHECK(on.find(says) != std::string::npos);
    }
    // Switched off: not one word about it, except that nobody else has looked.
    ai::AgentPlan plan;
    plan.reviewer.enabled = false;
    const std::string off = ai::delegationRoleText(ai::agentRoles(ai::ArtApps{}, plan), 2);
    CHECK(off.find("`reviewer`") == std::string::npos);
    CHECK(off.find("second review") == std::string::npos);
    CHECK(off.find("project.approve") != std::string::npos); // what the person approves is still kept
}

TEST_CASE("an approval never locks a thing: every role is told the person's newest request wins, and to say what it left alone",
          "[ai][approved][adr3371][text]") {
    ai::AgentPlan noReviewer;
    noReviewer.reviewer.enabled = false;
    ai::AgentPlan nobody = noReviewer;
    nobody.engine.enabled = false;
    nobody.art.enabled = false;
    // The orchestrator, whichever agents are on: it has this from the text that never goes away.
    const std::string always = ai::claudeRoleText();
    for (const char* says : {"never locks", "newest request always wins", "at the start of your reply", "when they approved it",
                             "replaces that approval", "project.withdraw_approval", "not approved until they say so",
                             "do not ask for permission again", "by name", "change those too", "shared material", "Pass it on"}) {
        INFO(says);
        CHECK(always.find(says) != std::string::npos);
    }
    CHECK(ai::agentRoles(ai::ArtApps{}, nobody).empty());
    // The makers, with and without applications.
    for (const bool blender : {false, true}) {
        const auto roles = ai::agentRoles(ai::ArtApps::blenderOnly(blender), {}, false);
        for (const char* name : {"engine", "art"}) {
            const ai::AgentRole* r = roleNamed(roles, name);
            REQUIRE(r != nullptr);
            for (const char* says : {"`approved`", "project.get_state", "never locks", "left alone because it is approved", "would change how"}) {
                INFO(name << ": " << says);
                CHECK(r->prompt.find(says) != std::string::npos);
            }
        }
    }
    // The reviewer: an entry that is gone is judged like anything else.
    const auto roles = ai::agentRoles(ai::ArtApps{});
    const ai::AgentRole* r = roleNamed(roles, "reviewer");
    REQUIRE(r != nullptr);
    CHECK(r->prompt.find("not in that list is judged normally") != std::string::npos);
}

TEST_CASE("what the person is shown is a Final, and a fault is checked in one first", "[ai][reviewer][verdict][text]") {
    const auto roles = ai::agentRoles(ai::ArtApps{});
    const ai::AgentRole* engine = roleNamed(roles, "engine");
    const ai::AgentRole* reviewer = roleNamed(roles, "reviewer");
    REQUIRE(engine != nullptr);
    REQUIRE(reviewer != nullptr);
    const std::string orchestrator = ai::claudeRoleText();
    for (const std::string& text : {orchestrator, engine->prompt}) {
        CHECK(text.find("`fullRender`") != std::string::npos);
        CHECK(text.find("`sameAs`") != std::string::npos);
        CHECK(text.find("fault in AV Gen") != std::string::npos);
    }
    CHECK(orchestrator.find("What you show the person is Final") != std::string::npos);
    for (const char* says : {"`sameAs`", "Seen only in a preview", "may be a fault in AV Gen"}) {
        INFO(says);
        CHECK(reviewer->prompt.find(says) != std::string::npos);
    }
    CHECK(ai::delegationRoleText(roles, 2).find("(paths, Finals)") != std::string::npos);
}

TEST_CASE("the reviewer's name in Studio is Reviewer", "[ui][reviewer][adr3371]") {
    CHECK(ui::workspace::agentLabel("reviewer") == "Reviewer");
    CHECK(ui::workspace::agentAuthor("reviewer") == "Reviewer");
    CHECK(ui::workspace::askingAgentName("reviewer") == "Reviewer");
    CHECK(ui::workspace::agentAuthor("art") == "Art agent");
    ai::AgentPlan plan;
    const auto before = ai::agentRoles(ai::ArtApps{}, plan);
    plan.reviewer.model = "sonnet";
    const auto after = ai::agentRoles(ai::ArtApps{}, plan);
    CHECK(ai::configChangeNotices("opus", "high", before, "opus", "high", after) ==
          std::vector<std::string>{"Reviewer model: Opus \xe2\x86\x92 Sonnet"});
}

TEST_CASE("the reviewer's settings keep, and an older settings file has it on", "[app][claude][reviewer][adr3371]") {
    namespace cl = app::claude;
    cl::ClaudeSettings s;
    s.agents.reviewer = {false, "sonnet", "low"};
    const auto back = cl::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents.reviewer == cl::AgentChoice{false, "sonnet", "low"});
    const auto old = cl::ClaudeSettings::fromJson(json{{"agents", {{"engine", {{"enabled", false}}}}}});
    REQUIRE(old.has_value());
    CHECK(old->agents.reviewer == cl::AgentChoice{true, "opus", "high"});
}

TEST_CASE("the reviewer's look at a clip is a new picture in its own folder, and replaces nothing", "[ai][reviewer][adr3371][security]") {
    Rig rig("looks");
    fs::create_directories(rig.folder / "renders");
    {
        assets::VideoSettings s;
        s.width = 64;
        s.height = 64;
        s.fps = 30.0;
        s.backend = "native";
        auto w = assets::openVideoWriter(rig.folder / "renders" / "move.mp4", s);
        REQUIRE(w.has_value());
        const std::vector<std::uint8_t> grey(64 * 64 * 4, 128);
        for (int k = 0; k < 30; ++k) {
            REQUIRE((*w)->writeFrame(grey).has_value());
        }
        REQUIRE((*w)->finish().has_value());
    }
    const auto look = [&] {
        const auto started = rig.call("footage.look", json{{"file", "renders/move.mp4"}, {"consecutive", true}, {"count", 3}}, Rig::as("reviewer"));
        INFO(code(started));
        REQUIRE(started.success);
        const auto done = rig.call("job.wait", json{{"id", *started.job}, {"timeoutMs", 120000}});
        REQUIRE(done.success);
        INFO(done.result.dump(2));
        REQUIRE(done.result.at("state") == "succeeded");
        return done.result.at("result").at("relativePath").get<std::string>();
    };
    const std::string first = look();
    const std::string second = look();
    CHECK(first.starts_with("renders/visual-review/looks/"));
    CHECK(second.starts_with("renders/visual-review/looks/"));
    CHECK(first != second);
    CHECK(fs::is_regular_file(rig.folder / first));
    CHECK(fs::is_regular_file(rig.folder / second));
    CHECK_FALSE(fs::exists(rig.folder / "art" / "footage" / "looks"));
}

// ---- what the person has approved ------------------------------------------------------------------------------------

TEST_CASE("the approved list: add, renew, withdraw, and its limits", "[approved][adr3371]") {
    params::ApprovedList list;
    CHECK(list.toJson().is_null());
    const auto dome = list.approve("The glass dome", "I love the dome, keep it", "renders/a.png", "2026-12-28T10:00:00Z");
    REQUIRE(dome.has_value());
    CHECK(dome->id == "a1");
    const auto water = list.approve("water in the garden", "the water is fine now", "", "2026-12-28T10:01:00Z");
    REQUIRE(water.has_value());
    CHECK(water->id == "a2");
    // The same thing again renews its entry and keeps its place and id.
    const auto again = list.approve(" the glass DOME ", "still great", "renders/b.png", "2026-12-28T11:00:00Z");
    REQUIRE(again.has_value());
    CHECK(again->id == "a1");
    REQUIRE(list.items().size() == 2);
    CHECK(list.items()[0].words == "still great");
    CHECK(list.items()[0].picture == "renders/b.png");
    CHECK(list.toJson()[1] == json{{"id", "a2"}, {"thing", "water in the garden"}, {"words", "the water is fine now"},
                                   {"at", "2026-12-28T10:01:00Z"}}); // no empty picture key
    CHECK_FALSE(list.approve("  ", "words", "", "t").has_value());
    CHECK_FALSE(list.approve("thing", " ", "", "t").has_value());
    CHECK_FALSE(list.approve(std::string(params::kApprovedThingLimit + 1, 'x'), "words", "", "t").has_value());
    CHECK_FALSE(list.approve("thing", std::string(params::kApprovedWordsLimit + 1, 'x'), "", "t").has_value());
    CHECK_FALSE(list.approve("thing", "a \x01 b", "", "t").has_value());
    CHECK_FALSE(list.withdraw("a9"));
    CHECK(list.withdraw("a1"));
    CHECK(list.find("a1") == nullptr);
    REQUIRE(list.find("a2") != nullptr);
    CHECK(list.approve("rock", "good rock", "", "t")->id == "a3");
    for (std::size_t i = list.items().size(); i < params::kApprovedMost; ++i) {
        REQUIRE(list.approve("thing " + std::to_string(i), "yes", "", "t").has_value());
    }
    CHECK_FALSE(list.approve("one too many", "yes", "", "t").has_value());
    CHECK(list.approve("rock", "renewing is still allowed", "", "t").has_value());
}

TEST_CASE("the approved list reads back what it wrote and drops only what it cannot read", "[approved][adr3371]") {
    params::ApprovedList list;
    REQUIRE(list.approve("dome", "yes", "renders/a.png", "t1").has_value());
    REQUIRE(list.approve("water", "yes", "", "t2").has_value());
    std::vector<std::string> problems;
    CHECK(params::ApprovedList::fromJsonLenient(list.toJson(), problems) == list);
    CHECK(problems.empty());
    CHECK(params::ApprovedList::fromJsonLenient(nullptr, problems).empty());
    CHECK(problems.empty());
    json damaged = list.toJson();
    damaged.push_back(json{{"id", "a1"}, {"thing", "a second a1"}, {"words", "no"}, {"at", "t"}});
    damaged.push_back("text");
    damaged.push_back(json{{"id", "a7"}, {"words", "no thing"}});
    CHECK(params::ApprovedList::fromJsonLenient(damaged, problems) == list);
    CHECK(problems.size() == 3);
    problems.clear();
    CHECK(params::ApprovedList::fromJsonLenient(json{{"a", 1}}, problems).empty());
    CHECK(problems.size() == 1);
}

TEST_CASE("an approval is saved with the project, and a project without one keeps the file it had", "[approved][adr3371]") {
    Rig rig("save");
    REQUIRE(rig.call("project.save").success);
    CHECK_FALSE(rig.saved().contains("approved"));
    CHECK(rig.state().at("approved") == json::array());
    CHECK_FALSE(ai::ambientContext(rig.engine).contains("approved"));

    smallPicture(rig.folder / "renders" / "dome.png");
    const auto made = rig.call("project.approve", json{{"thing", "the glass dome"}, {"words", "keep the dome exactly like that"},
                                                       {"picture", "renders/dome.png"}});
    INFO(code(made));
    REQUIRE(made.success);
    CHECK(made.result.at("approved").at("id") == "a1");
    CHECK(rig.engine.revisions().dirty());
    CHECK(rig.state().at("approved")[0].at("words") == "keep the dome exactly like that");
    CHECK(rig.state().at("approved")[0].at("picture") == "renders/dome.png");
    {
        // Every message carries which things are approved and since when: what the orchestrator says when one is to change.
        const json now = ai::ambientContext(rig.engine).at("approved");
        REQUIRE(now.size() == 1);
        CHECK(now[0].at("id") == "a1");
        CHECK(now[0].at("thing") == "the glass dome");
        CHECK(std::regex_match(now[0].at("at").get<std::string>(), std::regex("\\d{4}-\\d\\d-\\d\\dT.*Z")));
    }
    REQUIRE(rig.call("project.save").success);
    REQUIRE(rig.saved().contains("approved"));
    CHECK_FALSE(rig.engine.revisions().dirty());

    // Opened afresh.
    app::Engine other(app::EngineMode::Offline);
    REQUIRE(other.loadProject(rig.project).has_value());
    CHECK(other.approved() == rig.engine.approved());
    CHECK(other.projectWarnings().empty());

    // The last one withdrawn: the key goes, too.
    CHECK(code(rig.call("project.withdraw_approval", json{{"id", "a9"}})) == "NOT_FOUND");
    REQUIRE(rig.call("project.withdraw_approval", json{{"id", "a1"}}).success);
    CHECK(rig.engine.revisions().dirty());
    REQUIRE(rig.call("project.save").success);
    CHECK_FALSE(rig.saved().contains("approved"));
}

TEST_CASE("an approval's picture is a file in the project, and its words are asked for", "[approved][adr3371]") {
    Rig rig("arguments");
    std::ofstream(rig.root / "work" / "outside.png") << "x";
    CHECK_FALSE(rig.call("project.approve", json{{"thing", "dome"}, {"words", "yes"}, {"picture", "renders/none.png"}}).success);
    CHECK_FALSE(rig.call("project.approve", json{{"thing", "dome"}, {"words", "yes"}, {"picture", "../outside.png"}}).success);
    CHECK(code(rig.call("project.approve", json{{"thing", "dome"}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call("project.approve", json{{"thing", "dome"}, {"words", "  "}})) == "INVALID_ARGUMENTS");
    CHECK(rig.engine.approved().empty());
}

TEST_CASE("a stopped request leaves the approval, and the project unsaved", "[approved][adr3371]") {
    Rig rig("rollback");
    REQUIRE(rig.call("project.save").success);
    const auto begun = rig.call("transaction.begin", json{{"label", "work"}});
    REQUIRE(begun.success);
    api::CallOptions in = Rig::as("avgen");
    in.transaction = begun.result.at("id").get<std::string>();
    const auto made = rig.call("project.approve", json{{"thing", "dome"}, {"words", "yes"}}, in);
    INFO(code(made));
    REQUIRE(made.success);
    const auto back = rig.call("transaction.rollback", json{{"id", *in.transaction}});
    REQUIRE(back.success);
    CHECK(back.result.value("partial", true) == false); // nothing it promised to put back was left
    REQUIRE(rig.engine.approved().items().size() == 1);
    CHECK(rig.engine.revisions().dirty());
}

TEST_CASE("restoring a snapshot leaves the approvals, and a new project has none", "[approved][adr3371]") {
    Rig rig("snapshot");
    const auto snap = rig.call("project.create_snapshot", json{{"label", "before"}});
    REQUIRE(snap.success);
    REQUIRE(rig.call("project.approve", json{{"thing", "dome"}, {"words", "yes"}}).success);
    REQUIRE(rig.call("project.restore_snapshot", json{{"id", snap.result.at("id")}}).success);
    CHECK(rig.engine.approved().items().size() == 1);
    REQUIRE(rig.call("project.save").success);
    REQUIRE(rig.call("project.create", json{{"path", "second/"}, {"scene", "empty"}}).success);
    CHECK(rig.engine.approved().empty());
}

TEST_CASE("an approved thing can be changed like any other, and a replaced approval is gone", "[approved][adr3371]") {
    Rig rig("newest");
    REQUIRE(rig.call("scene.create_node", json{{"name", "dome"}, {"kind", "group"}}).success);
    REQUIRE(rig.call("project.approve", json{{"thing", "dome"}, {"words", "the dome is perfect"}}).success);
    const auto change = [&](const char* role, const char* tool, json args) {
        const auto r = rig.call(tool, std::move(args), Rig::as(role));
        INFO(role << " " << tool << " " << code(r));
        CHECK(r.success);
        CHECK(r.warnings.empty());
    };
    change("avgen", "parameter.set", json{{"path", "nodes/dome/position"}, {"value", {1.0, 2.0, 3.0}}});
    change("engine", "parameter.set", json{{"path", "nodes/dome/scale"}, {"value", {2.0, 2.0, 2.0}}});
    change("engine", "scene.delete_node", json{{"name", "dome"}});
    REQUIRE(rig.state().at("approved").size() == 1); // a change alone says nothing about what the person thinks
    // The person asked for the change: the orchestrator takes the approval away, and nobody is told of it any more.
    REQUIRE(rig.call("project.withdraw_approval", json{{"id", "a1"}}, Rig::as("avgen")).success);
    CHECK(rig.state().at("approved") == json::array());
    CHECK_FALSE(ai::ambientContext(rig.engine).contains("approved"));
}

TEST_CASE("only the approval tools and the reads know the list, so no tool can refuse an edit because of it", "[approved][adr3371]") {
    // A new user of the list is added here on purpose, after asking whether it could lock something.
    const fs::path src = fs::path(AVGEN_SOURCE_DIR) / "src";
    const std::set<std::string> allowed{"src/app/engine.hpp", "src/ai/approval_tools.cpp",
                                        "src/ai/engine_tools.cpp"};
    std::set<std::string> users;
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        if (entry.is_regular_file() && (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") &&
            std::regex_search(slurp(entry.path()), std::regex("\\bapproved\\(\\)"))) {
            users.insert(fs::relative(entry.path(), fs::path(AVGEN_SOURCE_DIR)).generic_string());
        }
    }
    CHECK(users == allowed);
}

TEST_CASE("only the orchestrator records an approval, and a patch cannot", "[approved][adr3371][security]") {
    const ai::ToolRegistry tools = api::makeCatalogueRegistry();
    for (const char* tool : {"project.approve", "project.withdraw_approval"}) {
        INFO(tool);
        REQUIRE(tools.find(tool) != nullptr);
        CHECK(ai::roleMayCall("avgen", tool, tools));
        for (const char* role : {"engine", "art", "reviewer"}) {
            INFO(role);
            CHECK_FALSE(ai::roleMayCall(role, tool, tools));
        }
    }
    Rig rig("patch");
    const auto r = rig.call("document.patch",
                            json{{"document", "project"},
                                 {"patch", json::array({{{"op", "add"}, {"path", "/approved"}, {"value", json::array()}}})}});
    CHECK_FALSE(r.success);
    REQUIRE(r.error);
    CHECK((r.error->message + r.error->recovery + r.error->details.dump()).find("project.approve") != std::string::npos);
}

TEST_CASE("Overview lists what was approved, in order, and nothing when there is nothing", "[ui][approved][adr3371]") {
    CHECK(ui::studio::approvedRows(nullptr).empty());
    CHECK(ui::studio::approvedRows(json{{"approved", json::array()}}).empty());
    const auto rows = ui::studio::approvedRows(json{{"approved",
                                                     json::array({{{"id", "a1"}, {"thing", "dome"}, {"words", "keep it"}, {"at", "t"}},
                                                                  {{"thing", "no id"}},
                                                                  {{"id", "a3"}, {"thing", "water"}, {"words", "good"}}})}});
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].id == "a1");
    CHECK(rows[0].thing == "dome");
    CHECK(rows[0].words == "keep it");
    CHECK(rows[1].id == "a3");
}

// ---- picture.crop ----------------------------------------------------------------------------------------------------

TEST_CASE("picture.crop enlarges the part asked for and never writes over a file", "[picture][adr3371]") {
    Rig rig("crop");
    smallPicture(rig.folder / "renders" / "view.png");
    const std::string before = slurp(rig.folder / "renders" / "view.png");
    const auto crop = [&](json args) {
        const auto started = rig.call("picture.crop", std::move(args));
        INFO(code(started));
        REQUIRE(started.success);
        REQUIRE(started.job.has_value());
        const auto done = rig.call("job.wait", json{{"id", *started.job}, {"timeoutMs", 30000}});
        INFO(done.result.dump());
        REQUIRE(done.success);
        REQUIRE(done.result.at("state") == "succeeded");
        return done.result.at("result");
    };
    // The green and blue pixels of the top row, each drawn 2 x 2.
    const json made = crop(json{{"file", "renders/view.png"}, {"x0", 0.25}, {"y0", 0.0}, {"x1", 0.75}, {"y1", 0.5}});
    CHECK(made.at("relativePath").get<std::string>().starts_with("renders/visual-review/crops/view"));
    CHECK(made.at("width") == 4);
    CHECK(made.at("height") == 2);
    const auto image = assets::loadImage(rig.folder / made.at("relativePath").get<std::string>(), true);
    REQUIRE(image.has_value());
    REQUIRE(image->width == 4);
    REQUIRE(image->height == 2);
    CHECK(image->data[0] == 0);
    CHECK(image->data[1] == 255); // the left edge is green
    CHECK(image->data[2] == 0);
    CHECK(image->data[3 * 4 + 1] == 0);
    CHECK(image->data[3 * 4 + 2] == 255); // the right edge is blue
    // Again: a second file.
    const json second = crop(json{{"file", "renders/view.png"}, {"x0", 0.25}, {"y0", 0.0}, {"x1", 0.75}, {"y1", 0.5}});
    CHECK(second.at("relativePath") != made.at("relativePath"));
    CHECK(slurp(rig.folder / "renders" / "view.png") == before);
    // A corner past the edge is brought in; `scale` is followed.
    const json whole = crop(json{{"file", "renders/view.png"}, {"x0", -1.0}, {"y0", 0.0}, {"x1", 2.0}, {"y1", 1.0}, {"scale", 3}});
    CHECK(whole.at("width") == 12);
    CHECK(whole.at("height") == 6);
}

TEST_CASE("picture.crop refuses an empty part, a file that is no picture and one outside the project", "[picture][adr3371]") {
    Rig rig("croprefuse");
    smallPicture(rig.folder / "renders" / "view.png");
    smallPicture(rig.root / "work" / "outside.png");
    const json part{{"x0", 0.0}, {"y0", 0.0}, {"x1", 0.5}, {"y1", 0.5}};
    const auto with = [&](json more) {
        json a = part;
        a.update(more);
        return a;
    };
    CHECK(code(rig.call("picture.crop", with({{"file", "renders/view.png"}, {"x1", 0.0}}))) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call("picture.crop", with({{"file", "renders/none.png"}}))) == "NOT_FOUND");
    CHECK(code(rig.call("picture.crop", with({{"file", (rig.root / "work" / "outside.png").string()}}))) == "PERMISSION_DENIED");
    CHECK(code(rig.call("picture.crop", with({{"file", "/etc/hosts"}}))) == "PERMISSION_DENIED");
    std::ofstream(rig.folder / "renders" / "text.png") << "not a picture";
    const auto started = rig.call("picture.crop", with({{"file", "renders/text.png"}}));
    REQUIRE(started.success);
    CHECK(rig.call("job.wait", json{{"id", *started.job}, {"timeoutMs", 30000}}).result.at("state") == "failed");
    // The crops' folder led elsewhere by a link: refused, and nothing lands there.
    fs::create_directories(rig.folder / "elsewhere");
    fs::create_directories(rig.folder / "renders");
    fs::remove_all(rig.folder / "renders" / "visual-review");
    fs::create_directory_symlink(rig.folder / "elsewhere", rig.folder / "renders" / "visual-review");
    CHECK_FALSE(rig.call("picture.crop", with({{"file", "renders/view.png"}})).success);
    CHECK(fs::is_empty(rig.folder / "elsewhere"));
}

TEST_CASE("a crop joins no transaction, so it is no edit", "[picture][adr3371]") {
    Rig rig("cropedit");
    smallPicture(rig.folder / "renders" / "view.png");
    REQUIRE(rig.call("project.save").success);
    const auto begun = rig.call("transaction.begin", json{{"label", "work"}});
    REQUIRE(begun.success);
    api::CallOptions in = Rig::as("reviewer");
    in.transaction = begun.result.at("id").get<std::string>();
    const auto started = rig.call("picture.crop",
                                  json{{"file", "renders/view.png"}, {"x0", 0.0}, {"y0", 0.0}, {"x1", 1.0}, {"y1", 1.0}}, in);
    INFO(code(started));
    REQUIRE(started.success); // no `irreversible: accept` was needed
    REQUIRE(rig.call("job.wait", json{{"id", *started.job}, {"timeoutMs", 30000}}).result.at("state") == "succeeded");
    REQUIRE(rig.call("transaction.commit", json{{"id", *in.transaction}}).success);
    CHECK_FALSE(rig.engine.revisions().dirty());
}
