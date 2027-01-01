// ADR-2413 (C2 Piece 2): the control plane's roles and delegation, through the real bridge with the fake `claude`
// (tests/integration/fake_claude_rig.hpp, tests/tools/fake_claude.cpp), which now plays Claude Code's subagents: it reads
// `--agents`, starts each agent's inline MCP server (a NEW relay process for every delegation), runs delegations in parallel
// up to the cap, stamps the agents' messages with `parent_tool_use_id` and carries the tool_use id in every `tools/call`.
//
//   - the child is launched with --agents, the subagent variables and the agents' servers allowed;
//   - an engine and an art agent run in parallel through their own connections; each call is attributed to its role and its
//     delegation (the stream's join of `claudecode/toolUseId`); the commit's attribution and `byAgent` say who did what;
//   - one decision (a destructive call by the engine agent) holds the whole task, the art agent's reads go on, and Stop
//     mid-art ends every delegation and undoes everything;
//   - a role's ticket attaches again for the next delegation; a hostile agent naming another call's id gets no delegation;
//   - a usage limit inside a subagent is a pause, and the concurrency cap refuses an agent over it.

#include "ai/read_guard.hpp"
#include "ai/control_plane.hpp"
#include "ai/studio_plugin.hpp"
#include "support/destructive_probe.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <sys/wait.h>
#include <fstream>
#include <cstdlib>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <regex>
#include <set>
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_c2p2_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

api::SessionOptions optionsWithRoots(const fs::path& dir) {
    api::SessionOptions o = ai::studioSessionOptions();
    o.permissions.readRoots = {dir};
    o.permissions.writeRoots = {dir};
    o.extraTools.push_back(testsupport::destructiveProbeTool()); // ADR-2431: no catalogue tool is destructive and not undoable
    return o;
}

json call(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

json delegation(const std::string& id, const std::string& agent, json calls, json extra = json::object()) {
    json d{{"id", id}, {"agent", agent}, {"description", agent + " work " + id}, {"toolCalls", std::move(calls)},
           {"text", agent + " done"}};
    d.update(extra);
    return d;
}

fake::Turn delegate(const std::string& text, json delegations) {
    return fake::Turn{text, {}, "", json{{"delegations", std::move(delegations)}}};
}

struct Rig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    explicit Rig(const std::string& name) : dir(freshDir(name)), plane(engine, &jobs, optionsWithRoots(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        plane.session().pump(); // this thread is the host thread
    }
    ~Rig() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    bool waitFor(const std::function<bool()>& condition, double seconds = 30.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return true;
    }
    bool runUntil(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state, double seconds = 30.0) {
        REQUIRE(task != nullptr);
        const bool ok = waitFor([&] { return task->state() == state || task->finished(); }, seconds);
        if (!ok || task->state() != state) {
            std::string trail;
            for (const ai::Activity& a : task->activities()) {
                trail += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 200) + "] | ";
            }
            UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error
                                   << "; activities: " << trail);
        }
        return task->state() == state;
    }
    // The ToolStarted activities of `tool`, as (agent, delegation).
    static std::vector<std::pair<std::string, std::string>> startsOf(const std::shared_ptr<ai::AgentTask>& task,
                                                                     const std::string& tool) {
        std::vector<std::pair<std::string, std::string>> out;
        for (const ai::Activity& a : task->activities()) {
            if (a.kind == ai::ActivityKind::ToolStarted && a.title == tool) {
                out.emplace_back(a.agent, a.delegation);
            }
        }
        return out;
    }
    static std::size_t countKind(const std::shared_ptr<ai::AgentTask>& task, ai::ActivityKind kind) {
        std::size_t n = 0;
        for (const ai::Activity& a : task->activities()) {
            n += a.kind == kind ? 1 : 0;
        }
        return n;
    }
    bool nodeExists(const std::string& name) {
        return plane.session().call("scene.get_node", json{{"name", name}}).success;
    }
};

} // namespace

