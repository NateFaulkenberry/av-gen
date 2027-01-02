// U-20: the Claude Code control plane's own behaviour, through the real bridge with the fake `claude`
// (tests/integration/fake_claude_rig.hpp): the child's process and environment, a usage limit as a pause that keeps
// the iteration's transaction open (resumed on another account as one undo, or stopped and kept or undone), a needed
// sign-in, resume by the transcript's absolute path, the turn cap, the minimum CLI version, and one child per project.

#include "ai/claude_session.hpp"
#include "ai/claude_usage.hpp"
#include "ai/control_plane.hpp"
#include "api/attach_endpoint.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fake::Call setParam(std::string id, std::string path, double value) {
    return fake::Call{std::move(id), "parameter.set", json{{"path", std::move(path)}, {"value", value}}};
}

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    Rig() {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
    }
    ~Rig() { plane.shutdown(); }

    double param(const char* path) { return static_cast<double>(engine.params().find(path)->baseComponent(0)); }

    bool runUntil(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state, double seconds = 30.0) {
        REQUIRE(task != nullptr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (task->state() != state && !task->finished()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        if (task->state() != state) {
            std::string trail;
            for (const ai::Activity& a : task->activities()) {
                trail += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 200) + "] | ";
            }
            UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error
                                   << "; activities: " << trail);
        }
        return task->state() == state;
    }
};

std::size_t count(const std::vector<ai::Activity>& activities, ai::ActivityKind kind) {
    return static_cast<std::size_t>(
        std::count_if(activities.begin(), activities.end(), [kind](const ai::Activity& a) { return a.kind == kind; }));
}

} // namespace

TEST_CASE("The claude child: Studio's argv and environment, the project folder, its own process group, no ticket in "
          "argv, mcp.json gone once attached",
          "[integration][ai][claude][u20]") {
    Rig r;
    const fs::path project = r.rig.root / "Tide";
    fs::create_directories(project);
    r.plane.setProject(project);
    r.rig.script({fake::Turn{"Looking.", {fake::Call{"c1", "project.get_state", json::object()}}}, fake::Turn{"Done."}});
    auto task = r.plane.submit("look");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));

    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 1);
    const json& start = starts[0];
    CHECK(start.at("leaked").empty());
    CHECK(start.at("configDir") == r.rig.account("acc-a").string());
    CHECK(start.at("projectDirName") == ai::claudeProjectKey(project));
    CHECK(fs::path(start.at("cwd").get<std::string>()) == fs::weakly_canonical(project));
    CHECK(start.at("pgid") == start.at("pid")); // its own process group
    const auto argv = start.at("argv").get<std::vector<std::string>>();
    CHECK(fake::Rig::flag(argv, "--add-dir") == project.string());
    // ADR-2413: delegation is on by default, so the agents' own servers are allowed as well (the main thread cannot see them).
    // ADR-3101: the session's own tool-results folder is readable too (the session id is the launch's own).
    const std::string session = fake::Rig::flag(argv, "--session-id");
    REQUIRE_FALSE(session.empty());
    const fs::path toolResults = r.rig.account("acc-a") / "projects" / ai::claudeProjectKey(project) / session / "tool-results";
    CHECK(fake::Rig::flag(argv, "--allowedTools") ==
          "mcp__avgen__*,Read(/" + project.string() + "/**),Read(/" + toolResults.string() +
              "/**),WebSearch,WebFetch,TaskStop,mcp__avgen-engine__*,mcp__avgen-art__*,mcp__avgen-reviewer__*");
    // ADR-3085: the closed places are denied on every launch, readable folders or none.
    CHECK(fake::Rig::flag(argv, "--disallowedTools").find("/.ssh/**)") != std::string::npos);
    CHECK(fake::Rig::flag(argv, "--max-turns").empty()); // ADR-2652: no turn cap
    for (const std::string& a : argv) {
        CHECK(a.find("AVGEN_ATTACH_TICKET") == std::string::npos);
    }
    // The relay was started from mcp.json with the ticket in its env block; the file is deleted once it attached.
    const auto mcp = r.rig.records("mcp-config");
    REQUIRE(mcp.size() == 1);
    CHECK(mcp[0].at("ok") == true);
    CHECK(mcp[0].at("envKeys") == 1);
    const fs::path mcpFile = fake::Rig::flag(argv, "--mcp-config");
    CHECK_FALSE(fs::exists(mcpFile));
    // The transcript is where Claude Code keeps it for this account and project; the lock beside it while it runs.
    const fs::path transcriptDir = r.rig.account("acc-a") / "projects" / ai::claudeProjectKey(project);
    CHECK(fs::exists(transcriptDir / (r.plane.conversation().claudeSession + ".jsonl")));
    CHECK(fs::exists(transcriptDir / "avgen-child.lock"));
    r.plane.shutdown();
    CHECK_FALSE(fs::exists(transcriptDir / "avgen-child.lock"));
}

