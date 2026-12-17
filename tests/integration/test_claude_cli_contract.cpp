// U-20: the contract test against the REAL Claude Code (the Claude accounts plan, section 8 item 4). Hidden
// ([.claude-cli]): never in the full suite and never in CI; run it explicitly, and again whenever `claude` updates:
//
//   ./build/release/tests/avgen_tests "[.claude-cli]"
//
// It needs no account and sends nothing off the machine. The `claude` found on PATH (or ~/.local/bin) runs with a
// throwaway CLAUDE_CONFIG_DIR made here, whose own settings.json gives it a key helper that prints a fake key and
// turns off non-essential traffic; ANTHROPIC_BASE_URL points it at a local stand-in for the Messages API
// (tests/tools/claude_contract_stub.py) that answers the first request with a tool_use for
// mcp__avgen__project_get_state. The Mac's own login, ~/.claude and the Keychain are never read: CLAUDE_CONFIG_DIR is
// always set, and the credential variables are always scrubbed.
//
// It proves, with Studio's real argv and environment:
//   - the real Claude Code starts the relay from Studio's mcp.json and calls the real attach endpoint, through the
//     ToolRunner (one tool call, run on the host thread, inside the iteration);
//   - `--resume <absolute transcript path>` carries the conversation's context into a new child.
// When `claude` or python3 is missing it skips, saying why.
//
// A second case, "subagents", is the C2 Piece 0 contract check (docs: the C2 plan, section 7). It drives the real
// Claude Code with Studio's flags plus `--agents <file>` against a SCRIPTED Messages API (claude_agents_stub.py) and a
// fake stdio MCP server (claude_fake_mcp.py), through claude_agents_probe.py, and asserts what the plan relies on:
// inline per-agent servers load under --strict-mcp-config and --setting-sources user, only their own agent sees
// them, each delegation reconnects the relay, background tasks off makes the result wait, the two caps hold, the
// model is honoured per agent, and SIGINT ends the whole turn. Again no account and no request leaves the machine.
//
// Not covered here (C0.3's live-demo checklist): SIGINT in the middle of a real turn. The stub answers at once, so a
// turn cannot be caught mid-flight; whether Claude Code then emits a `result` and keeps reading, or exits, is to be
// seen on a real account. The ControlPlane handles both (a result, or the child's exit, ends the stopped iteration).

#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <thread>

#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

bool runUntilDone(ai::ControlPlane& plane, const std::shared_ptr<ai::AgentTask>& task, double seconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!task->finished() && task->state() != ai::TaskState::Paused &&
           task->state() != ai::TaskState::AwaitingApproval) {
        plane.pump();
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    plane.pump();
    return true;
}

std::string trail(const ai::AgentTask& task) {
    std::string out;
    for (const ai::Activity& a : task.activities()) {
        out += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 300) + "] | ";
    }
    return out;
}

// Runs claude_agents_probe.py; returns its summary.json plus the two logs as json lines.
struct ProbeRun {
    json summary;
    std::vector<json> mcp;      // the fake servers' events
    std::vector<json> requests; // the scripted API's requests
    bool ran = false;
};

std::vector<json> readLines(const fs::path& file) {
    std::vector<json> out;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        const json j = json::parse(line, nullptr, false);
        if (!j.is_discarded()) {
            out.push_back(j);
        }
    }
    return out;
}

ProbeRun runProbe(const fs::path& claude, const fs::path& out, const std::string& scenario, const json& options) {
    const std::string probe = std::string(AVGEN_SOURCE_DIR) + "/tests/tools/claude_agents_probe.py";
    std::vector<std::string> argv{"/usr/bin/python3", "-I", probe, out.string(), claude.string(), scenario, options.dump()};
    std::vector<char*> cargv;
    for (auto& a : argv) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    pid_t pid = -1;
    ProbeRun run;
    if (::posix_spawn(&pid, cargv[0], nullptr, nullptr, cargv.data(), environ) != 0) {
        return run;
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    std::ifstream in(out / "summary.json");
    run.summary = json::parse(in, nullptr, false);
    run.ran = !run.summary.is_discarded();
    run.mcp = readLines(out / "mcp.jsonl");
    run.requests = readLines(out / "requests.jsonl");
    return run;
}

int countEvents(const ProbeRun& r, const std::string& server, const std::string& event) {
    return static_cast<int>(std::count_if(r.mcp.begin(), r.mcp.end(), [&](const json& e) {
        return e.value("server", "") == server && e.value("event", "") == event;
    }));
}

} // namespace

