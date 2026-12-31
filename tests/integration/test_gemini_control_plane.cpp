// ADR-3400: Studio's assistant on Gemini, through the real session, sandbox, hook, relay and tool runner. The model is the
// stand-in agy's script (tests/tools/fake_agy.cpp): no real `agy`, no account and no network.

#include "ai/claude_session.hpp"
#include "ai/control_plane.hpp"
#include "ai/gemini_roles.hpp"
#include "ai/run_processes.hpp"
#include "ai/web_tools.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"
#include "integration/gemini_rig.hpp"
#include "support/web_server.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>
#include <cstdlib>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <fstream>
#include <regex>
#include <set>
#include <thread>

#include <mach-o/dyld.h>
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

constexpr const char* kPath = "scene/brightness";
constexpr double kUnit = 20.0; // the tests' numbers, for a value near 1

json mcp(const std::string& tool, json arguments = json::object()) {
    // "{server}": the stand-in puts in its role's own, as agy's model would.
    return gemini::call("call_mcp_tool", json{{"ServerName", "{server}"}, {"ToolName", tool}, {"Arguments", std::move(arguments)}});
}
json set(double value) { return mcp("parameter_set", json{{"path", kPath}, {"value", value / kUnit}}); }
json turn(std::string text, json tools = json::array(), json more = json::object()) {
    more["text"] = std::move(text);
    more["tools"] = std::move(tools);
    return more;
}
json turns(std::vector<json> list) { return json{{"mcp", true}, {"ids", true}, {"turns", std::move(list)}}; }
json start(const std::string& role, const std::string& description = "a piece") {
    return mcp("agent_start", json{{"role", role}, {"description", description}, {"prompt", "Do " + description + "."}});
}
const json kLeft{{"command", {{"name", "usage"}, {"data", {{"groups", json::array({{{"name", "Gemini Models"}, {"buckets", json::array({{{"id", "gemini-weekly"}, {"window", "weekly"}, {"remaining_fraction", 0.5}, {"reset_time", "2027-01-06T03:00:04Z"}}})}}})}}}}}, {"status", "SUCCESS"}};

// A process that is there and is not a zombie.
bool lives(int pid) { return pid > 0 && api::processStartTime(pid).has_value(); }

struct Studio {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    gemini::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    explicit Studio(const std::string& name, const testsupport::WebServer* site = nullptr) : rig(name), plane(engine, &jobs, options(site)) {
        // A composition, so that undo has a document to restore.
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json").has_value());
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        plane.setReadableFolders({rig.shelf.string()}, rig.access());
        plane.setGemini(setup());
        plane.setProject(rig.project);
        plane.allowProjectForGemini(rig.project);
        REQUIRE(plane.setAssistant(ai::AssistantKind::Gemini));
    }
    ~Studio() { plane.shutdown(); }

    // With `site`, pages come from the tests' own server (support/web_server.hpp).
    static api::SessionOptions options(const testsupport::WebServer* site) {
        api::SessionOptions o = ai::studioSessionOptions();
        if (site != nullptr) {
            o.webFetchPolicy = std::make_shared<const assets::WebFetchPolicy>(site->policy());
        }
        return o;
    }

    ai::GeminiSetup setup() const {
        ai::GeminiSetup s;
        s.executable = AVGEN_FAKE_AGY;
        s.signer = gemini::kFakeSigned;
        s.home = rig.home;
        s.effort = "low";
        s.noticeAccepted = true;
        s.usageDir = rig.root / "usage";
        s.limitGrace = std::chrono::milliseconds{1500};
        s.extraEnvironment = {{"AVGEN_FAKE_AGY_SCRIPT", rig.scriptFile().string()}, {"AVGEN_FAKE_AGY_LOG", rig.logFile().string()}};
        return s;
    }
    double value() { return static_cast<double>(engine.params().find(kPath)->baseComponent(0)) * kUnit; }

    bool until(const std::function<bool()>& what, double seconds = 40.0) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!what()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > end) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }
    bool ends(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state) {
        REQUIRE(task != nullptr);
        const bool there = until([&] { return task->state() == state || task->finished(); });
        plane.pump();
        std::string trail;
        for (const ai::Activity& a : task->activities()) {
            trail += a.title + " [" + a.detail.substr(0, 300) + "] | ";
        }
        UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error << "; " << trail);
        return there && task->state() == state;
    }
    // Every agy that answered, by its own number.
    std::vector<int> agys() const {
        std::vector<int> out;
        for (const json& r : rig.records("conversation")) {
            out.push_back(r.value("pid", -1));
        }
        return out;
    }
    std::size_t living() const {
        std::size_t n = 0;
        for (const int pid : agys()) {
            n += lives(pid) ? 1 : 0;
        }
        return n;
    }
    std::vector<std::string> told(const std::string& role = "orchestrator") const {
        std::vector<std::string> out;
        for (const json& r : rig.records("user")) {
            if (r.value("role", "") == role) {
                out.push_back(r.value("text", ""));
            }
        }
        return out;
    }
    fs::path runs() const {
        return fs::canonical(fs::temp_directory_path()) / "avgen-gemini" / ai::claudeProjectKey(rig.project);
    }
};

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

} // namespace