TEST_CASE("A usage limit pauses the iteration with its transaction open; resumed on another account it is one undo",
          "[integration][ai][claude][u20]") {
    Rig r;
    // A composition, so the iteration's undo has a document to restore (Cmd+Z edits compositions).
    REQUIRE(r.engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    const double fogBefore = r.param("scene/volumeDensity");
    const double brightBefore = r.param("scene/brightness");
    r.rig.script({
        fake::Turn{"Making it bigger.", {setParam("c1", "scene/volumeDensity", 0.3)}},
        fake::Turn{"", {}, "", json{{"limit", true}}},
        // After the switch: the rest of the request.
        fake::Turn{"Continuing: brighter too.", {setParam("c2", "scene/brightness", 1.7)}},
        fake::Turn{"Bigger and brighter."},
    });
    auto task = r.plane.submit("make it bigger and brighter");
    REQUIRE(r.runUntil(task, ai::TaskState::Paused));
    // A pause, never a failure: nothing is rolled back and the transaction is still open.
    CHECK_FALSE(task->finished());
    CHECK(r.plane.runner().transactionOpen());
    CHECK_THAT(r.param("scene/volumeDensity"), WithinAbs(0.3, 1e-5));
    CHECK(r.edits.history().undoSize() == 0);
    const auto pause = task->pause();
    REQUIRE(pause);
    CHECK(pause->reason == ai::TaskPause::Reason::UsageLimit);
    CHECK(pause->account == "acc-a");
    CHECK(pause->message.find("weekly limit") != std::string::npos);
    CHECK(pause->rateLimitType == "seven_day");
    REQUIRE(pause->resetsAt);
    // The usage meter's source.
    REQUIRE(r.plane.rateLimits().contains("acc-a"));
    CHECK(r.plane.rateLimits().at("acc-a").rejected());
    // One task at a time: a paused one holds the place.
    CHECK(r.plane.submit("something else") == nullptr);

    // "Switch to B and resume": a new child on account B, resuming A's transcript by its absolute path.
    r.rig.apply(r.plane, "acc-b");
    REQUIRE(r.plane.resumeCurrentTask());
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(1.7, 1e-5));
    CHECK_THAT(r.param("scene/volumeDensity"), WithinAbs(0.3, 1e-5));
    const ai::TaskOutcome outcome = task->outcome();
    CHECK(outcome.success);
    CHECK(outcome.toolCalls == 2);
    CHECK(outcome.summary.rfind("Bigger and brighter.", 0) == 0);
    // One iteration, one undo, across both accounts.
    REQUIRE(r.edits.history().undoSize() == 1);
    CHECK(r.edits.history().undoLabel() == "make it bigger and brighter");
    CHECK(count(task->activities(), ai::ActivityKind::TransactionOpened) == 1);
    CHECK(count(task->activities(), ai::ActivityKind::TransactionCommitted) == 1);

    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    CHECK(starts[1].at("configDir") == r.rig.account("acc-b").string());
    const auto argv = starts[1].at("argv").get<std::vector<std::string>>();
    const fs::path resumed = fake::Rig::flag(argv, "--resume");
    CHECK(resumed.is_absolute());
    CHECK(resumed.parent_path().parent_path().parent_path() == r.rig.account("acc-a")); // A's file, in place
    const auto again = r.rig.records("resumed");
    REQUIRE(again.size() == 1);
    CHECK(again[0].at("priorUserMessages") == 1); // the context came along
    const auto users = r.rig.userMessages();
    REQUIRE(users.size() == 2);
    CHECK(users[1].find("account changed after a usage limit") != std::string::npos);
    CHECK(r.plane.conversation().account == "acc-b");

    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK_THAT(r.param("scene/volumeDensity"), WithinAbs(fogBefore, 1e-5));
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(brightBefore, 1e-5));
}