TEST_CASE("Contract: the real Claude Code calls Studio's attach endpoint with Studio's flags, and --resume <path> "
          "carries the context",
          "[.claude-cli]") {
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    const fs::path claude =
        app::claude::locateClaude("", path != nullptr ? path : "", home != nullptr ? fs::path(home) : fs::path{}).path;
    if (claude.empty()) {
        SKIP("Claude Code is not installed (no claude on PATH or in ~/.local/bin)");
    }
    const fs::path python = "/usr/bin/python3";
    if (!fs::exists(python)) {
        SKIP("python3 is not available for the local Messages API stand-in");
    }

    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path(ec), ec) / ("avgen-claude-contract-" + std::to_string(::getpid()));
    fs::remove_all(root, ec);
    const fs::path config = root / "account";
    const fs::path project = root / "project";
    fs::create_directories(config, ec);
    fs::create_directories(project, ec);
    ::chmod(config.c_str(), 0700);
    struct RemoveRoot {
        fs::path path;
        ~RemoveRoot() {
            std::error_code e;
            fs::remove_all(path, e);
        }
    } removeRoot{root};

    // The stand-in for the Messages API, on a free local port.
    const fs::path portFile = root / "port";
    const fs::path requests = root / "requests.jsonl";
    const std::string stub = std::string(AVGEN_SOURCE_DIR) + "/tests/tools/claude_contract_stub.py";
    std::vector<std::string> stubArgv{python.string(), "-I", stub, portFile.string(), requests.string()};
    std::vector<char*> cargv;
    for (auto& a : stubArgv) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    pid_t stubPid = -1;
    REQUIRE(::posix_spawn(&stubPid, python.c_str(), nullptr, nullptr, cargv.data(), environ) == 0);
    struct StopStub {
        pid_t pid;
        ~StopStub() {
            ::kill(pid, SIGTERM); // the stub this test started
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
    } stopStub{stubPid};
    // AVGEN_CLAUDE_CONTRACT_REQUESTS=<file>: a copy of the stand-in's request log, kept however the test ends.
    struct KeepRequests {
        fs::path from;
        ~KeepRequests() {
            if (const char* to = std::getenv("AVGEN_CLAUDE_CONTRACT_REQUESTS"); to != nullptr) {
                std::error_code e;
                fs::copy_file(from, to, fs::copy_options::overwrite_existing, e);
            }
        }
    } keepRequests{requests};
    std::string port;
    for (int i = 0; i < 200 && port.empty(); ++i) {
        std::ifstream in(portFile);
        std::getline(in, port);
        if (port.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{25});
        }
    }
    REQUIRE_FALSE(port.empty());

    // The account folder's own settings (read through --setting-sources user): a key helper printing a fake key, and
    // no non-essential traffic. No credential is in Studio's environment, ever.
    const fs::path helper = root / "fake-key.sh";
    std::ofstream(helper) << "#!/bin/sh\necho sk-ant-contract-not-a-real-key\n";
    ::chmod(helper.c_str(), 0700);
    std::ofstream(config / "settings.json")
        << json{{"apiKeyHelper", helper.string()}, {"env", json{{"CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC", "1"},
                                                                {"DISABLE_AUTOUPDATER", "1"}}}}
               .dump(2);

    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane(engine, &jobs);
    ai::ClaudeSetup setup;
    setup.executable = claude;
    setup.configDir = config;
    setup.account = "contract";
    setup.extraEnvironment = {{"ANTHROPIC_BASE_URL", "http://127.0.0.1:" + port}};
    plane.setClaude(setup);
    plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
    plane.setProject(project);

    auto first = plane.submit("contract: the secret word is HERON");
    REQUIRE(first != nullptr);
    REQUIRE(runUntilDone(plane, first, 120.0));
    INFO("first: " << ai::taskStateName(first->state()) << "; error: " << first->outcome().error << "; "
                   << trail(*first) << "; stderr: " << (plane.claudeSession() ? plane.claudeSession()->stderrTail() : ""));
    REQUIRE(first->state() == ai::TaskState::Completed);
    // Claude Code called AV Gen's tool through the attach endpoint and the ToolRunner.
    CHECK(first->outcome().toolCalls == 1);
    bool called = false;
    for (const ai::Activity& a : first->activities()) {
        called = called || (a.kind == ai::ActivityKind::ToolCompleted && a.title == "project.get_state" && a.agent == "avgen");
    }
    CHECK(called);
    // ADR-2880: the real Claude Code offers the main thread WebSearch and WebFetch under Studio's flags, and still no
    // shell or file editing. 2.1.330 DEFERS both behind ToolSearch: they are not in the request's `tools` but are named,
    // one per line, in the deferred-tools list ToolSearch loads from. Either way counts as offered.
    {
        std::set<std::string> loaded;
        std::string text;
        for (const json& r : readLines(requests)) {
            const json& body = r.contains("body") && r["body"].is_object() ? r["body"] : json::object();
            if (!body.contains("messages")) {
                continue;
            }
            for (const json& t : body.value("tools", json::array())) {
                if (t.is_object() && t.contains("name") && t["name"].is_string()) {
                    loaded.insert(t["name"].get<std::string>());
                }
            }
            text += body.dump();
        }
        const auto offered = [&](const std::string& name) {
            return loaded.contains(name) || text.find("\\n" + name + "\\n") != std::string::npos;
        };
        std::string names;
        for (const std::string& n : loaded) {
            if (n.rfind("mcp__", 0) != 0) {
                names += n + " ";
            }
        }
        INFO("built-in tools loaded: " << names);
        CHECK(offered("WebSearch"));
        CHECK(offered("WebFetch"));
        for (const char* banned : {"Bash", "Edit", "Write", "NotebookEdit", "MultiEdit"}) {
            CHECK_FALSE(offered(banned));
        }
    }
    const std::string session = plane.conversation().claudeSession;
    REQUIRE_FALSE(session.empty());

    // The child ends (the idle close); the next request resumes from the transcript's absolute path.
    REQUIRE(plane.claudeSession() != nullptr);
    plane.claudeSession()->stop();
    auto second = plane.submit("contract: what was the word?");
    REQUIRE(second != nullptr);
    REQUIRE(runUntilDone(plane, second, 120.0));
    INFO("second: " << ai::taskStateName(second->state()) << "; error: " << second->outcome().error << "; "
                    << trail(*second) << "; stderr: " << plane.claudeSession()->stderrTail());
    REQUIRE(second->state() == ai::TaskState::Completed);
    const std::vector<std::string> argv = plane.claudeSession()->lastArgv();
    const auto resume = std::find(argv.begin(), argv.end(), "--resume");
    REQUIRE(resume != argv.end());
    CHECK(fs::path(*(resume + 1)).is_absolute());
    CHECK(fs::path(*(resume + 1)).filename() == session + ".jsonl");
    // The stand-in's reply lists the user texts the request carried: the first request's words came along.
    CHECK(second->outcome().summary.find("HERON") != std::string::npos);
    CHECK(second->outcome().summary.find("what was the word") != std::string::npos);
    CHECK(plane.conversation().claudeSession == session);

    plane.shutdown();
}