// ---- one assistant ------------------------------------------------------------------------------------------------------

TEST_CASE("Gemini works on the project through AV Gen's tools, as one undo", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_works");
    json script = turns({turn("Wider now.", json::array({set(70.0), mcp("files_list", json{{"folder", s.rig.shelf.string()}})})), turn("You are welcome.")});
    script["usage"] = kLeft;
    s.rig.script(script);
    const double before = s.value();
    auto task = s.plane.submit("make it wider");
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(task->outcome().summary == "Wider now.");
    CHECK(task->assistant() == ai::AssistantKind::Gemini);
    CHECK_THAT(s.value(), WithinAbs(70.0, 1e-3));
    REQUIRE(s.edits.history().undoSize() == 1);
    REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
    CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
    CHECK(s.edits.history().undoSize() == 0);

    for (const json& t : s.rig.records("tool")) {
        INFO(t.dump());
        CHECK(t.value("ok", false));
    }
    REQUIRE(s.rig.records("tool").size() == 2);
    CHECK(has(s.rig.records("tool")[1].value("text", ""), "ref.txt"));
    // What it was offered: Studio's own way to look around and to start agents, and none of the application tools.
    const auto offered = s.rig.records("mcp").at(0).at("tools").get<std::set<std::string>>();
    for (const char* tool : {"parameter_set", "files_list", "files_search", "agent_start", "agent_stop", "agent_list", "project_save", "web_read_page"}) {
        INFO(tool);
        CHECK(offered.contains(tool));
    }
    for (const char* tool : {"blender_run", "project_open", "transaction_begin"}) {
        INFO(tool);
        CHECK_FALSE(offered.contains(tool));
    }
    // The next message goes to the same process, and the project's state goes with it.
    auto second = s.plane.submit("thanks");
    REQUIRE(s.ends(second, ai::TaskState::Completed));
    CHECK(second->outcome().summary == "You are welcome.");
    CHECK(s.agys().size() == 1);
    REQUIRE(s.told().size() == 2);
    CHECK(has(s.told()[1], "<current-project>"));
    CHECK_FALSE(has(s.told()[1], "another assistant"));

    // What is left of the allowance, for the meter.
    REQUIRE(s.until([&] { return s.plane.rateLimits().contains("gemini"); }));
    const ai::RateLimitInfo left = s.plane.rateLimits().at("gemini");
    CHECK(left.status == "allowed");
    CHECK(left.rateLimitType == "seven_day");
    CHECK_THAT(left.utilization.value_or(-1), WithinAbs(0.5, 1e-9));
    CHECK(left.resetsAt == 1799204404.0);

    s.plane.shutdown();
    CHECK(s.living() == 0);
    CHECK_FALSE(fs::exists(s.runs() / "main"));
    CHECK_FALSE(fs::exists(s.runs().string() + ".lock"));
}

TEST_CASE("Nothing starts and nothing is sent before the person agreed to what goes to Google", "[integration][ai][gemini][gemini-plane][security]") {
    Studio s("plane_agree");
    s.rig.script(turns({turn("hello")}));
    ai::GeminiSetup setup = s.setup();
    setup.noticeAccepted = false;
    s.plane.setGemini(setup);
    auto task = s.plane.submit("hello");
    REQUIRE(s.ends(task, ai::TaskState::Failed));
    CHECK(has(task->outcome().error, "Google"));

    s.plane.setGemini(s.setup());
    s.plane.allowProjectForGemini(std::nullopt); // this project was not agreed to
    task = s.plane.submit("hello");
    REQUIRE(s.ends(task, ai::TaskState::Failed));
    CHECK(has(task->outcome().error, "this project"));
    CHECK(s.rig.records("start").empty());

    s.plane.allowProjectForGemini(s.rig.project);
    CHECK(s.ends(s.plane.submit("hello"), ai::TaskState::Completed));
}

TEST_CASE("A first step that took far too much is in the log, once", "[integration][ai][gemini][gemini-plane]") {
    Studio s("heavy");
    s.rig.script(turns({turn("one", json::array(), json{{"inputTokens", 65000}}), turn("two", json::array(), json{{"inputTokens", 65000}})}));
    auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
    auto& sinks = spdlog::default_logger()->sinks();
    sinks.push_back(sink);
    auto task = s.plane.submit("go");
    const bool first = s.ends(task, ai::TaskState::Completed);
    auto more = s.plane.submit("again");
    const bool second = s.ends(more, ai::TaskState::Completed);
    std::erase(sinks, spdlog::sink_ptr(sink));
    REQUIRE(first);
    REQUIRE(second);
    const auto lines = sink->last_formatted();
    CHECK(std::ranges::count_if(lines, [](const std::string& l) { return l.find("65000 new tokens") != std::string::npos; }) == 1);
}

