// U-20: the pieces of the Claude Code control plane that need no process (beside main's [claude-env] cases in
// test_claude_env.cpp) -- the child's environment (credentials and
// nested-session markers always scrubbed), the command line Studio passes, mcp.json, and the stream-json parser with
// its limit and sign-in classification. The stream fixtures are the probe's recorded unauthenticated turn (the Claude
// accounts plan's evidence 02, verbatim) and redacted shapes of the limit lines av-agent's run records hold.

#include "ai/claude_env.hpp"
#include "ai/claude_session.hpp"
#include "ai/claude_stream.hpp"
#include "ai/claude_usage.hpp"
#include "ui/shell/usage_meter_logic.hpp"
#include "ui/workspace/create_claude.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;

namespace {

bool has(const std::vector<std::string>& env, const std::string& name) {
    return std::any_of(env.begin(), env.end(), [&](const std::string& e) { return e.rfind(name + "=", 0) == 0; });
}

} // namespace

TEST_CASE("The child environment always scrubs the credential variables and the nested-session markers",
          "[ai][claude][u20]") {
    const std::vector<std::string> parent{"PATH=/usr/bin:/bin",
                                     "HOME=/Users/someone",
                                     "ANTHROPIC_API_KEY=sk-ant-should-never-pass",
                                     "ANTHROPIC_AUTH_TOKEN=bearer-should-never-pass",
                                     "CLAUDE_CODE_OAUTH_TOKEN=oauth-should-never-pass",
                                     "CLAUDE_CODE_OAUTH_REFRESH_TOKEN=refresh-should-never-pass",
                                     "CLAUDE_CODE_SOME_FUTURE_MARKER=1",
                                     "CLAUDECODE=1",
                                     "CLAUDE_CODE_ENTRYPOINT=cli",
                                     "CLAUDE_CODE_CHILD_SESSION=1",
                                     "CLAUDE_CODE_SSE_PORT=1234",
                                     "CLAUDE_CONFIG_DIR=/Users/someone/.claude",
                                     "AVGEN_ATTACH_TICKET=0123",
                                     "ANTHROPIC_BASE_URL=http://127.0.0.1:1"};
    ai::claude_env::SessionVariables spec;
    spec.projectDirName = "p-0123456789abcdef";
    // A caller cannot put one back, under any of the names.
    spec.extra = {{"ANTHROPIC_API_KEY", "sk-again"},
                  {"CLAUDE_CODE_OAUTH_TOKEN", "again"},
                  {"CLAUDECODE", "1"},
                  {"CLAUDE_CONFIG_DIR", "/elsewhere"},
                  {"AVGEN_FAKE_CLAUDE_SCRIPT", "/tmp/script.json"}};
    const auto env = ai::claude_env::accountEnvironment("/prefs/claude/accounts/acc-1", parent, spec);
    REQUIRE(env.has_value());
    for (const std::string& name : ai::claude_env::scrubbedVariables()) {
        if (name != "CLAUDE_CONFIG_DIR") {
            CHECK_FALSE(has(*env, name));
        }
    }
    for (const char* name : {"CLAUDECODE", "CLAUDE_CODE_ENTRYPOINT", "CLAUDE_CODE_CHILD_SESSION", "CLAUDE_CODE_SSE_PORT",
                             "CLAUDE_CODE_SOME_FUTURE_MARKER", "AVGEN_ATTACH_TICKET"}) {
        CHECK_FALSE(has(*env, name));
    }
    for (const std::string& e : *env) {
        CHECK(e.find("should-never-pass") == std::string::npos);
        CHECK(e.find("again") == std::string::npos);
    }
    // Always set: the account's folder (never the Mac's ~/.claude), and the project's key.
    CHECK(ai::claude_env::environmentValue(*env, "CLAUDE_CONFIG_DIR") == "/prefs/claude/accounts/acc-1");
    CHECK(ai::claude_env::environmentValue(*env, "CLAUDE_CODE_PROJECT_DIR_NAME") == "p-0123456789abcdef");
    // U-4: a held tool call must not be aborted for being quiet (Claude Code's 30-minute stdio idle limit).
    CHECK(ai::claude_env::environmentValue(*env, "CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT") == "0");
    // Claude Code's auto memory off, once, whatever the parent had: its folder is inside Studio's preferences, which no
    // role may read or write, so the model must not be told it has one.
    CHECK(ai::claude_env::environmentValue(*env, "CLAUDE_CODE_DISABLE_AUTO_MEMORY") == "1");
    std::size_t memorySwitches = 0;
    for (const std::string& e : *env) {
        memorySwitches += e.rfind("CLAUDE_CODE_DISABLE_AUTO_MEMORY=", 0) == 0 ? 1 : 0;
    }
    CHECK(memorySwitches == 1);
    std::size_t configDirs = 0;
    for (const std::string& e : *env) {
        configDirs += e.rfind("CLAUDE_CONFIG_DIR=", 0) == 0 ? 1 : 0;
    }
    CHECK(configDirs == 1);
    // Everything else is the parent's, and the harness's own variable passes.
    CHECK(ai::claude_env::environmentValue(*env, "PATH") == "/usr/bin:/bin");
    CHECK(ai::claude_env::environmentValue(*env, "ANTHROPIC_BASE_URL") == "http://127.0.0.1:1");
    CHECK(ai::claude_env::environmentValue(*env, "AVGEN_FAKE_CLAUDE_SCRIPT") == "/tmp/script.json");

    SECTION("the account flows' environment has no project name") {
        const auto e = ai::claude_env::accountEnvironment("/prefs/claude/accounts/acc-2", parent);
        REQUIRE(e.has_value());
        CHECK_FALSE(has(*e, "CLAUDE_CODE_PROJECT_DIR_NAME"));
        CHECK_FALSE(has(*e, "CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT"));
        CHECK_FALSE(has(*e, "ANTHROPIC_API_KEY"));
        CHECK(ai::claude_env::environmentValue(*e, "CLAUDE_CONFIG_DIR") == "/prefs/claude/accounts/acc-2");
    }
    SECTION("a relative or missing account folder is refused") {
        CHECK_FALSE(ai::claude_env::accountEnvironment("", parent).has_value());
        CHECK_FALSE(ai::claude_env::accountEnvironment("relative/acc", parent).has_value());
        ai::claude_env::SessionVariables bad;
        bad.projectDirName = "a/b";
        CHECK_FALSE(ai::claude_env::accountEnvironment("/abs", parent, bad).has_value());
    }
}