TEST_CASE("Delegation is on by default: the child gets --agents, the subagent variables and the agents' servers",
          "[integration][ai][claude][adr2413]") {
    Rig r("launch");
    r.rig.script({fake::Turn{"Nothing to hand over."}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto argv = r.rig.records("start").at(0).at("argv").get<std::vector<std::string>>();
    const auto agents = std::find(argv.begin(), argv.end(), "--agents");
    REQUIRE(agents != argv.end());
    const auto allowed = std::find(argv.begin(), argv.end(), "--allowedTools");
    REQUIRE(allowed != argv.end());
    CHECK((*(allowed + 1)).find("mcp__avgen-art__*") != std::string::npos);
    const json rec = r.rig.records("agents").at(0);
    CHECK(rec.at("names") == json::array({"art", "engine", "reviewer"}));
    CHECK(rec.at("spawnDepth") == "1");
    CHECK(rec.at("maxConcurrent") == "2");
    CHECK(rec.at("backgroundDisabled") == "");
    CHECK(rec.at("mcpAutoBackgroundMs") == "0");
    CHECK(rec.at("forkSubagent") == "0");
    for (const char* name : {"art", "engine"}) {
        CHECK(rec.at("definitions").at(name).at("tools").is_array());
        CHECK(rec.at("definitions").at(name).at("background") == true);
        CHECK(rec.at("definitions").at(name).at("mcpServers").size() == 1);
    }
    // The file is private to this user: 0600, in the endpoint's 0700 run folder.
    const fs::path file = argv.at(static_cast<std::size_t>(std::distance(argv.begin(), agents)) + 1);
    std::error_code ec;
    if (fs::exists(file, ec)) {
        CHECK((fs::status(file, ec).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        CHECK((fs::status(file.parent_path(), ec).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    }
}

TEST_CASE("No role's Read, Glob or Grep reaches a take's audio: the hooks Studio launches Claude Code with refuse it",
          "[integration][ai][claude][take][adr3336][security]") {
    Rig r("take-guard");
    r.rig.script({fake::Turn{"Nothing to do."}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto argv = r.rig.records("start").at(0).at("argv").get<std::vector<std::string>>();
    const auto valueOf = [&](const char* flag) {
        const auto it = std::find(argv.begin(), argv.end(), flag);
        REQUIRE(it != argv.end());
        return *(it + 1);
    };
    std::ifstream settingsFile(valueOf("--settings"));
    const json settings = json::parse(settingsFile, nullptr, false);
    REQUIRE(settings.is_object());
    const json definitions = r.rig.records("agents").at(0).at("definitions");

    const fs::path project = r.dir / "take-project";
    fs::create_directories(project / "takes" / "night");
    fs::create_directories(project / "notes");
    std::ofstream(project / "takes" / "night" / "audio.wav") << "a voice";
    std::ofstream(project / "takes" / "night" / "take.json") << "{}";
    std::ofstream(project / "notes" / "a.md") << "a note";
    fs::create_symlink(project / "takes" / "night" / "audio.wav", project / "notes" / "song.txt");
    fs::create_directory_symlink(project / "takes" / "night", project / "notes-link");

    // The hooks Claude Code would run for a role's call: the session's, and the role's own.
    const auto commandsFor = [&](const std::string& role, const std::string& tool) {
        std::vector<std::string> out;
        const auto add = [&](const json& hooks) {
            for (const json& matcher : hooks.value("PreToolUse", json::array())) {
                if (matcher.value("matcher", "").find(tool) != std::string::npos) {
                    for (const json& h : matcher.at("hooks")) {
                        out.push_back(h.at("command").get<std::string>());
                    }
                }
            }
        };
        add(settings.value("hooks", json::object()));
        if (role != "avgen") {
            add(definitions.at(role).value("hooks", json::object()));
        }
        return out;
    };
    // True when the call is refused. The art agent's own guard holds it to the session's project, which this folder is
    // not, so for that role only the session's hooks are asked about calls that must pass.
    const auto exitOf = [&](const std::string& command, const json& in) {
        const fs::path input = r.dir / "hook-in.json";
        std::ofstream(input) << in.dump();
        const std::string sh = "/bin/sh -c " + json(command).dump() + " < '" + input.string() + "' 2>/dev/null";
        const int status = std::system(sh.c_str());
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };
    const auto refused = [&](const std::string& role, const std::string& tool, const json& input) {
        const json in{{"tool_name", tool}, {"tool_input", input}, {"cwd", project.string()}};
        for (const std::string& command : commandsFor(role, tool)) {
            const int code = exitOf(command, in);
            CHECK((code == 0 || code == 2));
            if (code == 2) {
                return true;
            }
        }
        return false;
    };
    const std::string audio = (project / "takes" / "night" / "audio.wav").string();
    for (const std::string role : {"avgen", "engine", "art"}) {
        INFO(role);
        CHECK(refused(role, "Read", {{"file_path", audio}}));
        CHECK(refused(role, "Read", {{"file_path", "takes/night/audio.wav"}}));
        CHECK(refused(role, "Read", {{"file_path", "notes/../takes/night/audio.wav"}}));
        CHECK(refused(role, "Read", {{"file_path", (project / "TAKES" / "Night" / "Audio.WAV").string()}}));
        CHECK(refused(role, "Read", {{"file_path", (project / "notes" / "song.txt").string()}}));
        CHECK(refused(role, "Read", {{"file_path", (project / "notes-link" / "audio.wav").string()}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", audio}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", project.string()}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", (project / "takes").string()}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", r.dir.string()}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", (project / "notes").string()}})); // it holds links
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", project.string()}, {"glob", "*.wav"}}));
        CHECK(refused(role, "Grep", {{"pattern", "voice"}, {"path", project.string()}, {"glob", "*"}}));
        CHECK(refused(role, "Glob", {{"pattern", "*"}, {"path", audio}}));
    }
    for (const std::string role : {"avgen", "engine"}) {
        INFO(role);
        CHECK_FALSE(refused(role, "Read", {{"file_path", (project / "takes" / "night" / "take.json").string()}}));
        CHECK_FALSE(refused(role, "Read", {{"file_path", "notes/a.md"}}));
        CHECK_FALSE(refused(role, "Glob", {{"pattern", "**/*"}, {"path", project.string()}}));
        CHECK_FALSE(refused(role, "Grep", {{"pattern", "x"}, {"path", project.string()}, {"glob", "*.json"}}));
        CHECK_FALSE(refused(role, "Grep", {{"pattern", "x"}, {"path", (project / "takes" / "night" / "take.json").string()}}));
    }
    // Odd input, and a guard that cannot run, refuse.
    REQUIRE_FALSE(commandsFor("avgen", "Read").empty());
    CHECK(exitOf(commandsFor("avgen", "Read").front(), json("garbage")) == 2);
    CHECK(exitOf(ai::takeGuardShellCommand(r.dir / "no-such-avgen"), json{{"tool_name", "Read"}}) == 2);
}

TEST_CASE("A reviewer looks and reports: its edit is refused and the project is as it was", "[integration][ai][claude][adr3371]") {
    Rig r("reviewer");
    const std::uint64_t revision = r.engine.revisions().project;
    r.rig.script({delegate("I'll have it looked at.",
                           json::array({delegation("toolu_R", "reviewer",
                                                   json::array({call("toolu_r1", "scene.get_summary"),
                                                                call("toolu_r2", "scene.create_node", json{{"name", "sneaked"}, {"kind", "group"}}),
                                                                call("toolu_r3", "project.approve", json{{"thing", "x"}, {"words", "y"}})}))})),
                  fake::Turn{"It found two things."}});
    auto task = r.plane.submit("does it look right?");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    REQUIRE(task->outcome().delegations.size() == 1);
    CHECK(task->outcome().delegations[0].at("state") == "completed");
    CHECK(Rig::startsOf(task, "scene.get_summary") == std::vector<std::pair<std::string, std::string>>{{"reviewer", "toolu_R"}});
    CHECK(Rig::startsOf(task, "scene.create_node").empty()); // never offered, so it never reached the engine
    CHECK(Rig::startsOf(task, "project.approve").empty());
    CHECK_FALSE(r.nodeExists("sneaked"));
    CHECK(r.engine.approved().empty());
    CHECK(r.engine.revisions().project == revision);
}

TEST_CASE("Delegation off launches the child as before", "[integration][ai][claude][adr2413]") {
    Rig r("off");
    r.plane.setAgents(ai::AgentPlan{{false, "", ""}, {false, "", ""}, 2, {false, "", ""}});
    r.rig.script({fake::Turn{"Plain."}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto argv = r.rig.records("start").at(0).at("argv").get<std::vector<std::string>>();
    CHECK(std::find(argv.begin(), argv.end(), "--agents") == argv.end());
    CHECK(r.rig.records("agents").at(0).at("names").empty());
    CHECK(r.plane.delegations().empty());
}

TEST_CASE("An engine and an art agent run in parallel; each call and the commit name who made it",
          "[integration][ai][claude][adr2413]") {
    Rig r("parallel");
    r.rig.script({
        fake::Turn{"I'll hand the scene work to the engine agent and have the art agent look.",
                   {fake::Call{"m1", "parameter.get", json{{"paths", json::array({"scene/volumeDensity"})}}}},
                   "",
                   json{{"delegations",
                         json::array({delegation("toolu_E", "engine",
                                                 json::array({call("toolu_e1", "scene.create_node",
                                                                   json{{"name", "boulder"}, {"kind", "group"}})}),
                                                 json{{"delayMs", 150}}),
                                      delegation("toolu_A", "art",
                                                 json::array({call("toolu_a1", "parameter.get",
                                                                   json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                                 json{{"delayMs", 150}})})}}},
        fake::Turn{"Both agents are done."},
    });
    auto task = r.plane.submit("add a boulder and check the density");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const ai::TaskOutcome outcome = task->outcome();
    CHECK(outcome.success);
    CHECK(outcome.summary.rfind("Both agents are done.", 0) == 0);

    // The runner joined each call to its delegation through the stream, and named the role from the connection.
    const auto engineCalls = Rig::startsOf(task, "scene.create_node");
    REQUIRE(engineCalls.size() == 1);
    CHECK(engineCalls[0] == std::pair<std::string, std::string>{"engine", "toolu_E"});
    const auto gets = Rig::startsOf(task, "parameter.get");
    REQUIRE(gets.size() == 2);
    CHECK(std::count(gets.begin(), gets.end(), std::pair<std::string, std::string>{"art", "toolu_A"}) == 1);
    CHECK(std::count(gets.begin(), gets.end(), std::pair<std::string, std::string>{"avgen", ""}) == 1);

    // Two delegations, each announced once and finished once; both completed.
    CHECK(Rig::countKind(task, ai::ActivityKind::DelegationStarted) == 2);
    CHECK(Rig::countKind(task, ai::ActivityKind::DelegationFinished) == 2);
    REQUIRE(outcome.delegations.size() == 2);
    for (const json& d : outcome.delegations) {
        CHECK(d.at("state") == "completed");
        CHECK(d.at("toolCalls") == 1);
    }

    // The commit's attribution (the engine's) and the per-role totals (the plane's).
    REQUIRE(outcome.affected.is_object());
    CHECK(outcome.affected.at("attribution").at("nodes").at("boulder") == json::array({"engine"}));
    REQUIRE(outcome.byAgent.is_object());
    CHECK(outcome.byAgent.at("engine").at("toolCalls") == 1);
    CHECK(outcome.byAgent.at("engine").at("changedTargets").get<int>() >= 1);
    CHECK(outcome.byAgent.at("art").at("toolCalls") == 1);
    CHECK(outcome.byAgent.at("art").at("changedTargets") == 0);
    CHECK(outcome.byAgent.at("avgen").at("toolCalls") == 1);
    CHECK(outcome.byAgent.at("engine").at("tokens").at("in").get<int>() > 0);
    CHECK(outcome.byAgent.at("avgen").at("tokens").at("in").get<int>() > 0);
    CHECK(r.nodeExists("boulder"));

    // One relay process per delegation, each with its own server (a role's ticket attached afresh for each).
    std::set<std::string> servers;
    for (const json& rec : r.rig.records("agent-relay")) {
        CHECK(rec.at("up") == true);
        servers.insert(rec.at("server"));
    }
    CHECK(servers == std::set<std::string>{"avgen-art", "avgen-engine"});
}

TEST_CASE("A role attaches again for its next delegation, and a hostile agent gets no delegation by naming another call's id",
          "[integration][ai][claude][adr2413][security]") {
    Rig r("reuse");
    r.rig.script({
        delegate("First, the engine agent.",
                 json::array({delegation("toolu_E1", "engine",
                                         json::array({call("toolu_e1", "scene.create_node", json{{"name", "g1"}, {"kind", "group"}})}))})),
        delegate("Again, and the art agent forges.",
                 json::array({delegation("toolu_E2", "engine",
                                         json::array({call("toolu_e2", "scene.create_node", json{{"name", "g2"}, {"kind", "group"}})}),
                                         json{{"delayMs", 10}}),
                              // The art agent names the engine agent's call id in its _meta, after the engine call ran.
                              delegation("toolu_A1", "art",
                                         json::array({call("toolu_a1", "parameter.get", json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                         json{{"delayMs", 700}, {"forgeToolUseId", "toolu_e2"}})})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("two engine jobs");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(task->outcome().success);
    // Two engine delegations: the same ticket attached for each, and each call joined to its own delegation.
    const auto creates = Rig::startsOf(task, "scene.create_node");
    REQUIRE(creates.size() == 2);
    CHECK(creates[0] == std::pair<std::string, std::string>{"engine", "toolu_E1"});
    CHECK(creates[1] == std::pair<std::string, std::string>{"engine", "toolu_E2"});
    // The forged id belongs to an ENGINE delegation: the art connection's call is the art role with no delegation.
    const auto gets = Rig::startsOf(task, "parameter.get");
    REQUIRE(gets.size() == 1);
    CHECK(gets[0] == std::pair<std::string, std::string>{"art", ""});
    // The role of every call was the connection's: nothing in the stream or the arguments could change it.
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::ToolStarted && a.title == "scene.create_node") {
            CHECK(a.agent == "engine");
        }
    }
    std::set<std::string> relays;
    for (const json& rec : r.rig.records("agent-relay")) {
        relays.insert(std::to_string(rec.at("pid").get<long>()));
    }
    CHECK(relays.size() == 3); // a new relay process each time
}

TEST_CASE("An art agent is offered no engine writes", "[integration][ai][claude][adr2413][security]") {
    Rig r("artwrites");
    r.rig.script({
        delegate("Art tries to edit.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({call("toolu_a1", "scene.create_node", json{{"name", "sneak"}, {"kind", "group"}}),
                                                      call("toolu_a2", "parameter.set",
                                                           json{{"path", "scene/volumeDensity"}, {"value", 0.9}})}))})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("art edits");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    // Neither tool is in the art connection's list, so the fake's agent saw "No such tool available" and nothing ran.
    for (const json& rec : r.rig.records("tool_result")) {
        if (rec.value("agent", "") == "art") {
            CHECK(rec.at("isError") == true);
        }
    }
    CHECK_FALSE(r.nodeExists("sneak"));
    CHECK(Rig::startsOf(task, "scene.create_node").empty());
    CHECK(Rig::startsOf(task, "parameter.set").empty());
}

TEST_CASE("One decision holds the whole task, reads go on, and Stop mid-art ends every delegation and undoes everything",
          "[integration][ai][claude][adr2413]") {
    Rig r("stop");
    r.rig.script({
        delegate("Engine builds, art studies.",
                 json::array({delegation("toolu_E", "engine",
                                         json::array({call("toolu_e1", "scene.create_node", json{{"name", "boulder"}, {"kind", "group"}}),
                                                      call("toolu_e2", "test.discard_work", json::object())})),
                              // The art agent is mid-work: its one call is a long way off.
                              delegation("toolu_A", "art",
                                         json::array({call("toolu_a1", "parameter.get",
                                                           json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                         json{{"delayMs", 20000}})})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("build and study");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    const auto decision = r.plane.pendingDecision();
    REQUIRE(decision);
    CHECK(decision->tool == "test.discard_work");

    // session.info.assistant.agents: the orchestrator, then each role that is on; the held task holds them all.
    const json info = r.plane.assistantInfo();
    REQUIRE(info.at("agents").is_array());
    CHECK(info.at("agents").size() == 4);
    CHECK(info.at("agents")[0].at("role") == "avgen");
    json engine;
    json art;
    for (const json& a : info.at("agents")) {
        if (a.at("role") == "engine") {
            engine = a;
        } else if (a.at("role") == "art") {
            art = a;
        }
    }
    CHECK(engine.at("state") == "held");
    CHECK(engine.at("delegation") == "toolu_E");
    CHECK(engine.at("step").get<int>() >= 1);
    CHECK(art.at("state") == "held");
    CHECK(art.at("delegation") == "toolu_A");

    r.plane.cancelCurrentTask();
    REQUIRE(r.waitFor([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK_FALSE(r.nodeExists("boulder")); // one rollback undoes every agent's work
    const ai::TaskOutcome outcome = task->outcome();
    REQUIRE(outcome.delegations.size() == 2);
    for (const json& d : outcome.delegations) {
        CHECK(d.at("state") == "stopped");
    }
    CHECK(Rig::countKind(task, ai::ActivityKind::DelegationFinished) == 2);
    CHECK(r.plane.delegations().size() == 2);
    CHECK(r.plane.assistantInfo().at("agents")[2].at("state") == "idle");
    // Nothing of the child is left: the next message resumes on a fresh one.
    r.rig.script({fake::Turn{"Fresh."}});
    auto again = r.plane.submit("anything");
    REQUIRE(r.runUntil(again, ai::TaskState::Completed));
}

TEST_CASE("A usage limit inside a subagent is a pause, not a failure", "[integration][ai][claude][adr2413]") {
    Rig r("limit");
    r.rig.script({
        delegate("The art agent first.", json::array({delegation("toolu_A", "art", json::array(), json{{"rateLimit", true}})})),
        fake::Turn{"Carrying on without it."},
    });
    auto task = r.plane.submit("art then done");
    REQUIRE(r.runUntil(task, ai::TaskState::Paused));
    const auto pause = task->pause();
    REQUIRE(pause);
    CHECK(pause->reason == ai::TaskPause::Reason::UsageLimit);
    const auto delegations = r.plane.delegations();
    REQUIRE(delegations.size() == 1);
    CHECK(delegations[0].rateLimited);
    CHECK(delegations[0].state == ai::Delegation::State::Failed);
    r.plane.stopCurrentTask(false);
    REQUIRE(r.waitFor([&] { return task->finished(); }));
}

TEST_CASE("The concurrency cap refuses an agent over it, and the refused delegation is a failed one",
          "[integration][ai][claude][adr2413]") {
    Rig r("cap");
    r.plane.setAgents(ai::AgentPlan{{}, {}, 1, {}});
    r.rig.script({
        delegate("Two at once.",
                 json::array({delegation("toolu_E", "engine",
                                         json::array({call("toolu_e1", "scene.create_node", json{{"name", "one"}, {"kind", "group"}})}),
                                         json{{"delayMs", 300}}),
                              delegation("toolu_A", "art", json::array({call("toolu_a1", "parameter.get", json{{"paths", json::array()}})}))})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("two at once");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(r.rig.records("agents").at(0).at("maxConcurrent") == "1");
    const auto delegations = r.plane.delegations();
    REQUIRE(delegations.size() == 2);
    CHECK(delegations[0].state == ai::Delegation::State::Completed);
    CHECK(delegations[1].state == ai::Delegation::State::Failed); // "Concurrent subagent limit reached"
    CHECK(Rig::startsOf(task, "scene.create_node").size() == 1);
    CHECK(Rig::startsOf(task, "parameter.get").empty());
}

// ADR-2452 (C2 Piece 7). The A/B: the same script, once without the skills plugin and once with it. The fake loads the
// plugin as Claude Code does, so the init message lists the skills, each delegation logs what its agent preloaded, and an
// agent naming a skill the plugin lacks is refused.
TEST_CASE("Skills: with the plugin the engine and art agents preload them and nothing else changes",
          "[integration][ai][claude][adr2452]") {
    const auto script = [] {
        return std::vector<fake::Turn>{
            fake::Turn{"Handing over.",
                       {},
                       "",
                       json{{"delegations",
                             json::array({delegation("toolu_E", "engine",
                                                     json::array({call("toolu_e1", "scene.create_node",
                                                                       json{{"name", "boulder"}, {"kind", "group"}})})),
                                          delegation("toolu_A", "art",
                                                     json::array({call("toolu_a1", "parameter.get",
                                                                       json{{"paths", json::array({"scene/volumeDensity"})}})}))})}}},
            fake::Turn{"Both done."},
        };
    };
    struct Result {
        bool completed = false;
        std::string summary;
        std::size_t toolCalls = 0;
        std::vector<std::string> argv;
        json initSkills;
        std::vector<json> perAgent;
        json definitions;
    };
    const auto run = [&](const std::string& name, bool withPlugin) {
        Rig r(name);
        if (withPlugin) {
            const fs::path plugin = ai::studioPluginDir(fs::path(AVGEN_SOURCE_DIR) / "build" / "avgen");
            REQUIRE_FALSE(plugin.empty());
            r.plane.setStudioPluginDir(plugin);
        }
        r.rig.script(script());
        auto task = r.plane.submit("add a boulder and check the density");
        Result out;
        out.completed = r.runUntil(task, ai::TaskState::Completed);
        out.summary = task->outcome().summary;
        out.toolCalls = task->outcome().toolCalls;
        out.argv = r.rig.argv();
        const auto plugins = r.rig.records("plugins");
        out.initSkills = plugins.empty() ? json() : plugins.at(0).at("skills");
        out.perAgent = r.rig.records("agent-skills");
        out.definitions = r.rig.records("agents").at(0).at("definitions");
        return out;
    };
    const Result a = run("skills_a", false);
    const Result b = run("skills_b", true);
    // No regression: the same outcome and the same calls.
    REQUIRE(a.completed);
    REQUIRE(b.completed);
    CHECK(a.summary == b.summary);
    CHECK(a.toolCalls == b.toolCalls);
    // A: no plugin, no skills anywhere.
    CHECK(std::find(a.argv.begin(), a.argv.end(), "--plugin-dir") == a.argv.end());
    CHECK(a.initSkills.empty());
    for (const char* role : {"engine", "art"}) {
        CHECK_FALSE(a.definitions.at(role).contains("skills"));
    }
    for (const json& e : a.perAgent) {
        CHECK(e.at("preloaded").empty());
    }
    // B: --plugin-dir the resolved folder; both agents preload both skills; the orchestrator's launch is otherwise the same.
    const std::string dir = fake::Rig::flag(b.argv, "--plugin-dir");
    CHECK(fs::path(dir).is_absolute());
    CHECK(ai::isStudioPlugin(dir));
    // (the fake lists the loaded skills sorted)
    auto sortedNames = ai::studioSkillNames();
    std::sort(sortedNames.begin(), sortedNames.end());
    CHECK(b.initSkills == json(sortedNames));
    REQUIRE(b.perAgent.size() == 2);
    for (const json& e : b.perAgent) {
        CHECK(e.at("preloaded") == json(ai::studioSkillsFor(e.value("agent", std::string{}), ai::ArtApps{})));
    }
    std::vector<std::string> withoutPlugin = b.argv;
    const auto it = std::find(withoutPlugin.begin(), withoutPlugin.end(), "--plugin-dir");
    REQUIRE(it != withoutPlugin.end());
    withoutPlugin.erase(it, it + 2);
    // With the plugin the orchestrator may also Read the music skills: one rule each, side by side, and the sentences
    // that point at them.
    std::string skillRule;
    for (const fs::path& folder : ai::orchestratorSkillFolders(dir)) {
        skillRule += "," + ai::readRule(folder.string());
    }
    const std::string skillText = ai::orchestratorSkillText(dir);
    REQUIRE_FALSE(skillText.empty());
    for (const std::string& extra : {skillRule, skillText}) {
        int found = 0;
        for (std::string& arg : withoutPlugin) {
            if (const std::size_t at = arg.find(extra); at != std::string::npos) {
                arg.erase(at, extra.size());
                ++found;
            }
        }
        CHECK(found == 1);
    }
    // Only the per-launch values (the run folder in --mcp-config, --agents and --settings, the session id) differ.
    REQUIRE(withoutPlugin.size() == a.argv.size());
    // (each run's project is a fresh scratch folder, so its number is masked too)
    // (and inside the session's tool-results Read rule, ADR-3101, each run's account folder, project key and session id)
    const auto mask = [](std::string v, const std::string& session) {
        v = std::regex_replace(v, std::regex("avgen-assistant-[0-9]+-[0-9]+"), "scratch");
        v = std::regex_replace(v, std::regex("avgen-fake-claude-[0-9]+-[0-9]+"), "rig");
        v = std::regex_replace(v, std::regex("/projects/p-[0-9a-f]+/"), "/projects/key/");
        for (std::size_t at = v.find(session); !session.empty() && at != std::string::npos; at = v.find(session)) {
            v.replace(at, session.size(), "session");
        }
        return v;
    };
    const std::string sessionA = fake::Rig::flag(a.argv, "--session-id");
    const std::string sessionB = fake::Rig::flag(b.argv, "--session-id");
    for (std::size_t i = 0; i < a.argv.size(); ++i) {
        if (a.argv[i].find("/mcp.json") == std::string::npos && a.argv[i].find("/agents.json") == std::string::npos &&
            a.argv[i].find("/settings.json") == std::string::npos &&
            a.argv[i] != sessionA) {
            CHECK(mask(withoutPlugin[i], sessionB) == mask(a.argv[i], sessionA));
        }
    }
}

TEST_CASE("Skills: with agents off the launch has no plugin even when one was found", "[integration][ai][claude][adr2452]") {
    Rig r("skills_off");
    r.plane.setStudioPluginDir(ai::studioPluginDir(fs::path(AVGEN_SOURCE_DIR) / "build" / "avgen"));
    r.plane.setAgents(ai::AgentPlan{{false, "", ""}, {false, "", ""}, 2, {false, "", ""}});
    r.rig.script({fake::Turn{"Plain."}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto argv = r.rig.argv();
    CHECK(std::find(argv.begin(), argv.end(), "--plugin-dir") == argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "--agents") == argv.end());
}