TEST_CASE("Contract: Claude Code subagents with inline per-agent MCP servers (C2 Piece 0)", "[.claude-cli]") {
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    const fs::path claude =
        app::claude::locateClaude("", path != nullptr ? path : "", home != nullptr ? fs::path(home) : fs::path{}).path;
    if (claude.empty() || !fs::exists("/usr/bin/python3")) {
        SKIP("Claude Code or python3 is not installed");
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path(ec), ec) / ("avgen-claude-agents-" + std::to_string(::getpid()));
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    struct RemoveRoot {
        fs::path path;
        ~RemoveRoot() {
            std::error_code e;
            fs::remove_all(path, e);
        }
    } removeRoot{root};

    const auto resultOf = [](const ProbeRun& r) {
        for (const json& e : r.summary["events"]) {
            if (e.value("type", "") == "result") {
                return e;
            }
        }
        return json::object();
    };

    SECTION("checks 1, 2, 3, 5, 7, 10: one delegation, then a second") {
        const ProbeRun r = runProbe(claude, root / "twice", "twice", json{{"branch", 1}});
        REQUIRE(r.ran);
        CHECK(r.summary["exit"] == 0);
        CHECK(resultOf(r).value("subtype", "") == "success");
        // 1: the agent's inline server loaded and its tool was called; the main thread's own server too.
        CHECK(countEvents(r, "avgen-art", "call_start") == 2);
        // 3: each delegation starts its own relay process, which Claude Code (the registered child) spawned.
        CHECK(countEvents(r, "avgen-art", "connect") == 2);
        std::set<int> pids;
        std::set<int> parents;
        for (const json& e : r.mcp) {
            if (e["server"] == "avgen-art" && e["event"] == "connect") {
                pids.insert(e["pid"].get<int>());
                parents.insert(e["ppid"].get<int>());
            }
        }
        CHECK(pids.size() == 2);
        CHECK(parents.size() == 1);
        // 2: the main thread's requests never list the art tool in their tools; the art agent's do.
        // 7: the model is honoured per agent (art: opus, main: opus; engine is covered by "parallel").
        for (const json& q : r.requests) {
            const auto tools = q["tools"].get<std::vector<std::string>>();
            const bool hasArt = std::find(tools.begin(), tools.end(), "mcp__avgen-art__ping") != tools.end();
            CHECK((q["role"] == "ART") == hasArt);
            // ADR-2880: an agent's web tools are loaded outright (it has no ToolSearch to load a deferred one), and an
            // agent never has a shell or file editing.
            if (q["role"] == "ART") {
                for (const char* web : {"WebSearch", "WebFetch"}) {
                    CHECK(std::find(tools.begin(), tools.end(), web) != tools.end());
                }
                for (const char* banned : {"Bash", "Edit", "Write", "NotebookEdit", "MultiEdit"}) {
                    CHECK(std::find(tools.begin(), tools.end(), banned) == tools.end());
                }
            }
        }
        // 5: a subagent's messages carry parent_tool_use_id = the Agent tool_use id, and per-message usage.
        int childMessages = 0;
        for (const json& e : r.summary["events"]) {
            if (e.value("type", "") == "assistant" && e["parent"].is_string()) {
                ++childMessages;
                CHECK(e["parent"].get<std::string>().rfind("toolu_agent_art_", 0) == 0);
                CHECK(e["usage"]["input_tokens"] == 22);
            }
        }
        CHECK(childMessages == 2);
        // 10: the call's _meta names the tool_use id (matching the stream), not the agent.
        for (const json& e : r.mcp) {
            if (e["event"] == "call_start") {
                CHECK(e["params"]["_meta"].contains("claudecode/toolUseId"));
            }
        }
    }

    SECTION("checks 4, 6, 7: parallel delegation, the result waits, the cap, per-agent models") {
        const ProbeRun r = runProbe(claude, root / "parallel", "parallel", json{{"branch", 1}, {"bg_off", true}, {"concurrent", 2}});
        REQUIRE(r.ran);
        CHECK(resultOf(r).value("subtype", "") == "success");
        // Both agents were inside their 3 s call at once, and the one result came after both finished.
        double artStart = 0, engineStart = 0, artEnd = 0, engineEnd = 0;
        for (const json& e : r.mcp) {
            const double t = e["t"].get<double>();
            if (e["event"] == "call_start") {
                (e["server"] == "avgen-art" ? artStart : engineStart) = t;
            } else if (e["event"] == "call_end") {
                (e["server"] == "avgen-art" ? artEnd : engineEnd) = t;
            }
        }
        CHECK(engineStart < artEnd);
        CHECK(artStart < engineEnd);
        int results = 0;
        for (const json& e : r.summary["events"]) {
            results += e.value("type", "") == "result" ? 1 : 0;
        }
        CHECK(results == 1);
        for (const json& q : r.requests) {
            if (q["role"] == "ENGINE") {
                CHECK(q["model"].get<std::string>().find("sonnet") != std::string::npos);
            }
            if (q["role"] == "ART") {
                CHECK(q["model"].get<std::string>().find("opus") != std::string::npos);
            }
        }
        // With a cap of 1 the second Agent call is refused to the model (not queued): the engine never ran.
        const ProbeRun one = runProbe(claude, root / "cap1", "parallel", json{{"branch", 1}, {"concurrent", 1}});
        REQUIRE(one.ran);
        CHECK(countEvents(one, "avgen-engine", "call_start") == 0);
        CHECK(countEvents(one, "avgen-art", "call_start") == 1);
    }

    SECTION("check 6: nesting is off at depth 1 and on at depth 2") {
        const ProbeRun off = runProbe(claude, root / "nest1", "nest", json{{"branch", 1}, {"agent_tool", true}, {"depth", 1}});
        const ProbeRun on = runProbe(claude, root / "nest2", "nest", json{{"branch", 1}, {"agent_tool", true}, {"depth", 2}});
        REQUIRE(off.ran);
        REQUIRE(on.ran);
        const auto engineRequests = [](const ProbeRun& r) {
            return std::count_if(r.requests.begin(), r.requests.end(), [](const json& q) { return q["role"] == "ENGINE"; });
        };
        CHECK(engineRequests(off) == 0);
        CHECK(engineRequests(on) > 0);
    }

    SECTION("check 8: SIGINT to the child in the middle of a delegation ends the whole turn") {
        const ProbeRun r = runProbe(claude, root / "sigint", "slow", json{{"sigint_after", 1}, {"after_result", 8}, {"timeout", 40}});
        REQUIRE(r.ran);
        const json result = resultOf(r);
        CHECK(result.value("is_error", false));
        CHECK(result.value("terminal_reason", "") == "aborted_tools");
        CHECK(r.summary["exit"] == 0); // the child exits after the result; it does not go on reading
    }

    SECTION("branch 2 fails: denying the art tools on the main thread strips them from the agent too") {
        const ProbeRun r = runProbe(claude, root / "branch2", "single", json{{"branch", 2}});
        REQUIRE(r.ran);
        CHECK(countEvents(r, "avgen-art", "call_start") == 0);
    }
}