TEST_CASE("Studio's claude command line: stream-json, isolation flags, the tool allowlist, new or resumed",
          "[ai][claude][u20]") {
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/prefs/claude/accounts/acc-1";
    c.projectDir = "/Users/someone/Projects/Tide";
    c.projectKey = ai::claudeProjectKey(c.projectDir);
    c.model = "opus";
    c.effort = "high";
    c.roleText = "You are operating AV Gen";
    const auto argv = ai::claudeArguments(c, "/run/mcp.json", "11111111-1111-4111-8111-111111111111", std::nullopt);
    const auto at = [&](const std::string& flag) -> std::string {
        const auto it = std::find(argv.begin(), argv.end(), flag);
        return it == argv.end() || it + 1 == argv.end() ? std::string("<absent>") : *(it + 1);
    };
    const auto present = [&](const std::string& flag) { return std::find(argv.begin(), argv.end(), flag) != argv.end(); };
    CHECK(argv.front() == "-p");
    CHECK(at("--input-format") == "stream-json");
    CHECK(at("--output-format") == "stream-json");
    CHECK(present("--verbose"));
    CHECK(at("--model") == "opus");
    CHECK(at("--effort") == "high");
    CHECK(at("--mcp-config") == "/run/mcp.json");
    CHECK(present("--strict-mcp-config"));
    CHECK(at("--setting-sources") == "user");
    // ADR-2880: the web for research, in both lists (dontAsk denies a tool --allowedTools does not name); still no
    // shell and no file editing. ADR-3086: Glob and Grep list and search, scoped by the Read rules (never a bare rule).
    // ADR-3085: `//` makes the project's rule absolute (a single `/` matched nothing on 2.1.330).
    CHECK(at("--tools") == "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch");
    // ADR-3101: and the session's own tool-results folder, where Claude Code saves an answer too big to hand over.
    CHECK(at("--allowedTools") == "mcp__avgen__*,Read(//Users/someone/Projects/Tide/**),Read(//prefs/claude/accounts/acc-1/"
                                  "projects/" + c.projectKey +
                                      "/11111111-1111-4111-8111-111111111111/tool-results/**),WebSearch,WebFetch");
    for (const char* banned : {"Bash", "Edit", "Write", "NotebookEdit", "MultiEdit"}) {
        for (const char* flag : {"--tools", "--allowedTools"}) {
            const std::string list = "," + at(flag) + ",";
            CHECK(list.find(std::string(",") + banned + ",") == std::string::npos);
            CHECK(list.find(std::string(",") + banned + "(") == std::string::npos);
        }
    }
    CHECK(at("--permission-mode") == "dontAsk");
    CHECK(at("--permission-prompts") == "none");
    CHECK(at("--append-system-prompt") == "You are operating AV Gen");
    CHECK(at("--add-dir") == "/Users/someone/Projects/Tide");
    CHECK_FALSE(present("--max-turns")); // ADR-2652: no turn cap
    CHECK(at("--session-id") == "11111111-1111-4111-8111-111111111111");
    CHECK_FALSE(present("--resume"));
    CHECK_FALSE(present("--bare")); // bare mode never reads the account's login
    CHECK_FALSE(present("--dangerously-skip-permissions"));

    const auto resumed = ai::claudeArguments(c, "/run/mcp.json", "ignored", std::filesystem::path("/t/p-1/s.jsonl"));
    CHECK(std::find(resumed.begin(), resumed.end(), "--session-id") == resumed.end());
    const auto r = std::find(resumed.begin(), resumed.end(), "--resume");
    REQUIRE(r != resumed.end());
    CHECK(*(r + 1) == "/t/p-1/s.jsonl");

    SECTION("mcp.json: one avgen server running the relay, the ticket in its env block and nowhere else") {
        c.relayExecutable = "/Applications/AV Gen.app/Contents/MacOS/avgen";
        const json m = json::parse(ai::claudeMcpConfig(c, "/run/s", "abcd1234"));
        const json server = m.at("mcpServers").at("avgen");
        CHECK(server.at("type") == "stdio");
        CHECK(server.at("command") == "/Applications/AV Gen.app/Contents/MacOS/avgen");
        CHECK(server.at("args") == json::array({"mcp", "--attach", "/run/s"}));
        CHECK(server.at("env") == json{{"AVGEN_ATTACH_TICKET", "abcd1234"}});
        CHECK(m.at("mcpServers").size() == 1);
    }
    SECTION("the project key is one stable path component; session ids are v4 UUIDs") {
        CHECK(c.projectKey == ai::claudeProjectKey("/Users/someone/Projects/Tide"));
        CHECK(c.projectKey != ai::claudeProjectKey("/Users/someone/Projects/Other"));
        CHECK(c.projectKey.size() == 18);
        CHECK(c.projectKey.find('/') == std::string::npos);
        const std::string id = ai::newClaudeSessionId();
        REQUIRE(id.size() == 36);
        CHECK(id[14] == '4');
        CHECK(id != ai::newClaudeSessionId());
    }
}