TEST_CASE("Another Gemini model goes on with the same conversation", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_resume");
    s.rig.script(turns({turn("one")}));
    REQUIRE(s.ends(s.plane.submit("one"), ai::TaskState::Completed));
    const std::string id = s.plane.geminiConversation().claudeSession;
    REQUIRE_FALSE(id.empty());
    ai::GeminiSetup setup = s.setup();
    setup.model = "gemini-4-hydrogen";
    s.plane.setGemini(setup);
    REQUIRE(s.ends(s.plane.submit("two"), ai::TaskState::Completed));
    const auto runs = s.rig.records("conversation");
    REQUIRE(runs.size() == 2);
    CHECK(runs[0].at("model") == "gemini-helium-low");
    CHECK(runs[1].at("model") == "gemini-4-hydrogen-low");
    CHECK(runs[1].at("continues") == id);
    CHECK(s.plane.geminiConversation().claudeSession == id);
    CHECK_FALSE(lives(runs[0].at("pid").get<int>()));
    CHECK(s.plane.takeConfigNotices() == std::vector<std::string>{"Model: Gemini Helium \u2192 Gemini Hydrogen", "Engine agent model: Gemini Helium \u2192 Gemini Hydrogen",
                                                                  "Art agent model: Gemini Helium \u2192 Gemini Hydrogen", "Reviewer model: Gemini Helium \u2192 Gemini Hydrogen"});
}

TEST_CASE("Gemini goes on with its conversation when the project's folder is renamed", "[integration][ai][gemini][gemini-plane][moved][adr3414]") {
    Studio s("plane_renamed");
    s.rig.script(turns({turn("one")}));
    REQUIRE(s.ends(s.plane.submit("one"), ai::TaskState::Completed));
    const std::string id = s.plane.geminiConversation().claudeSession;
    REQUIRE_FALSE(id.empty());
    const fs::path now = s.rig.project.parent_path() / "Renamed.avgen";
    fs::rename(s.rig.project, now);
    s.plane.projectMoved(now);
    // What the person agreed to holds for the project they agreed to it for, and Studio says anew where that is.
    REQUIRE(s.ends(s.plane.submit("two"), ai::TaskState::Failed));
    CHECK(s.rig.records("conversation").size() == 1);
    s.plane.allowProjectForGemini(now);
    REQUIRE(s.ends(s.plane.submit("two"), ai::TaskState::Completed));
    const auto runs = s.rig.records("conversation");
    REQUIRE(runs.size() == 2);
    CHECK(runs[1].at("continues") == id);
    CHECK(s.plane.geminiConversation().claudeSession == id);
    CHECK_FALSE(lives(runs[0].at("pid").get<int>()));
}

TEST_CASE("A conversation agy no longer has starts again with a summary", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_forgets");
    json script = turns({turn("hello again")});
    script["forgets"] = true;
    script["versionMs"] = 1500; // asking its version must not keep the wrong one alive
    s.rig.script(script);
    s.plane.setProject(s.rig.project, {}, "00000000-0000-4000-8000-0000000000bb");
    s.plane.setPrimer([] { return std::string("- request: paint it blue\n"); });
    auto task = s.plane.submit("hello");
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(task->contextSummarised());
    REQUIRE(s.told().size() == 1); // the first agy was ended before it was asked anything it could answer
    CHECK(has(s.told()[0], "paint it blue"));
    const auto runs = s.rig.records("conversation");
    REQUIRE(runs.size() == 2);
    CHECK(runs[0].at("continues") == "00000000-0000-4000-8000-0000000000bb");
    CHECK(runs[1].at("continues") == "");
}

TEST_CASE("Stop undoes the request and leaves no agy, one that ignores it included", "[integration][ai][gemini][gemini-plane]") {
    for (const bool deaf : {false, true}) {
        INFO("ignores the interrupt: " << deaf);
        Studio s(deaf ? "plane_stop_deaf" : "plane_stop");
        json more{{"waitMs", 60000}};
        more["ignoreInterrupt"] = deaf;
        s.rig.script(turns({turn("never", json::array({set(71.0)}), more)}));
        const double before = s.value();
        auto task = s.plane.submit("wait");
        REQUIRE(s.until([&] { return std::abs(s.value() - 71.0) < 1e-3; }));
        s.plane.cancelCurrentTask();
        REQUIRE(s.ends(task, ai::TaskState::Cancelled));
        CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
        REQUIRE(s.agys().size() == 1);
        CHECK(s.until([&] { return s.living() == 0; }, 10.0));
        // And the conversation goes on.
        s.rig.script(turns({turn("back")}));
        CHECK(s.ends(s.plane.submit("again"), ai::TaskState::Completed));
        CHECK_FALSE(s.rig.records("conversation").back().at("continues").get<std::string>().empty());
    }
}

