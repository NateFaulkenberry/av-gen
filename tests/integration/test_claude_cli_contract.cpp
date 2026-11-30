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
// Not covered here (C0.3's live-demo checklist): SIGINT in the middle of a real turn. The stub answers at once, so a
// turn cannot be caught mid-flight; whether Claude Code then emits a `result` and keeps reading, or exits, is to be
// seen on a real account. The ControlPlane handles both (a result, or the child's exit, ends the stopped iteration).

#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