TEST_CASE("A paused iteration stops and keeps its changes, or stops and undoes them", "[integration][ai][claude][u20]") {
    Rig r;
    const double before = r.param("orb/scale");
    r.rig.script({fake::Turn{"Bigger.", {setParam("c1", "orb/scale", 4.0)}}, fake::Turn{"", {}, "", json{{"limit", true}}}});
    SECTION("keep") {
        auto task = r.plane.submit("bigger");
        REQUIRE(r.runUntil(task, ai::TaskState::Paused));
        REQUIRE(r.plane.stopCurrentTask(true));
        CHECK(task->state() == ai::TaskState::Completed);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(4.0, 1e-5));
        CHECK(r.edits.history().undoSize() == 1);
        CHECK(task->outcome().changedTargets == std::vector<std::string>{"orb/scale"});
    }
    SECTION("undo") {
        auto task = r.plane.submit("bigger");
        REQUIRE(r.runUntil(task, ai::TaskState::Paused));
        REQUIRE(r.plane.stopCurrentTask(false));
        CHECK(task->state() == ai::TaskState::Cancelled);
        CHECK(task->outcome().rolledBack);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(before, 1e-5));
        CHECK(r.edits.history().undoSize() == 0);
    }
    CHECK_FALSE(r.plane.resumeCurrentTask()); // nothing is paused any more
}

TEST_CASE("Not signed in is a pause that says so, not a failure", "[integration][ai][claude][u20]") {
    Rig r;
    r.rig.script({fake::Turn{"", {}, "", json{{"authFailure", true}}}, fake::Turn{"Signed in now; nothing to do."}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Paused));
    const auto pause = task->pause();
    REQUIRE(pause);
    CHECK(pause->reason == ai::TaskPause::Reason::SignIn);
    CHECK(pause->message.find("Not logged in") != std::string::npos);
    REQUIRE(r.plane.resumeCurrentTask());
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(r.rig.userMessages().back().find("signed in again") != std::string::npos);
}

TEST_CASE("After the child closes, the next request resumes the conversation from its transcript's path",
          "[integration][ai][claude][u20]") {
    Rig r;
    r.rig.script({fake::Turn{"First.", {setParam("c1", "orb/scale", 2.0)}}, fake::Turn{"One."},
                  fake::Turn{"Second.", {setParam("c2", "orb/scale", 2.5)}}, fake::Turn{"Two."}});
    auto first = r.plane.submit("one");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    const std::string session = r.plane.conversation().claudeSession;
    REQUIRE_FALSE(session.empty());
    // The idle close (or a usage limit): the input closes and the child ends.
    REQUIRE(r.plane.claudeSession() != nullptr);
    r.plane.claudeSession()->closeInput();
    auto second = r.plane.submit("two");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(second->outcome().summary.rfind("Two.", 0) == 0);
    CHECK(r.plane.conversation().claudeSession == session);
    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    const auto argv0 = starts[0].at("argv").get<std::vector<std::string>>();
    const auto argv1 = starts[1].at("argv").get<std::vector<std::string>>();
    CHECK(fake::Rig::flag(argv0, "--session-id") == session);
    CHECK(fs::path(fake::Rig::flag(argv1, "--resume")).filename() == session + ".jsonl");
    const auto resumed = r.rig.records("resumed");
    REQUIRE(resumed.size() == 1);
    CHECK(resumed[0].at("priorUserMessages") == 1);
    // Two iterations, two undos.
    CHECK(r.edits.history().undoSize() == 2);
}

TEST_CASE("A conversation begun before any project is open is adopted by the project that opens, not restarted",
          "[integration][ai][claude][u20][adopt]") {
    Rig r; // no project: the first request runs in the plane's scratch folder
    r.rig.script({fake::Turn{"First.", {setParam("c1", "orb/scale", 2.0)}}, fake::Turn{"One."},
                  fake::Turn{"Second.", {setParam("c2", "orb/scale", 2.5)}}, fake::Turn{"Two."}});
    auto first = r.plane.submit("one");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    CHECK(first->outcome().summary.rfind("One.", 0) == 0);
    const std::string session = r.plane.conversation().claudeSession;
    REQUIRE_FALSE(session.empty());
    // Create adopts the project the first request made (no journal session for it yet).
    const fs::path project = r.rig.root / "Adopted";
    fs::create_directories(project);
    r.plane.setProject(project);
    auto second = r.plane.submit("two");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    // The second iteration continues the script -- it is not iteration 1 replayed by a fresh conversation.
    CHECK(second->outcome().summary.rfind("Two.", 0) == 0);
    CHECK(r.plane.conversation().claudeSession == session);
    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    const auto argv1 = starts[1].at("argv").get<std::vector<std::string>>();
    CHECK(fs::path(fake::Rig::flag(argv1, "--resume")).filename() == session + ".jsonl");
    CHECK(fs::weakly_canonical(fs::path(starts[1].at("cwd").get<std::string>())) == fs::weakly_canonical(project));
    REQUIRE(r.rig.records("resumed").size() == 1);
    CHECK(r.rig.records("resumed")[0].at("priorUserMessages") == 1);
    CHECK(r.edits.history().undoSize() == 2);
}