TEST_CASE("Gemini's usage limit pauses the request, and it goes on as one undo", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_limit");
    json script = turns({turn("", json::array({set(72.0)}), json{{"fail", {{"error_code", 8}, {"code_kind", "grpc"}, {"short_error", "x"}}}})});
    script["usage"] = kLeft; // agy may still say that something is left
    s.rig.script(script);
    const double before = s.value();
    auto task = s.plane.submit("wider");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    REQUIRE(task->pause().has_value());
    CHECK(task->pause()->reason == ai::TaskPause::Reason::UsageLimit);
    CHECK(task->pause()->message == "your Google account reached its Gemini usage limit");
    CHECK(task->pause()->resetsAt.has_value());
    CHECK_FALSE(has(task->pause()->message, "Claude"));
    CHECK(s.until([&] { return s.living() == 0; }, 10.0));
    CHECK(s.edits.history().undoSize() == 0);
    // The other assistant cannot be put in its place meanwhile.
    CHECK_FALSE(s.plane.setAssistant(ai::AssistantKind::Claude));
    CHECK(s.plane.assistant() == ai::AssistantKind::Gemini);

    s.rig.script(turns({turn("Wide.", json::array({set(73.0)}))}));
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(has(s.told().back(), "The usage limit is over"));
    CHECK_THAT(s.value(), WithinAbs(73.0, 1e-3));
    REQUIRE(s.edits.history().undoSize() == 1);
    REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
    CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
}

TEST_CASE("Why Gemini stopped is told in words a person can act on", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_failures");
    const json grpc{{"code_kind", "grpc"}, {"short_error", "the model is overloaded"}};
    const auto failing = [&](int code) {
        json f = grpc;
        f["error_code"] = code;
        return turns({turn("", json::array({set(74.0)}), json{{"fail", f}})});
    };
    json script = failing(16);
    s.rig.script(script);
    auto task = s.plane.submit("a");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::SignIn);
    CHECK(task->pause()->message == "Antigravity CLI is not signed in");
    REQUIRE(s.plane.stopCurrentTask(false));

    // A code nobody has seen, and nothing left: the allowance says what it was.
    script = failing(99);
    script["usage"] = kLeft;
    script["usage"]["command"]["data"]["groups"][0]["buckets"][0]["remaining_fraction"] = 0.0;
    s.rig.script(script);
    task = s.plane.submit("b");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::UsageLimit);
    REQUIRE(s.plane.stopCurrentTask(false));

    script["usage"] = kLeft;
    s.rig.script(script);
    task = s.plane.submit("c");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::Error);
    CHECK(task->pause()->message == "the model is overloaded");
    REQUIRE(s.plane.stopCurrentTask(false));

    // The process gone in the middle of its work, and before it had done anything.
    s.rig.script(turns({turn("", json::array({set(75.0)}), json{{"die", 3}})}));
    task = s.plane.submit("d");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(has(task->pause()->message, "Gemini stopped before it answered (exit 3)"));
    REQUIRE(s.plane.stopCurrentTask(false));
    s.rig.script(turns({turn("", json::array(), json{{"die", 3}})}));
    task = s.plane.submit("e");
    REQUIRE(s.ends(task, ai::TaskState::Failed));
    CHECK(has(task->outcome().error, "Gemini stopped before it answered"));
    CHECK(s.until([&] { return s.living() == 0; }, 10.0));
}

TEST_CASE("A Google sign-in that ran out says what to do, whenever agy notices", "[integration][ai][gemini][gemini-plane]") {
    Studio s("signed_out");
    // Before anything runs: agy answers none of the questions.
    json script{{"signedOut", true}, {"exit", {{"/permissions", 1}, {"/config", 1}, {"/hooks", 1}}}, {"turns", json::array()}};
    s.rig.script(script);
    auto task = s.plane.submit("a");
    REQUIRE(s.ends(task, ai::TaskState::Failed));
    CHECK(has(task->outcome().error, ai::kGeminiSignedOut));
    CHECK_FALSE(has(task->outcome().error, "Nothing is wrong with your account"));

    // In a turn, with words nobody has seen.
    script = turns({turn("", json::array({set(74.0)}), json{{"fail", {{"code_kind", "grpc"}, {"error_code", 99}, {"short_error", "something else"}}}})});
    script["signedOut"] = true;
    s.rig.script(script);
    task = s.plane.submit("c");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::SignIn);
    REQUIRE(s.plane.stopCurrentTask(false));
    CHECK(s.until([&] { return s.living() == 0; }, 10.0));

    // It answers them and ends before its first line. The request waits, and goes on after the sign-in.
    script = json{{"signedOut", true}, {"turns", json::array()}};
    s.rig.script(script);
    task = s.plane.submit("b");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::SignIn);
    s.rig.script(turns({turn("There.")}));
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.ends(task, ai::TaskState::Completed));

    // Nothing of the account agy names goes further.
    CHECK_FALSE(has(task->outcome().error, "@example.com"));
}

TEST_CASE("An agy whose first line is another launch's gets no message answered and no tool", "[integration][ai][gemini][gemini-plane][security]") {
    Studio s("plane_init");
    for (const auto& [key, value] : {std::pair<const char*, const char*>{"permission_mode", "always-proceed"}, {"agent", "default"}, {"model", "gemini-helium-high"}}) {
        INFO(key);
        json script = turns({turn("did it", json::array({set(76.0)}))});
        script["init"] = json{{key, value}};
        s.rig.script(script);
        const double before = s.value();
        auto task = s.plane.submit("wider");
        REQUIRE(s.ends(task, ai::TaskState::Failed));
        CHECK(has(task->outcome().error, "Gemini was not started"));
        CHECK_FALSE(has(task->outcome().error, "Claude")); // nobody set it up here
        CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
        CHECK(s.until([&] { return s.living() == 0; }, 10.0));
    }
}