TEST_CASE("The stream parser reads init, text, tool_use, tool results and result", "[ai][claude][u20]") {
    const auto init = ai::parseStreamLine(
        R"({"type":"system","subtype":"init","session_id":"s-1","claude_code_version":"2.1.330","model":"claude-opus-5-5",)"
        R"("tools":["Read","Task","mcp__avgen__parameter_set"],"mcp_servers":[{"name":"avgen","status":"connected"}]})");
    CHECK(init.kind == ai::StreamKind::Init);
    CHECK(init.sessionId == "s-1");
    CHECK(init.version == "2.1.330");
    CHECK(init.tools.size() == 3);
    REQUIRE(init.mcpServers.size() == 1);
    CHECK(init.mcpServers[0] == std::make_pair(std::string("avgen"), std::string("connected")));

    const auto assistant = ai::parseStreamLine(
        R"({"type":"assistant","message":{"id":"msg_1","role":"assistant","content":[{"type":"text","text":"Setting it."},)"
        R"({"type":"tool_use","id":"toolu_1","name":"mcp__avgen__parameter_set","input":{"path":"orb/scale","value":2}}]},)"
        R"("parent_tool_use_id":null,"session_id":"s-1"})");
    CHECK(assistant.kind == ai::StreamKind::Assistant);
    CHECK(assistant.messageId == "msg_1");
    CHECK(assistant.text == "Setting it.");
    REQUIRE(assistant.toolUses.size() == 1);
    CHECK(assistant.toolUses[0].name == "mcp__avgen__parameter_set");
    CHECK(assistant.toolUses[0].input.at("value") == 2);
    CHECK(assistant.parentToolUseId.empty());

    const auto results = ai::parseStreamLine(
        R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_1",)"
        R"("content":[{"type":"text","text":"ok"}],"is_error":false}]}})");
    CHECK(results.kind == ai::StreamKind::ToolResults);
    REQUIRE(results.toolResults.size() == 1);
    CHECK(results.toolResults[0].toolUseId == "toolu_1");

    const auto done = ai::parseStreamLine(
        R"({"type":"result","subtype":"success","is_error":false,"result":"Done.","num_turns":2,)"
        R"("usage":{"input_tokens":120,"output_tokens":30,"cache_read_input_tokens":7},"session_id":"s-1"})");
    CHECK(done.kind == ai::StreamKind::Result);
    CHECK_FALSE(done.isError);
    CHECK(done.resultText == "Done.");
    CHECK(done.numTurns == 2);
    CHECK(done.usage.inputTokens == 120);
    CHECK(done.usage.cachedInputTokens == 7);
    CHECK(ai::classifyInterruption(done) == ai::Interruption::None);

    CHECK(ai::parseStreamLine("not json").kind == ai::StreamKind::Invalid);
    CHECK(ai::parseStreamLine(R"({"type":"stream_event"})").kind == ai::StreamKind::Other);
}