TEST_CASE("The conversation goes on when the project's folder is renamed", "[integration][ai][claude][moved][adr3414]") {
    Rig r;
    const fs::path project = r.rig.root / "Tide.avgen";
    const fs::path now = r.rig.root / "Reef.avgen";
    fs::create_directories(project);
    r.plane.setProject(project);
    r.rig.script({fake::Turn{"One."}, fake::Turn{"Two."}});
    REQUIRE(r.runUntil(r.plane.submit("one"), ai::TaskState::Completed));
    const std::string session = r.plane.conversation().claudeSession;
    const std::uint64_t generation = r.plane.conversation().generation;
    fs::rename(project, now);
    SECTION("while it is open") { r.plane.projectMoved(now); }
    SECTION("opened again, and renamed before the first message") {
        r.plane.claudeSession()->stop();
        r.plane.setProject(r.rig.root);
        r.rig.script({fake::Turn{"One."}, fake::Turn{"Two."}});
        r.plane.setProject(project, session);
        r.plane.projectMoved(now);
    }
    auto second = r.plane.submit("two");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(second->outcome().summary.rfind("Two.", 0) == 0);
    CHECK(r.plane.conversation().claudeSession == session);
    CHECK(r.plane.conversation().generation == generation);
    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    const auto argv = starts[1].at("argv").get<std::vector<std::string>>();
    CHECK(fs::path(fake::Rig::flag(argv, "--resume")).filename() == session + ".jsonl");
    CHECK(fake::Rig::flag(argv, "--add-dir") == now.string());
}

TEST_CASE("Moving from one open project to another still starts a new conversation", "[integration][ai][claude][u20][adopt]") {
    Rig r;
    const fs::path a = r.rig.root / "A";
    const fs::path b = r.rig.root / "B";
    fs::create_directories(a);
    fs::create_directories(b);
    r.plane.setProject(a);
    r.rig.script({fake::Turn{"In A."}, fake::Turn{"In B."}});
    auto first = r.plane.submit("a");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    const std::string sessionA = r.plane.conversation().claudeSession;
    r.plane.setProject(b);
    auto second = r.plane.submit("b");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(r.plane.conversation().claudeSession != sessionA);
    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    CHECK(fake::Rig::flag(starts[1].at("argv").get<std::vector<std::string>>(), "--resume").empty());
}

TEST_CASE("A conversation named by the journal is resumed when the project is reopened", "[integration][ai][claude][u20]") {
    Rig r;
    const fs::path project = r.rig.root / "Reopened";
    fs::create_directories(project);
    r.plane.setProject(project);
    r.rig.script({fake::Turn{"Hi."}, fake::Turn{"Hi again."}});
    auto first = r.plane.submit("hi");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    const std::string session = r.plane.conversation().claudeSession;
    r.plane.claudeSession()->stop();
    // Another project, then back, naming the session as the journal would.
    const fs::path other = r.rig.root / "Other";
    fs::create_directories(other);
    r.plane.setProject(other);
    r.plane.setProject(project, session);
    auto second = r.plane.submit("hi again");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(r.plane.conversation().claudeSession == session);
    CHECK(r.rig.records("resumed").size() == 1);
}

TEST_CASE("No turn cap: Claude Code runs without --max-turns and every turn runs", "[integration][ai][claude][adr2652]") {
    Rig r;
    std::vector<fake::Turn> turns;
    for (int i = 0; i < 6; ++i) {
        turns.push_back(fake::Turn{"Again.", {setParam("c" + std::to_string(i), "orb/scale", 1.0 + i)}});
    }
    turns.push_back(fake::Turn{"Done.", {}});
    r.rig.script(turns);
    auto task = r.plane.submit("keep going");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(fake::Rig::flag(r.rig.argv(), "--max-turns").empty());
    CHECK(task->outcome().toolCalls == 6);
    CHECK(r.edits.history().undoSize() == 1);
}