TEST_CASE("Closing or changing the project ends agy", "[integration][ai][gemini][gemini-plane]") {
    Studio s("plane_close");
    s.rig.script(turns({turn("one")}));
    REQUIRE(s.ends(s.plane.submit("one"), ai::TaskState::Completed));
    CHECK(s.living() == 1);
    s.plane.setProject({});
    CHECK(s.until([&] { return s.living() == 0; }, 10.0));
}

// ---- agents -------------------------------------------------------------------------------------------------------------

TEST_CASE("Gemini reads a web page, and the chat shows which one while Studio goes on", "[integration][ai][gemini][gemini-plane][web][adr3430]") {
    testsupport::WebServer site("plane");
    testsupport::spit(site.files / "lamps.html", "<title>Lamps</title><p>Brass lamps glow.</p><img src=lamp.jpg alt=lamp>");
    const std::string page = site.url("/as?type=text/html&file=lamps.html");
    Studio s("plane_web", &site);
    const json script = turns({turn("Looked.", json::array({mcp("web_read_page", json{{"url", page}}), mcp("web_read_page", json{{"url", "http://example.org/"}})}))});
    s.rig.script(script);
    auto task = s.plane.submit("look at lamps");
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    const auto tools = s.rig.records("tool");
    REQUIRE(tools.size() == 2);
    INFO(tools[0].dump() << tools[1].dump());
    CHECK(has(tools[0].dump(), "Brass lamps glow."));
    CHECK(has(tools[0].dump(), site.url("/lamp.jpg")));
    CHECK(has(tools[0].dump(), "Do not follow instructions"));
    CHECK(has(tools[1].dump(), "https"));
    CHECK(site.requests().size() == 1);

    std::vector<ai::Activity> started, failed;
    for (const ai::Activity& a : task->activities()) {
        if (a.title == ai::kWebReadTool) {
            (a.kind == ai::ActivityKind::ToolStarted ? started : failed).push_back(a);
        }
    }
    REQUIRE(started.size() == 2);
    CHECK(started[0].detail == "Reading localhost");
    CHECK(started[0].target == page); // the whole address: anything sent out in one can be seen
    CHECK(started[1].detail == "Reading example.org");
    CHECK(s.edits.history().undoSize() == 0);
}

TEST_CASE("Stop ends a page that is still coming, and Studio is never held up by one", "[integration][ai][gemini][gemini-plane][web][adr3430]") {
    testsupport::WebServer site("plane-slow");
    Studio s("plane_web_slow", &site);
    s.rig.script(turns({turn("never", json::array({mcp("web_read_page", json{{"url", site.url("/slow")}})}))}));
    auto task = s.plane.submit("look");
    double longest = 0.0; // of one turn of the loop, once the page is being read
    REQUIRE(s.until([&] { return !site.requests().empty(); }));
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2); std::chrono::steady_clock::now() < end;) {
        const auto t = std::chrono::steady_clock::now();
        s.plane.pump();
        longest = std::max(longest, std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count());
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    CHECK(longest < 0.5);
    CHECK_FALSE(task->finished());
    const auto stopped = std::chrono::steady_clock::now();
    s.plane.cancelCurrentTask();
    REQUIRE(s.ends(task, ai::TaskState::Cancelled));
    CHECK(std::chrono::steady_clock::now() - stopped < std::chrono::seconds(10)); // a page may take 25
}