// ADR-2452 (C2 Piece 7). Studio's skills plugin on the REAL Claude Code, against the local scripted Messages API: no account,
// no request leaves the machine (the probe's `real` option is NOT used). Run it explicitly:
//
//   ./build/release/tests/avgen_tests "Contract: Studio's skills reach the engine and art agents (C2 Piece 7)"
//
// It passes --plugin-dir <the tracked resources/studio-plugin> and names both skills in the two agents' `skills`, exactly as
// the generated agents.json does, then checks what Claude Code did: the plugin is loaded (init), each delegated agent's request
// carries both skills' marker lines, and the main thread's own requests carry neither. A control run without the plugin shows
// the markers appear only because of it.
TEST_CASE("Contract: Studio's skills reach the engine and art agents (C2 Piece 7)", "[.claude-cli]") {
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    const fs::path claude =
        app::claude::locateClaude("", path != nullptr ? path : "", home != nullptr ? fs::path(home) : fs::path{}).path;
    if (claude.empty() || !fs::exists("/usr/bin/python3")) {
        SKIP("Claude Code or python3 is not installed");
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path(ec), ec) / ("avgen-claude-skills-" + std::to_string(::getpid()));
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    struct RemoveRoot {
        fs::path path;
        ~RemoveRoot() {
            std::error_code e;
            fs::remove_all(path, e);
        }
    } removeRoot{root};
    const fs::path plugin = fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin";
    REQUIRE(fs::exists(plugin / ".claude-plugin" / "plugin.json"));

    const auto markersOf = [](const ProbeRun& r, const std::string& role) {
        std::set<std::string> out;
        for (const json& q : r.requests) {
            if (q.value("role", "") == role && q.contains("skills")) {
                for (const json& m : q["skills"]) {
                    out.insert(m.get<std::string>());
                }
            }
        }
        return out;
    };
    const std::set<std::string> both{"AVGEN-SKILL scene-authoring", "AVGEN-SKILL art-handoff"};

    const ProbeRun with = runProbe(claude, root / "with", "parallel", json{{"branch", 1}, {"plugin_dir", plugin.string()}});
    REQUIRE(with.ran);
    CHECK(with.summary["exit"] == 0);
    // The plugin loaded: the init message lists the plugin and the skills.
    bool pluginListed = false;
    bool skillsListed = false;
    for (const json& e : with.summary["events"]) {
        if (e.value("type", "") == "system" && e.value("sub", "") == "init") {
            pluginListed = e.contains("plugins") && e["plugins"].dump().find("avgen-studio") != std::string::npos;
            skillsListed = e.contains("skills") && e["skills"].dump().find("scene-authoring") != std::string::npos;
        }
    }
    CHECK(pluginListed);
    CHECK(skillsListed);
    // Each agent's request carries both skills; the main thread's carries neither.
    CHECK(markersOf(with, "ART") == both);
    CHECK(markersOf(with, "ENGINE") == both);
    CHECK(markersOf(with, "MAIN").empty());

    const ProbeRun without = runProbe(claude, root / "without", "parallel", json{{"branch", 1}});
    REQUIRE(without.ran);
    CHECK(markersOf(without, "ART").empty());
    CHECK(markersOf(without, "ENGINE").empty());
    // A/B: the delegation itself is unchanged.
    CHECK(countEvents(with, "avgen-art", "call_start") == countEvents(without, "avgen-art", "call_start"));
    CHECK(countEvents(with, "avgen-engine", "call_start") == countEvents(without, "avgen-engine", "call_start"));
}