TEST_CASE("A Claude Code older than the minimum is refused with a sentence that says so", "[integration][ai][claude][u20]") {
    Rig r;
    ai::ClaudeSetup setup = r.rig.setup("acc-a");
    setup.extraEnvironment.emplace_back("AVGEN_FAKE_CLAUDE_VERSION", "2.1.200");
    r.plane.setClaude(setup);
    r.rig.script({fake::Turn{"Never.", {setParam("c1", "orb/scale", 9.0)}}, fake::Turn{"No."}});
    auto task = r.plane.submit("anything");
    REQUIRE(r.runUntil(task, ai::TaskState::Failed));
    CHECK(task->outcome().error.find("older than 2.1.318") != std::string::npos);
    CHECK(task->outcome().toolCalls == 0);
}

TEST_CASE("One child per project: a lock held by another live Studio refuses, a stale child is ended",
          "[integration][ai][claude][u20]") {
    Rig r;
    const fs::path project = r.rig.root / "Locked";
    fs::create_directories(project);
    r.plane.setProject(project);
    const fs::path dir = r.rig.account("acc-a") / "projects" / ai::claudeProjectKey(project);
    fs::create_directories(dir);
    r.rig.script({fake::Turn{"Fine."}, fake::Turn{"Fine again."}});

    SECTION("another live Studio") {
        // The test's own parent stands in for a Studio that is still running.
        const pid_t other = ::getppid();
        std::ofstream(dir / "avgen-child.lock")
            << json{{"pid", 999999}, {"start", 1}, {"owner", other}, {"ownerStart", *api::processStartTime(other)}}.dump();
        auto task = r.plane.submit("hello");
        REQUIRE(r.runUntil(task, ai::TaskState::Failed));
        CHECK(task->outcome().error.find("another AV Gen") != std::string::npos);
    }
    SECTION("a child a crashed Studio left behind") {
        // A "stale child": a sleeper in its own process group, recorded with an owner that no longer exists.
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attr, 0);
        int in[2];
        REQUIRE(::pipe(in) == 0);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        posix_spawn_file_actions_addclose(&actions, in[1]);
        const char* argv[] = {AVGEN_ATTACH_HELPER, "sleep", nullptr};
        pid_t stale = -1;
        REQUIRE(::posix_spawn(&stale, AVGEN_ATTACH_HELPER, &actions, &attr, const_cast<char**>(argv), environ) == 0);
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        ::close(in[0]);
        const auto start = api::processStartTime(stale);
        REQUIRE(start);
        std::ofstream(dir / "avgen-child.lock")
            << json{{"pid", stale}, {"start", *start}, {"owner", 999999}, {"ownerStart", 1}}.dump();
        auto task = r.plane.submit("hello");
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        int status = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        pid_t reaped = 0;
        while (reaped == 0 && std::chrono::steady_clock::now() < deadline) {
            reaped = ::waitpid(stale, &status, WNOHANG);
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        CHECK(reaped == stale);
        CHECK(WIFSIGNALED(status));
        ::close(in[1]);
        if (reaped != stale) {
            ::kill(stale, SIGKILL); // ours: spawned above
            ::waitpid(stale, &status, 0);
        }
    }
}