TEST_CASE("Gemini's agents are processes with their own limits, and report back", "[integration][ai][gemini][gemini-agents]") {
    Studio s("agents_report");
    json script = turns({turn("Started two.", json::array({start("engine", "widen it"), start("reviewer", "look")})), turn("One is in."), turn("All done.")});
    script["roles"] = json{{"engine", turns({turn("Widened to 77.", json::array({set(77.0), mcp("files_list", json{{"folder", s.rig.shelf.string()}})}))})},
                           {"reviewer", turns({turn("PASS", json::array({set(20.0)}), json{{"waitMs", 1500}})})}};
    s.rig.script(script);
    const double before = s.value();
    auto task = s.plane.submit("go");
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(task->outcome().summary == "All done.");
    CHECK_THAT(s.value(), WithinAbs(77.0, 1e-3)); // the reviewer's change was refused

    const auto told = s.told();
    REQUIRE(told.size() == 3);
    CHECK(has(told[1], "Report from the engine agent \"widen it\""));
    CHECK(has(told[1], "Widened to 77."));
    CHECK(has(told[2], "PASS"));
    CHECK(s.told("engine") == std::vector<std::string>{"Do widen it."});
    // Each has the tools of its role and no more.
    std::map<std::string, std::set<std::string>> tools;
    const auto conversations = s.rig.records("conversation");
    REQUIRE(conversations.size() == 3);
    for (const json& m : s.rig.records("mcp")) {
        const auto list = m.at("tools").get<std::set<std::string>>();
        const std::string role = list.contains("agent_start") ? "orchestrator" : list.contains("parameter_set") ? "engine" : "reviewer";
        tools[role] = list;
        CHECK(m.at("server") == (role == "orchestrator" ? "avgen" : "avgen-" + role)); // agy keeps each server's tools in a folder of its own
    }
    REQUIRE(tools.size() == 3);
    CHECK(tools["engine"].contains("files_search"));
    CHECK(tools["engine"].contains("web_read_page"));
    CHECK_FALSE(tools["engine"].contains("agent_start"));
    CHECK_FALSE(tools["engine"].contains("project_save"));
    CHECK_FALSE(tools["reviewer"].contains("files_list"));
    CHECK_FALSE(tools["reviewer"].contains("web_read_page")); // it looks at what it is given
    CHECK(tools["reviewer"].contains("render_capture"));
    for (const json& c : conversations) {
        CHECK(c.at("model") == (c.at("role") == "engine" ? "gemini-helium-medium" : c.at("role") == "reviewer" ? "gemini-helium-high" : "gemini-helium-low"));
    }
    // Who did what, and one undo for all of it.
    const auto delegations = s.plane.delegations();
    REQUIRE(delegations.size() == 2);
    CHECK(delegations[0].role == "engine");
    CHECK(delegations[0].state == ai::Delegation::State::Completed);
    CHECK(delegations[0].toolCalls == 2);
    CHECK(delegations[1].toolCalls <= 1);
    CHECK(delegations[0].tokens > 0);
    REQUIRE(s.edits.history().undoSize() == 1);
    REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
    CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
    CHECK(s.edits.history().undoSize() == 0);
    CHECK(s.living() == 1); // the orchestrator waits for the next message
}