TEST_CASE("Usage limits and sign-in failures are classified as pauses, retries as notes", "[ai][claude][u20]") {
    // The probe's unauthenticated turn (evidence 02), verbatim.
    const std::vector<std::string> unsigned_{
        R"({"type": "system", "subtype": "init", "session_id": "11111111-1111-4111-8111-111111111111", "model": "claude-opus-5-5"})",
        R"({"type": "assistant", "error": "authentication_failed", "text": ["Not logged in · Please run /login"]})",
        R"({"type": "result", "subtype": "success", "is_error": true, "result": "Not logged in · Please run /login", "api_error_status": null, "terminal_reason": "api_error", "session_id": "11111111-1111-4111-8111-111111111111"})"};
    CHECK(ai::classifyInterruption(ai::parseStreamLine(unsigned_[0])) == ai::Interruption::None);
    const auto authAssistant = ai::parseStreamLine(unsigned_[1]);
    CHECK(authAssistant.error == "authentication_failed");
    CHECK(authAssistant.text.find("Not logged in") != std::string::npos);
    CHECK(ai::classifyInterruption(authAssistant) == ai::Interruption::SignIn);
    const auto authResult = ai::parseStreamLine(unsigned_[2]);
    CHECK(authResult.isError);
    CHECK_FALSE(authResult.apiErrorStatus.has_value());
    CHECK(ai::classifyInterruption(authResult) == ai::Interruption::SignIn);

    // av-agent's limit shapes (redacted): a rejected rate_limit_event, and the 429 result with its wording.
    const auto rejected = ai::parseStreamLine(
        R"({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1795000000,)"
        R"("rateLimitType":"seven_day","utilization":1.0,"unifiedWindows":[]}})");
    CHECK(rejected.kind == ai::StreamKind::RateLimit);
    CHECK(rejected.rateLimit.rejected());
    CHECK(rejected.rateLimit.resetsAt == 1795000000.0);
    CHECK(rejected.rateLimit.rateLimitType == "seven_day");
    CHECK(ai::classifyInterruption(rejected) == ai::Interruption::UsageLimit);
    const auto warning = ai::parseStreamLine(
        R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed_warning","utilization":0.91}})");
    CHECK(ai::classifyInterruption(warning) == ai::Interruption::None);
    CHECK(warning.rateLimit.utilization == 0.91);
    const auto spent = ai::parseStreamLine(
        R"({"type":"result","subtype":"success","is_error":true,"api_error_status":429,)"
        R"j("result":"You've hit your weekly limit · resets 3am (America/New_York)"})j");
    CHECK(spent.apiErrorStatus == 429);
    CHECK(ai::classifyInterruption(spent) == ai::Interruption::UsageLimit);
    // The wording alone, as av-agent's fallback matches it.
    const auto worded = ai::parseStreamLine(
        R"({"type":"result","subtype":"error_during_execution","is_error":true,"result":"Claude usage limit reached. Your limit will reset at 3am"})");
    CHECK(ai::classifyInterruption(worded) == ai::Interruption::UsageLimit);
    // A plain error is a failure, not a pause.
    const auto failed = ai::parseStreamLine(
        R"({"type":"result","subtype":"error_during_execution","is_error":true,"api_error_status":500,"result":"Overloaded"})");
    CHECK(ai::classifyInterruption(failed) == ai::Interruption::None);
    // A retry is Claude Code still trying: a note, unless it is a sign-in it cannot get past.
    const auto retry = ai::parseStreamLine(R"({"type":"system","subtype":"api_retry","attempt":2,"error":"rate_limit"})");
    CHECK(retry.kind == ai::StreamKind::ApiRetry);
    CHECK(retry.retryError == "rate_limit");
    CHECK(retry.attempt == 2);
    CHECK(ai::classifyInterruption(retry) == ai::Interruption::None);
    CHECK(ai::classifyInterruption(ai::parseStreamLine(
              R"({"type":"system","subtype":"api_retry","attempt":1,"error":"authentication_failed"})")) ==
          ai::Interruption::SignIn);
    CHECK(ai::classifyInterruption(ai::parseStreamLine(
              R"({"type":"result","subtype":"success","is_error":true,"result":"Login expired · Please run /login"})")) ==
          ai::Interruption::SignIn);
}

TEST_CASE("A user message is one stream-json line; versions compare numerically", "[ai][claude][u20]") {
    const std::string line = ai::userMessageLine("make it \"foggier\"\nplease", "u-1");
    REQUIRE(line.back() == '\n');
    CHECK(line.find('\n') == line.size() - 1);
    const json j = json::parse(line);
    CHECK(j.at("type") == "user");
    CHECK(j.at("message").at("role") == "user");
    CHECK(j.at("message").at("content").at(0).at("text") == "make it \"foggier\"\nplease");

    CHECK(ai::parseCliVersion("2.1.330") == ai::CliVersion{2, 1, 330});
    CHECK(ai::parseCliVersion("2.1.330 (Claude Code)") == ai::CliVersion{2, 1, 330});
    CHECK_FALSE(ai::parseCliVersion("two").has_value());
    CHECK(*ai::parseCliVersion("2.1.318") >= ai::kMinimumClaudeVersion);
    CHECK(*ai::parseCliVersion("2.1.317") < ai::kMinimumClaudeVersion);
    CHECK(*ai::parseCliVersion("2.10.0") > ai::kMinimumClaudeVersion);
}

TEST_CASE("The usage file round-trips, is written atomically at 0600, and never carries a credential",
          "[ai][claude][u20]") {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / ("avgen-usage-test-" + std::to_string(::getpid())) / "usage";
    fs::remove_all(dir.parent_path(), ec);

    ai::ClaudeUsage u;
    u.account = "acc-1";
    u.seenAt = "2026-11-30T12:00:00Z";
    u.info.raw = json{{"status", "rejected"},
                      {"resetsAt", 1795000000},
                      {"rateLimitType", "seven_day"},
                      {"utilization", 1.0},
                      {"accessToken", "should-never-be-written"},
                      {"unifiedWindows", json::array({json{{"name", "w"}, {"apiKey", "nor-this"}}})}};
    REQUIRE(ai::writeClaudeUsage(dir, u).has_value());
    const fs::path file = ai::claudeUsagePath(dir, "acc-1");
    REQUIRE(fs::exists(file));
    CHECK((fs::status(file).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        (void)e;
        ++files; // no temporary file left behind
    }
    CHECK(files == 1);
    std::ifstream in(file);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("should-never-be-written") == std::string::npos);
    CHECK(text.find("nor-this") == std::string::npos);

    const auto back = ai::readClaudeUsage(dir, "acc-1");
    REQUIRE(back.has_value());
    CHECK(back->account == "acc-1");
    CHECK(back->seenAt == "2026-11-30T12:00:00Z");
    CHECK(back->info.rejected());
    CHECK(back->info.resetsAt == 1795000000.0);
    CHECK(back->info.rateLimitType == "seven_day");

    // A newer report replaces it whole.
    u.info.raw = json{{"status", "allowed"}, {"utilization", 0.1}};
    REQUIRE(ai::writeClaudeUsage(dir, u).has_value());
    CHECK(ai::readClaudeUsage(dir, "acc-1")->info.status == "allowed");

    // A file someone put a credential in is refused; ids that are not one safe path component are refused.
    std::ofstream(file, std::ios::trunc) << R"({"account":"acc-1","rateLimitInfo":{},"oauthToken":"x"})";
    CHECK_FALSE(ai::readClaudeUsage(dir, "acc-1").has_value());
    CHECK_FALSE(ai::readClaudeUsage(dir, "acc-2").has_value()); // none seen yet
    CHECK(ai::claudeUsagePath(dir, "../x").empty());
    ai::ClaudeUsage bad = u;
    bad.account = "a/b";
    CHECK_FALSE(ai::writeClaudeUsage(dir, bad).has_value());
    fs::remove_all(dir.parent_path(), ec);
}

// ---- the usage numbers per window (Claude Code 2.1.357 sends them under `unifiedWindows`) ------------------------------

namespace {

// 2100-01-01, far ahead of the test's clock; and a moment long past.
constexpr double kLater = 4102444800.0;
constexpr double kPast = 1000000.0;

json windows(const char* type, double five, double seven, double fiveResets = kLater, const char* sevenStatus = "allowed") {
    return json{{"status", "allowed"},
                {"rateLimitType", type},
                {"resetsAt", std::string(type) == "five_hour" ? fiveResets : kLater},
                {"unifiedWindows",
                 {{"five_hour", {{"status", "allowed"}, {"utilization", five}, {"resetsAt", fiveResets}}},
                  {"seven_day", {{"status", sevenStatus}, {"utilization", seven}, {"resetsAt", kLater}}}}}};
}

// Written to the account's usage file, read back and worded, as the project bar does it.
avgen::ui::shell::UsageMeter meterFor(const json& info) {
    namespace fs = std::filesystem;
    const fs::path prefs = fs::temp_directory_path() / ("avgen-usage-windows-" + std::to_string(::getpid()));
    fs::remove_all(prefs);
    ai::ClaudeUsage u;
    u.account = "acc-1";
    u.seenAt = "2026-11-30T12:00:00Z";
    u.info.raw = info;
    REQUIRE(ai::writeClaudeUsage(prefs / "claude" / "usage", u).has_value());
    const auto read = avgen::ui::workspace::claude::usage(nullptr, prefs, "acc-1");
    REQUIRE(read.has_value());
    fs::remove_all(prefs);
    return avgen::ui::shell::usageMeterFrom(true, "acc-1", "Studio", read, std::chrono::system_clock::now(), false);
}

} // namespace

TEST_CASE("A rate limit event's share is read from the window it names", "[ai][claude][usage]") {
    const auto e = ai::parseStreamLine(
        json{{"type", "rate_limit_event"}, {"rate_limit_info", windows("five_hour", 0.17, 0.58)}}.dump());
    CHECK(e.rateLimit.utilization == 0.17);
    const auto w = ai::parseStreamLine(
        json{{"type", "rate_limit_event"}, {"rate_limit_info", windows("seven_day", 0.17, 0.58)}}.dump());
    CHECK(w.rateLimit.utilization == 0.58);
}

TEST_CASE("The usage meter shows the named window's share and tells both", "[ai][claude][usage][ui]") {
    const auto m = meterFor(windows("five_hour", 0.17, 0.58));
    CHECK(m.text == "5-hour 17%");
    CHECK(std::abs(m.fraction - 0.17f) < 0.001f);
    CHECK(m.tooltip.find("17% of its 5-hour limit used") != std::string::npos);
    CHECK(m.tooltip.find("58% of its weekly limit used") != std::string::npos);
}

TEST_CASE("The usage meter shows the weekly window when it is the one warning", "[ai][claude][usage][ui]") {
    const auto m = meterFor(windows("five_hour", 0.17, 0.93, kLater, "allowed_warning"));
    CHECK(m.text == "Weekly 93%");
    CHECK(std::abs(m.fraction - 0.93f) < 0.001f);
}

TEST_CASE("A window whose reset has passed no longer shows its old share", "[ai][claude][usage][ui]") {
    const auto m = meterFor(windows("five_hour", 0.17, 0.58, kPast));
    CHECK(m.text == "Weekly 58%"); // the other window still holds
    CHECK(m.tooltip.find("17%") == std::string::npos);
    const auto old = meterFor(json{{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"utilization", 1.0}, {"resetsAt", kPast}});
    CHECK(old.text == "Usage");
    CHECK(old.fraction < 0.0f);
}

TEST_CASE("Old and odd rate limit shapes", "[ai][claude][usage][ui]") {
    CHECK(meterFor(json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.4}}).text == "5-hour 40%");
    for (const json& odd : {json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"unifiedWindows", json::array()}},
                            json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"unifiedWindows", {{"five_hour", 3}}}},
                            json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"unifiedWindows", {{"five_hour", {{"utilization", "0.4"}}}}}},
                            json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 7.0}},
                            json{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", -0.5}}}) {
        CAPTURE(odd.dump());
        const auto m = meterFor(odd);
        CHECK(m.text == "5-hour: OK");
        CHECK(m.fraction < 0.0f);
    }
}

TEST_CASE("Gemini's usage reads as before", "[ai][claude][usage][ui]") {
    avgen::ui::workspace::claude::Usage u;
    u.account = "gemini";
    u.status = "allowed";
    u.rateLimitType = "seven_day";
    u.utilization = 0.5;
    const auto m = avgen::ui::shell::usageMeterFrom(true, "gemini", "Your Google account", u,
                                                    std::chrono::system_clock::now(), false, "Antigravity CLI");
    CHECK(m.text == "Weekly 50%");
    CHECK(m.tooltip == "Your Google account: 50% of its weekly limit used");
}