TEST_CASE("A rate-limit warning is recorded for the account's usage meter and changes nothing else",
          "[integration][ai][claude][u20]") {
    Rig r;
    r.rig.script({fake::Turn{"Fine.", {}, "",
                             json{{"rateLimit", json{{"status", "allowed_warning"}, {"utilization", 0.92},
                                                     {"rateLimitType", "five_hour"}}},
                                  {"apiRetry", "rate_limit"}}}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto limits = r.plane.rateLimits();
    REQUIRE(limits.contains("acc-a"));
    CHECK(limits.at("acc-a").status == "allowed_warning");
    CHECK(limits.at("acc-a").rateLimitType == "five_hour");
    bool retried = false;
    for (const ai::Activity& a : task->activities()) {
        retried = retried || a.title == "Claude Code is retrying";
    }
    CHECK(retried);
}

TEST_CASE("Every tool offered to Claude Code has an input schema an MCP client accepts", "[integration][ai][claude][u20]") {
    // Claude Code validates tools/list as a whole: one tool whose inputSchema.properties is not an object and none of
    // AV Gen's tools reach the model.
    app::Engine engine{app::EngineMode::Offline};
    ai::ControlPlane plane(engine, nullptr);
    for (const ai::Tool* tool : plane.tools().all()) {
        INFO(tool->definition.name);
        const json& schema = tool->definition.inputSchema;
        REQUIRE(schema.is_object());
        CHECK(schema.value("type", "") == "object");
        CHECK(schema.contains("properties"));
        CHECK(schema["properties"].is_object());
    }
}

// ---- U-20 follow-ups: the journal-primed fallback (OQ6), the forced end after a limit, the usage file -------------

namespace {

std::string userText(const fake::Rig& rig, std::size_t n) {
    const auto users = rig.userMessages();
    return n < users.size() ? users[n] : std::string{};
}

bool waitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return true;
}

} // namespace

TEST_CASE("A lost transcript starts a new session briefed from the journal, and says it is a summary",
          "[integration][ai][claude][u20][oq6]") {
    Rig r;
    r.plane.setPrimer([] { return std::string("#1 request: make the orb bigger\n   outcome: completed -- PRIMED-FROM-JOURNAL\n"); });
    r.rig.script({fake::Turn{"One.", {setParam("c1", "orb/scale", 2.0)}}, fake::Turn{"Done one."},
                  fake::Turn{"Two.", {setParam("c2", "orb/scale", 2.5)}}, fake::Turn{"Done two."}});
    auto first = r.plane.submit("make the orb bigger");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    CHECK_FALSE(first->contextSummarised());
    const std::string lost = r.plane.conversation().claudeSession;
    const auto gen = r.plane.conversation().generation;
    // The transcript goes (another machine, deleted); the child has ended.
    r.plane.claudeSession()->stop();
    const auto transcript = r.plane.claudeSession()->transcriptFor(lost);
    REQUIRE(transcript);
    fs::remove(*transcript);

    auto second = r.plane.submit("and a little more");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(second->contextSummarised());
    const ai::ClaudeConversation c = r.plane.conversation();
    CHECK(c.summarised);
    CHECK(c.replaced == lost);
    CHECK(c.claudeSession != lost);
    CHECK(c.generation > gen); // Create writes the new session to the journal on this
    bool noted = false;
    for (const ai::Activity& a : second->activities()) {
        noted = noted || a.title == "Context carried as a summary";
    }
    CHECK(noted);
    // The new session's first message carries the brief, then the request.
    const std::string m = userText(r.rig, 1);
    CHECK(m.find("not verbatim") != std::string::npos);
    CHECK(m.find("PRIMED-FROM-JOURNAL") != std::string::npos);
    CHECK(m.find("and a little more") != std::string::npos);
    const auto starts = r.rig.records("start");
    REQUIRE(starts.size() == 2);
    CHECK(fake::Rig::flag(starts[1].at("argv").get<std::vector<std::string>>(), "--session-id") == c.claudeSession);
}

TEST_CASE("A transcript Claude Code refuses to resume is replaced by a new session briefed from the journal",
          "[integration][ai][claude][u20][oq6]") {
    Rig r;
    r.plane.setPrimer([] { return std::string("#1 request: first\n   outcome: completed -- REFUSED-BRIEF\n"); });
    r.rig.script({fake::Turn{"One."}, fake::Turn{"Two."}});
    auto first = r.plane.submit("first");
    REQUIRE(r.runUntil(first, ai::TaskState::Completed));
    const std::string lost = r.plane.conversation().claudeSession;
    r.plane.claudeSession()->stop();
    const auto transcript = r.plane.claudeSession()->transcriptFor(lost);
    REQUIRE(transcript);
    std::ofstream(*transcript, std::ios::trunc) << "not a transcript\n";

    auto second = r.plane.submit("second");
    REQUIRE(r.runUntil(second, ai::TaskState::Completed));
    CHECK(second->contextSummarised());
    CHECK(r.rig.records("resume-refused").size() == 1);
    CHECK(r.plane.conversation().replaced == lost);
    CHECK(r.plane.conversation().claudeSession != lost);
    const auto users = r.rig.userMessages();
    REQUIRE(users.size() == 2);
    CHECK(users[1].find("REFUSED-BRIEF") != std::string::npos);
}

TEST_CASE("A journal session with no transcript anywhere is briefed afresh on its first message",
          "[integration][ai][claude][u20][oq6]") {
    Rig r;
    const fs::path project = r.rig.root / "Moved";
    fs::create_directories(project);
    r.plane.setProject(project, "11111111-2222-4333-8444-555555555555"); // the journal's, from another machine
    r.plane.setPrimer([] { return std::string("#1 request: from the other machine\n"); });
    r.rig.script({fake::Turn{"Hello."}});
    auto task = r.plane.submit("carry on");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(task->contextSummarised());
    CHECK(r.plane.conversation().replaced == "11111111-2222-4333-8444-555555555555");
    CHECK(userText(r.rig, 0).find("from the other machine") != std::string::npos);
}

TEST_CASE("After a usage limit, a child that does not end is terminated, its process group only",
          "[integration][ai][claude][u20]") {
    Rig r;
    ai::ClaudeSetup setup = r.rig.setup("acc-a");
    setup.limitGrace = std::chrono::milliseconds{300};
    r.plane.setClaude(setup);
    SECTION("SIGTERM is enough") {
        r.rig.script({fake::Turn{"", {}, "", json{{"limit", true}, {"hangOnLimit", "hang"}}}});
        auto task = r.plane.submit("anything");
        REQUIRE(r.runUntil(task, ai::TaskState::Paused));
        // The child writes this just after the limit it reports, so the pause can be seen first.
        REQUIRE(waitUntil([&] { return r.rig.records("hanging").size() == 1; }, std::chrono::seconds{2}));
        CHECK(waitUntil([&] { return !r.plane.claudeSession()->running(); }, std::chrono::seconds{5}));
        CHECK(r.rig.records("signal").empty()); // it did not get to log: SIGTERM ended it
    }
    SECTION("SIGKILL when SIGTERM is ignored") {
        r.rig.script({fake::Turn{"", {}, "", json{{"limit", true}, {"hangOnLimit", "ignoreTerm"}}}});
        auto task = r.plane.submit("anything");
        REQUIRE(r.runUntil(task, ai::TaskState::Paused));
        CHECK(waitUntil([&] { return !r.plane.claudeSession()->running(); }, std::chrono::seconds{8}));
        CHECK(waitUntil([&] { return !r.rig.records("signal").empty(); }, std::chrono::seconds{2}));
    }
    // The pause is untouched: the transaction is still open, the task still Paused.
    CHECK(r.plane.currentTask()->state() == ai::TaskState::Paused);
}

TEST_CASE("Rate-limit events are written to the account's usage file", "[integration][ai][claude][u20]") {
    Rig r;
    ai::ClaudeSetup setup = r.rig.setup("acc-a");
    setup.usageDir = r.rig.root / "usage";
    r.plane.setClaude(setup);
    r.rig.script({fake::Turn{"Fine.", {}, "",
                             json{{"rateLimit", json{{"status", "allowed_warning"}, {"utilization", 0.93},
                                                     {"rateLimitType", "seven_day"}, {"resetsAt", 1795000000}}}}}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    const auto usage = ai::readClaudeUsage(setup.usageDir, "acc-a");
    REQUIRE(usage.has_value());
    CHECK(usage->info.status == "allowed_warning");
    CHECK(usage->info.utilization == 0.93);
    CHECK(usage->info.rateLimitType == "seven_day");
    CHECK_FALSE(usage->seenAt.empty());
}

TEST_CASE("The weekly share comes from the seven-day window, whichever window the event names",
          "[integration][ai][claude][usage]") {
    Rig r;
    ai::ClaudeSetup setup = r.rig.setup("acc-a");
    setup.usageDir = r.rig.root / "usage";
    r.plane.setClaude(setup);
    const auto window = [](double share) { return json{{"status", "allowed"}, {"utilization", share}, {"resetsAt", 4102444800.0}}; };
    r.rig.script({fake::Turn{"Fine.", {}, "",
                             json{{"rateLimit", json{{"status", "allowed"}, {"rateLimitType", "five_hour"},
                                                     {"unifiedWindows", {{"five_hour", window(0.17)},
                                                                         {"seven_day", window(0.58)}}}}}}}});
    auto task = r.plane.submit("hello");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(avgen::ui::workspace::weeklyUtilisation(&r.plane) == 0.58);
}