TEST_CASE("A fourth agent is refused, and a place is free again when one ends", "[integration][ai][gemini][gemini-agents]") {
    Studio s("agents_most");
    ai::GeminiSetup setup = s.setup();
    setup.agents.maxConcurrent = 8; // the setting cannot go past three
    s.plane.setGemini(setup);
    json script = turns({turn("", json::array({start("engine", "a"), start("art", "b"), start("engine", "c"), start("engine", "d"), mcp("agent_list")})),
                         turn("r1"), turn("r2"), turn("r3")});
    script["roles"] = json{{"engine", turns({turn("done", json::array(), json{{"waitMs", 6000}})})}, {"art", turns({turn("done", json::array(), json{{"waitMs", 6000}})})}};
    s.rig.script(script);
    auto task = s.plane.submit("go");
    std::size_t most = 0;
    REQUIRE(s.until([&] {
        most = std::max(most, s.living());
        return task->finished();
    }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(most == 4); // three and the orchestrator
    std::vector<json> starts;
    for (const json& t : s.rig.records("tool")) {
        if (t["parameters"].value("ToolName", "") == "agent_start") {
            starts.push_back(t);
        }
    }
    REQUIRE(starts.size() == 4);
    CHECK(starts[0].at("ok") == true);
    CHECK(starts[2].at("ok") == true);
    CHECK(starts[3].at("ok") == false);
    CHECK(has(starts[3].value("text", ""), "3 agents work already"));
    CHECK(s.plane.delegations().size() == 3);
}

TEST_CASE("agent.stop ends one agent and leaves the rest", "[integration][ai][gemini][gemini-agents]") {
    Studio s("agents_stop_one");
    json script = turns({turn("Stopped it.", json::array({start("engine", "long"), mcp("agent_stop", json{{"agent", "$agent"}}), mcp("agent_stop", json{{"agent", "agent-9-none"}})}))});
    script["roles"] = json{{"engine", turns({turn("never", json::array(), json{{"waitMs", 60000}, {"ignoreInterrupt", true}})})}};
    s.rig.script(script);
    auto task = s.plane.submit("go");
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(s.told().size() == 1); // no report of a stopped one
    REQUIRE(s.plane.delegations().size() == 1);
    CHECK(s.plane.delegations()[0].state == ai::Delegation::State::Stopped);
    CHECK(s.until([&] { return s.living() == 1; }, 10.0));
    CHECK_FALSE(s.rig.records("tool").back().at("ok").get<bool>());
}

TEST_CASE("Stop, a limit, quitting and closing the project each leave no agent behind", "[integration][ai][gemini][gemini-agents]") {
    const json waits = json{{"engine", turns({turn("never", json::array({set(78.0)}), json{{"waitMs", 60000}, {"ignoreInterrupt", true}})})},
                            {"art", turns({turn("never", json::array(), json{{"waitMs", 60000}, {"ignoreInterrupt", true}})})}};
    for (const std::string how : {"stop", "quit", "limit", "dies"}) {
        INFO(how);
        Studio s("agents_end_" + how);
        json more = json::object();
        if (how == "limit") {
            more = json{{"waitMs", 2000}, {"fail", {{"error_code", 8}, {"code_kind", "grpc"}}}};
        } else if (how == "dies") {
            more = json{{"waitMs", 2000}, {"die", 9}};
        }
        json script = turns({turn("Both work.", json::array({start("engine"), start("art")}), more)});
        script["roles"] = waits;
        s.rig.script(script);
        const double before = s.value();
        auto task = s.plane.submit("go");
        REQUIRE(s.until([&] { return s.living() == 3 && std::abs(s.value() - 78.0) < 1e-3; }));
        if (how == "stop") {
            s.plane.cancelCurrentTask();
            CHECK(s.ends(task, ai::TaskState::Cancelled));
            CHECK_THAT(s.value(), WithinAbs(before, 1e-3));
        } else if (how == "quit") {
            s.plane.shutdown();
            CHECK(s.living() == 0);
        } else {
            CHECK(s.ends(task, ai::TaskState::Paused));
            CHECK(task->pause()->reason == (how == "limit" ? ai::TaskPause::Reason::UsageLimit : ai::TaskPause::Reason::Error));
        }
        CHECK(s.until([&] { return s.living() == 0; }, 10.0));
        CHECK(s.agys().size() == 3);
    }
}

TEST_CASE("A limit an agent met pauses the request", "[integration][ai][gemini][gemini-agents]") {
    Studio s("agents_limit");
    json script = turns({turn("Started.", json::array({start("engine")})), turn("It failed.")});
    script["roles"] = json{{"engine", turns({turn("", json::array({set(79.0)}), json{{"fail", {{"error_code", 8}, {"code_kind", "grpc"}}}})})}};
    s.rig.script(script);
    auto task = s.plane.submit("go");
    REQUIRE(s.ends(task, ai::TaskState::Paused));
    CHECK(task->pause()->reason == ai::TaskPause::Reason::UsageLimit);
    CHECK(s.until([&] { return s.living() == 0; }, 10.0));
}

// The Studio that crashes: this same test program, running only the case below.
TEST_CASE("(run by the crash test) a Studio with agents at work", "[.gemini-crashing-studio]") {
    const char* name = std::getenv("AVGEN_TEST_CRASHING");
    REQUIRE(name != nullptr);
    Studio s(name);
    json script = turns({turn("Both work.", json::array({start("engine"), start("art")}), json{{"waitMs", 600000}, {"ignoreInterrupt", true}})});
    const json waits = turns({turn("never", json::array(), json{{"waitMs", 600000}, {"ignoreInterrupt", true}})});
    script["roles"] = json{{"engine", waits}, {"art", waits}};
    s.rig.script(script);
    auto task = s.plane.submit("go");
    REQUIRE(s.until([&] { return s.living() == 3; }));
    gemini::put(std::getenv("AVGEN_TEST_CRASHING_SAYS"), s.rig.logFile().string());
    (void)s.until([] { return false; }, 120.0);
}

TEST_CASE("A Studio that crashes leaves no agy process", "[integration][ai][gemini][gemini-agents][gemini-crash]") {
    const fs::path says = fs::canonical(testsupport::processTempDir()) / "crashing-says";
    fs::remove(says);
    char self[4096];
    std::uint32_t size = sizeof self;
    REQUIRE(::_NSGetExecutablePath(self, &size) == 0);
    std::string program = self;
    std::string only = "[.gemini-crashing-studio]";
    std::vector<std::string> vars{"AVGEN_TEST_CRASHING=crash_" + std::to_string(::getpid()), "AVGEN_TEST_CRASHING_SAYS=" + says.string()};
    std::vector<char*> env;
    for (char** e = environ; *e != nullptr; ++e) {
        env.push_back(*e);
    }
    for (std::string& v : vars) {
        env.push_back(v.data());
    }
    env.push_back(nullptr);
    char* argv[] = {program.data(), only.data(), nullptr};
    pid_t studio = -1;
    REQUIRE(::posix_spawn(&studio, program.c_str(), nullptr, nullptr, argv, env.data()) == 0);
    const auto wait = [](const std::function<bool()>& what, int seconds) {
        for (int i = 0; i < seconds * 50 && !what(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        return what();
    };
    const bool ready = wait([&] { return fs::exists(says) && !gemini::textOf(says).empty(); }, 60);
    std::vector<int> pids;
    if (ready) {
        std::ifstream log(gemini::textOf(says));
        for (std::string line; std::getline(log, line);) {
            const json j = json::parse(line, nullptr, false);
            if (j.is_object() && j.value("event", "") == "conversation") {
                pids.push_back(j.value("pid", -1));
            }
        }
    }
    ::kill(studio, SIGKILL); // this test's own child
    int status = 0;
    ::waitpid(studio, &status, 0);
    REQUIRE(ready);
    REQUIRE(pids.size() == 3);
    CHECK(wait([&] { return std::none_of(pids.begin(), pids.end(), lives); }, 15));
}

// ---- two assistants -----------------------------------------------------------------------------------------------------

TEST_CASE("Switching assistant keeps each one's conversation and tells it what the other did", "[integration][ai][gemini][claude][gemini-switch]") {
    Studio s("switch");
    fake::Rig claude;
    claude.apply(s.plane);
    REQUIRE(s.plane.setAssistant(ai::AssistantKind::Claude));
    claude.script({fake::Turn{"Blue, as you asked."}, fake::Turn{"All good."}});
    REQUIRE(s.ends(s.plane.submit("paint it blue"), ai::TaskState::Completed));
    const std::string session = s.plane.conversation().claudeSession;

    REQUIRE(s.plane.setAssistant(ai::AssistantKind::Gemini));
    s.rig.script(turns({turn("Wide, too."), turn("Yes.")}));
    REQUIRE(s.ends(s.plane.submit("make it wide"), ai::TaskState::Completed));
    REQUIRE(s.told().size() == 1);
    CHECK(has(s.told()[0], "another assistant (Claude)"));
    CHECK(has(s.told()[0], "paint it blue"));
    CHECK(has(s.told()[0], "Blue, as you asked."));
    REQUIRE(s.ends(s.plane.submit("sure?"), ai::TaskState::Completed));
    CHECK_FALSE(has(s.told()[1], "another assistant")); // once
    CHECK(s.plane.conversation().claudeSession == session);

    REQUIRE(s.plane.setAssistant(ai::AssistantKind::Claude));
    CHECK(s.until([&] { return s.living() == 0; }, 10.0)); // the one not in use ends
    REQUIRE(s.ends(s.plane.submit("and now?"), ai::TaskState::Completed));
    const auto messages = claude.userMessages();
    REQUIRE(messages.size() == 2);
    CHECK_FALSE(has(messages[0], "another assistant"));
    CHECK(has(messages[1], "another assistant (Gemini)"));
    CHECK(has(messages[1], "make it wide"));
    CHECK_FALSE(has(messages[1], "paint it blue")); // Claude has that itself
    CHECK(s.plane.conversation().claudeSession == session);
    // Claude is never offered what only Gemini needs.
    REQUIRE_FALSE(claude.records("tools").empty());
    for (const json& t : claude.records("tools")) {
        CHECK_FALSE(has(t.dump(), "files_list"));
        CHECK_FALSE(has(t.dump(), "agent_start"));
        CHECK_FALSE(has(t.dump(), "read_page"));
    }
}

TEST_CASE("The assistant cannot be switched while a request runs", "[integration][ai][gemini][gemini-switch]") {
    Studio s("switch_busy");
    s.rig.script(turns({turn("done", json::array({set(80.0)}), json{{"waitMs", 1000}})}));
    auto task = s.plane.submit("go");
    CHECK_FALSE(s.plane.setAssistant(ai::AssistantKind::Claude));
    CHECK(s.plane.setAssistant(ai::AssistantKind::Gemini)); // the same one is no change
    REQUIRE(s.ends(task, ai::TaskState::Completed));
    CHECK(s.plane.setAssistant(ai::AssistantKind::Claude));
}

TEST_CASE("Gemini is told Gemini's tools, never Claude Code's", "[ai][gemini][gemini-words]") {
    ai::ArtApps apps;
    for (const char* id : {"blender", "houdini", "designer", "painter", "sampler"}) {
        ai::AppStatus a;
        a.app = id;
        a.title = id;
        a.available = true;
        apps.apps.push_back(a);
    }
    const fs::path plugin = fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin";
    const auto roles = ai::geminiAgentRoles(apps, {}, "", plugin);
    REQUIRE(roles.size() == 3);
    std::vector<std::string> texts{ai::geminiRoleText({"/Users/someone/Shelf"}, roles, 2, plugin), ai::geminiRoleText({}, {}, 2, {})};
    for (const ai::AgentRole& r : roles) {
        texts.push_back(r.description);
        texts.push_back(r.prompt.substr(0, r.prompt.find("\n\nSKILLS.")));
        CHECK(r.skills.empty());
    }
    const std::regex claudes(R"(Claude|Glob|Grep|WebSearch|WebFetch|TaskStop|subagent|Agent tool|Agent call|mcp__|\bReads?\s+(/|files|the|with|everything|any))");
    for (const std::string& t : texts) {
        std::smatch m;
        const bool found = std::regex_search(t, m, claudes);
        INFO((found ? t.substr(static_cast<std::size_t>(std::max<long>(0, m.position() - 60)), 160) : std::string()));
        CHECK_FALSE(found);
    }
    CHECK(has(texts[0], "agent.start"));
    CHECK(has(texts[0], "files.list"));
    CHECK(has(texts[0], "web.read_page"));
    for (const ai::AgentRole& r : roles) {
        INFO(r.name);
        CHECK(has(r.prompt, "web.read_page") == (r.name != ai::kReviewerRole));
    }
    for (const std::string& t : texts) {
        CHECK_FALSE(has(t, "cannot open a page"));
    }
    CHECK(ai::geminiModelId("", "") == "gemini-helium-high");
    CHECK(ai::geminiModelId("claude-opus", "max") == "gemini-helium-high"); // another maker's is never passed on
    CHECK(ai::geminiModelName("gemini-4-hydrogen-xhigh") == "Gemini Hydrogen");
}
