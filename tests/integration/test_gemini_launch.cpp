// ADR-3400: how agy is started. What Studio writes, that nothing starts unless agy reports exactly that, and that the reader
// follows a conversation. The agy here is the stand-in; its answers have the shapes 1.6.5 gave.

#include "integration/gemini_rig.hpp"

#include "ai/gemini_stream.hpp"

#include <algorithm>
#include <sstream>

#include <sys/stat.h>

using namespace avgen;
using gemini::json;
using gemini::Rig;
namespace fs = std::filesystem;

namespace {

// Whether a launch is refused, that the person is told so in words, and that nothing but the questions was started.
void refused(Rig& r, const std::string& what, const json& script) {
    CAPTURE(what);
    r.script(script);
    fs::remove(r.logFile());
    auto config = r.config();
    config.checkTimeout = std::chrono::milliseconds{3000};
    const auto launch = ai::GeminiLaunch::prepare(std::move(config));
    REQUIRE_FALSE(launch.has_value());
    const std::string& said = launch.error().message;
    CAPTURE(said);
    CHECK((said == ai::geminiSaid(ai::kGeminiRefused, false) || said == ai::geminiSaid(ai::kGeminiNoAnswer, false)));
    for (const json& s : r.records("start")) {
        CHECK_FALSE(s.at("question").get<std::string>().empty());
    }
}

json patched(const std::string& question, json operations) { return json{{"patch", {{question, std::move(operations)}}}}; }
json op(const std::string& what, const std::string& path, json value = nullptr) {
    json o{{"op", what}, {"path", path}};
    if (what != "remove") {
        o["value"] = std::move(value);
    }
    return json::array({o});
}

} // namespace

TEST_CASE("Gemini's launch files, command line and environment", "[ai][gemini][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("files");
    r.script(json::object());
    ::setenv("GEMINI_API_KEY", "a-key", 1);
    ::setenv("AVGEN_TEST_LEAK", "a-leak", 1);
    auto config = r.config();
    config.toolsOff = {"project.save"};
    const fs::path run = config.runDir;
    const auto launch = ai::GeminiLaunch::prepare(config);
    ::unsetenv("GEMINI_API_KEY");
    ::unsetenv("AVGEN_TEST_LEAK");
    REQUIRE(launch.has_value());

    const std::vector<std::string>& argv = launch->argv();
    CHECK(std::vector<std::string>(argv.begin(), argv.begin() + 4) ==
          std::vector<std::string>{ai::kSandboxExec, "-f", (run / "agy.sb").string(), AVGEN_FAKE_AGY});
    for (const std::string& a : argv) {
        CHECK(a.find("a-ticket") == std::string::npos); // anybody on the machine can read a command line
    }
    const json settings = json::parse(gemini::textOf(run / "settings.json"));
    CHECK(settings.at("agentMode") == "");
    CHECK(settings.at("allowNonWorkspaceAccess") == false);
    CHECK(settings.at("useG1Credits") == false);
    CHECK(settings.size() == 4);
    const auto has = [&](const char* list, const std::string& rule) {
        const json& l = settings.at("permissions").at(list);
        return std::find(l.begin(), l.end(), rule) != l.end();
    };
    CHECK(has("allow", "read_file(" + r.project.string() + ")"));
    CHECK(has("allow", "read_file(" + r.shelf.string() + ")"));
    CHECK(has("deny", "command(*)"));
    CHECK(has("deny", "write_file(*)"));
    CHECK(has("deny", "execute_url(*)"));
    CHECK(has("deny", "read_file(" + (r.project / "takes").string() + ")"));
    CHECK(has("deny", "read_file(" + (r.home / ".ssh").string() + ")"));
    CHECK(has("deny", "mcp(avgen/project.save)"));
    for (const char* f : {"settings.json", "guard.json", "agy.sb", "work/.agents/mcp_config.json", "work/.agents/hooks.json", "work/.agents/agents/avgen.md"}) {
        struct stat st {};
        INFO(f);
        REQUIRE(::stat((run / f).c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0400);
    }
    struct stat st {};
    REQUIRE(::stat(run.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
    // Nothing went into the project or agy's own folder.
    CHECK_FALSE(fs::exists(r.project / ".agents"));
    CHECK(gemini::textOf(r.agy / "settings.json") == "{\"mine\":true}");

    // Three questions, none of which reaches a model; no key and nothing of another program's in the environment.
    const auto starts = r.records("start");
    REQUIRE(starts.size() == 3);
    for (const json& s : starts) {
        const auto names = s.at("env").get<std::vector<std::string>>();
        const auto named = [&](const char* n) { return std::find(names.begin(), names.end(), n) != names.end(); };
        CHECK(named("AGY_CLI_DISABLE_AUTO_UPDATE"));
        CHECK(named("HOME"));
        CHECK(named("PWD"));
        CHECK_FALSE(named("GEMINI_API_KEY"));
        CHECK_FALSE(named("AVGEN_TEST_LEAK"));
        CHECK_FALSE(named("AVGEN_ATTACH_TICKET"));
        CHECK(s.at("cwd") == (run / "work").string());
    }
    // The sign-in's file is for agy to read. It is named in the profile and nowhere else.
    for (const char* f : {"settings.json", "work/.agents/mcp_config.json", "work/.agents/hooks.json", "work/.agents/agents/avgen.md"}) {
        CHECK(gemini::textOf(run / f).find("login.keychain") == std::string::npos);
    }
    const std::string profile = gemini::textOf(run / "agy.sb");
    int opened = 0;
    std::istringstream rules(profile);
    for (std::string rule; std::getline(rules, rule);) {
        if (rule.find("login.keychain-db") != std::string::npos && !rule.starts_with("(deny ")) {
            CAPTURE(rule);
            CHECK(rule.starts_with("(allow file-read* file-read-data (literal"));
            ++opened;
        }
    }
    CHECK(opened == 1);
}

TEST_CASE("Gemini is not started unless agy reports exactly what Studio wrote", "[ai][gemini][security][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("check");
    const std::string rules = "/command/data/permissions";
    refused(r, "a rule more in ours", patched("/permissions", op("add", rules + "/2/allow/-", "read_file(*)")));
    refused(r, "a deny missing", patched("/permissions", op("remove", rules + "/2/deny/0")));
    refused(r, "the person's own allow-everything", patched("/permissions", op("add", rules + "/1/allow", json::array({"read_file(*)"}))));
    refused(r, "the project's own", patched("/permissions", op("add", rules + "/0/allow", json::array({"command(*)"}))));
    refused(r, "a new kind of place for rules", patched("/permissions", op("add", rules + "/-", json{{"scope", "team"}})));
    refused(r, "ours not there", patched("/permissions", op("remove", rules + "/2")));
    refused(r, "ours twice", patched("/permissions", op("add", rules + "/-", json{{"scope", "global"}, {"allow", json::array({"command(*)"})}})));
    refused(r, "an unknown word beside ours", patched("/permissions", op("add", rules + "/2/ask", json::array({"command(*)"}))));
    const std::string config = "/command/data/config";
    refused(r, "auto mode", patched("/config", op("replace", config + "/agentMode", "auto")));
    refused(r, "files anywhere", patched("/config", op("replace", config + "/allowNonWorkspaceAccess", true)));
    refused(r, "always proceed", patched("/config", op("replace", config + "/toolPermission", "always-proceed")));
    refused(r, "paid credits", patched("/config", op("replace", config + "/useG1Credits", true)));
    refused(r, "another company's model", patched("/config", op("replace", config + "/customModelsConfig", json{{"url", "x"}})));
    refused(r, "a setting nobody has read", patched("/config", op("add", config + "/agentReach", "wide")));
    refused(r, "a setting gone", patched("/config", op("remove", config + "/agentMode")));
    { // everything that differs is named, and no value is
        r.script(patched("/config", json::array({json{{"op", "add"}, {"path", config + "/agentReach"}, {"value", "a-private-value"}},
                                                 json{{"op", "add"}, {"path", config + "/zoom"}, {"value", 2}},
                                                 json{{"op", "remove"}, {"path", config + "/verbosity"}},
                                                 json{{"op", "replace"}, {"path", config + "/statusLine"}, {"value", "a-private-value"}}})));
        const auto launch = ai::GeminiLaunch::prepare(r.config());
        REQUIRE_FALSE(launch.has_value());
        CHECK(launch.error().message == ai::geminiSaid(ai::kGeminiRefused, false)); // the names are for the log
    }
    const std::string hook = "/command/data/hooks";
    refused(r, "no hook", patched("/hooks", op("remove", hook + "/0")));
    refused(r, "a second hook", patched("/hooks", op("add", hook + "/-", json{{"name", "mine"}})));
    refused(r, "the hook off", patched("/hooks", op("replace", hook + "/0/enabled", false)));
    refused(r, "the hook on one tool", patched("/hooks", op("replace", hook + "/0/actions/0/matcher", "read_file")));
    refused(r, "another command", patched("/hooks", op("replace", hook + "/0/actions/0/command", "true")));
    refused(r, "the hook from elsewhere", patched("/hooks", op("replace", hook + "/0/source", "/x/hooks.json")));
    for (const char* q : {"/permissions", "/config", "/hooks"}) {
        CAPTURE(q);
        refused(r, "not JSON", json{{"answers", {{q, "Usage: agy"}}}});
        refused(r, "nothing", json{{"answers", {{q, ""}}}});
        refused(r, "an empty object", json{{"answers", {{q, json::object()}}}});
        refused(r, "an error", patched(q, op("replace", "/status", "ERROR")));
        refused(r, "another shape", patched(q, op("add", "/command/data/more", 1)));
        refused(r, "it fails", json{{"exit", {{q, 3}}}});
        refused(r, "no answer", json{{"hang", json::array({q})}});
    }
}

TEST_CASE("A new version of agy: what may be new, what may be gone, and what is said", "[ai][gemini][security][adr3400]") {
    ai::GeminiExpected want;
    want.allow = {"read_url(*)"};
    want.deny = {"command(*)"};
    json config{{"agentMode", ""}, {"allowNonWorkspaceAccess", false}, {"toolPermission", "request-review"}, {"useG1Credits", false}, {"sharedServer", "off"},
                {"permissions", {{"allow", want.allow}, {"deny", want.deny}}}};
    for (const char* k : {"agentViewOnStart", "altScreenMode", "artifactReviewPolicy", "bots", "clearScrollbackOnResize", "colorScheme", "copyOnSelect",
                          "customModelsConfig", "darkColorScheme", "disableSlashCommands", "editor", "editorMode", "enableTerminalSandbox", "gcp", "hideActiveItems",
                          "historySize", "lightColorScheme", "model", "modelProvider", "notifications", "orchestrator", "pickerGrouping", "queuedMessages",
                          "runningLightSpeed", "sandboxProxy", "seasonalThemesOff", "seasonalThemesOptIn", "showFeedbackSurvey", "showHeadlessSessions", "showThinking",
                          "showTips", "statusLine", "terminalTitle", "title", "trustedWorkspaces", "usageIndicators", "useTerminalCursor", "verbosity", "vimInsertFirst"}) {
        config[k] = nullptr;
    }
    std::string noted;
    const auto check = [&](const json& c) {
        return ai::checkGeminiConfig(json{{"status", "SUCCESS"}, {"command", {{"name", "config"}, {"data", {{"config", c}}}}}}, want, &noted);
    };
    REQUIRE(check(config).empty());
    CHECK(noted.empty());
    for (const json& off : {json(), json(false), json(""), json("off"), json::array(), json::object()}) {
        CAPTURE(off.dump());
        json c = config;
        c["agentReach"] = off;
        CHECK(check(c).empty());
        CHECK(noted == "new settings, all off: agentReach");
    }
    for (const json& on : {json(true), json(0), json(1), json("on"), json("a-private-value"), json::array({"x"}), json{{"on", false}}}) {
        CAPTURE(on.dump());
        json c = config;
        c["agentReach"] = on;
        CHECK(check(c) == "new settings: agentReach");
    }
    { // 1.6.6's own
        json c = config;
        c["agentViewGrouping"] = "status";
        CHECK(check(c).empty());
        CHECK(noted.empty());
        for (const json& other : {json("/bin/sh"), json("two words"), json(std::string(21, 'a')), json("a:b"), json(true), json(1), json::array({"status"}), json{{"by", "status"}}}) {
            CAPTURE(other.dump());
            c["agentViewGrouping"] = other;
            CHECK(check(c) == "new settings: agentViewGrouping");
        }
    }
    json c = config;
    c.erase("showTips");
    c.erase("colorScheme");
    CHECK(check(c).empty());
    CHECK(noted == "missing settings, of its looks only: colorScheme, showTips");
    c.erase("statusLine"); // Studio depends on it being empty
    CHECK(check(c) == "missing settings: statusLine");
    for (const char* depended : {"agentMode", "allowNonWorkspaceAccess", "toolPermission", "useG1Credits", "sharedServer", "permissions", "modelProvider",
                                 "customModelsConfig", "bots", "orchestrator", "sandboxProxy", "trustedWorkspaces", "enableTerminalSandbox"}) {
        CAPTURE(depended);
        json without = config;
        without.erase(depended);
        CHECK(check(without) == std::string("missing settings: ") + depended);
    }

    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("newer");
    json script = patched("/config", op("add", "/command/data/config/agentReach", false));
    script["version"] = "1.6.7";
    r.script(script);
    CHECK(ai::GeminiLaunch::prepare(r.config()).has_value());
    script = patched("/config", op("add", "/command/data/config/agentReach", true));
    script["version"] = "agy version 1.6.7 (somebody@example.com)";
    r.script(script);
    for (const bool claudeToo : {false, true}) {
        auto cfg = r.config();
        cfg.claudeToo = claudeToo;
        const auto launch = ai::GeminiLaunch::prepare(cfg);
        REQUIRE_FALSE(launch.has_value());
        CHECK(launch.error().message == std::string("Google has updated Antigravity CLI to 1.6.7, and AV Gen hasn't checked it yet. Gemini is paused until it has. "
                                                    "Your chat is safe") + (claudeToo ? ", and Claude still works." : "."));
    }
}

TEST_CASE("Nothing is started when agy is not signed by Google", "[ai][gemini][security][adr3400]") {
    Rig r("signer");
    r.script(json::object());
    auto config = r.config();
    config.signer = ai::GeminiLaunchConfig{}.signer;
    CHECK(config.signer == ai::kGoogleSigned);
    if (ai::artSandboxSupported()) {
        const auto launch = ai::GeminiLaunch::prepare(config);
        REQUIRE_FALSE(launch.has_value());
        CHECK(launch.error().message == ai::geminiSaid(ai::kGeminiNotGoogles, false));
        CHECK(r.records("start").empty());
        CHECK(fs::is_empty(config.runDir));
    }
    // A yes is for that file as it was, not for its name.
    const fs::path copy = r.root / "agy";
    fs::copy_file(AVGEN_FAKE_AGY, copy);
    CHECK(ai::codeSatisfies(copy, gemini::kFakeSigned));
    CHECK_FALSE(ai::codeSatisfies(copy, ai::kGoogleSigned));
    std::ofstream(copy, std::ios::binary | std::ios::in | std::ios::out).seekp(20000) << "changed";
    CHECK_FALSE(ai::codeSatisfies(copy, gemini::kFakeSigned));
    CHECK_FALSE(ai::codeSatisfies(r.root / "nothing", gemini::kFakeSigned));
}

TEST_CASE("Gemini is not started when agy cannot write down a server's tools", "[ai][gemini][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("notes");
    r.script(json::object());
    auto config = r.config();
    config.server = "avgen-engine";
    fs::remove_all(r.agy / "mcp");
    SECTION("no folder yet: it is made, for this server") {
        const auto launch = ai::GeminiLaunch::prepare(config);
        REQUIRE(launch.has_value());
        CHECK(fs::is_directory(r.agy / "mcp" / "avgen-engine"));
        CHECK(gemini::textOf(config.runDir / "agy.sb").find("mcp/avgen-engine\")") != std::string::npos);
        const auto& allow = launch->expected().allow;
        CHECK(std::ranges::count(allow, "mcp(avgen-engine/*)") == 1);
        CHECK(std::ranges::count(allow, "mcp(avgen/*)") == 0);
    }
    SECTION("a folder nobody can write in") {
        fs::create_directories(r.agy / "mcp" / "avgen-engine");
        fs::permissions(r.agy / "mcp" / "avgen-engine", fs::perms::owner_read | fs::perms::owner_exec);
        const auto launch = ai::GeminiLaunch::prepare(config);
        fs::permissions(r.agy / "mcp" / "avgen-engine", fs::perms::owner_all);
        REQUIRE_FALSE(launch.has_value());
        CHECK(launch.error().message == ai::geminiSaid(ai::kGeminiNoToolFolder, false));
    }
    SECTION("a file where the folder should be") {
        gemini::put(r.agy / "mcp", "x");
        const auto launch = ai::GeminiLaunch::prepare(config);
        REQUIRE_FALSE(launch.has_value());
        CHECK(launch.error().message == ai::geminiSaid(ai::kGeminiNoToolFolder, false));
    }
}

TEST_CASE("The ports of the person's proxy", "[ai][gemini][adr3400]") {
    CHECK(ai::proxyPorts({"PATH=/bin", "NO_PROXY=x:9"}).empty());
    CHECK(ai::proxyPorts({"HTTPS_PROXY=http://proxy.test:3128", "https_proxy=proxy.test:3128", "HTTP_PROXY=http://u:p@proxy.test:8080/"}) == std::vector<int>{3128, 8080});
    CHECK(ai::proxyPorts({"HTTP_PROXY=http://proxy.test", "HTTPS_PROXY=https://[::1]"}) == std::vector<int>{80, 443});
    CHECK(ai::proxyPorts({"HTTP_PROXY=", "HTTPS_PROXY=http://proxy.test:99999", "https_proxy=x:1)(allow"}).empty());
}

TEST_CASE("Gemini's launch refuses what it cannot keep closed", "[ai][gemini][security][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("refuse");
    r.script(json::object());
    const auto with = [&](auto change) {
        auto c = r.config();
        change(c);
        return ai::GeminiLaunch::prepare(std::move(c)).has_value();
    };
    CHECK(with([](auto&) {}));
    CHECK_FALSE(with([](auto& c) { c.model = "claude-opus-4"; }));
    CHECK_FALSE(with([](auto& c) { c.model = "gpt-oss-120b"; }));
    CHECK_FALSE(with([](auto& c) { c.model = ""; }));
    CHECK_FALSE(with([](auto& c) { c.model = "gemini-x --dangerously-skip-permissions"; }));
    CHECK_FALSE(with([](auto& c) { c.ticket = ""; }));
    CHECK_FALSE(with([](auto& c) { c.conversation = "../../x"; }));
    CHECK_FALSE(with([](auto& c) { c.server = "other"; }));
    CHECK_FALSE(with([](auto& c) { c.server = "avgen-../mail"; }));
    CHECK_FALSE(with([](auto& c) { c.executable = "agy"; }));
    CHECK_FALSE(with([](auto& c) { c.executable = "/not/there/agy"; }));
    CHECK_FALSE(with([](auto& c) { gemini::put(c.runDir / "work" / ".agents" / "hooks.json", "{}"); })); // not empty
    // A folder that would open agy's own folder, or the whole home, is left out rather than opened.
    auto wide = r.config();
    wide.readableFolders = {r.home, r.home / ".gemini", r.shelf};
    const auto launch = ai::GeminiLaunch::prepare(wide);
    REQUIRE(launch.has_value());
    const auto& allow = launch->expected().allow;
    CHECK(std::count_if(allow.begin(), allow.end(), [](const std::string& a) { return a.starts_with("read_file("); }) == 2);

    SECTION("a file changed after the check") {
        for (const char* f : {"settings.json", "work/.agents/hooks.json", "guard.json", "agy.sb"}) {
            CAPTURE(f);
            auto config = r.config();
            const fs::path file = config.runDir / f;
            const auto checked = ai::GeminiLaunch::prepare(config);
            REQUIRE(checked.has_value());
            fs::remove(file);
            gemini::put(file, "{}");
            const auto child = checked->start();
            CHECK_FALSE(child.has_value());
        }
    }
}

TEST_CASE("A Gemini conversation, read as it comes: init, words, tools and the end", "[ai][gemini][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("talk");
    r.script(json::object());
    auto config = r.config();
    config.conversation = "11111111-2222-4333-8444-555555555555";
    const auto launch = ai::GeminiLaunch::prepare(config);
    REQUIRE(launch.has_value());
    CHECK(launch->resumes());
    r.script(gemini::oneTurn(json::array({gemini::call("read_file", json{{"Path", (r.project / "notes.txt").string()}})})));
    const auto said = r.run(*launch, true);
    CHECK(said.exit == 0);
    REQUIRE(said.lines.size() > 3);
    CHECK(launch->checkInit(said.lines.front()).empty());
    ai::GeminiStreamReader reader;
    reader.wrote("message-1");
    std::vector<ai::StreamKind> kinds;
    std::string text;
    for (const json& l : said.lines) {
        for (const ai::StreamEvent& e : reader.read(l.dump())) {
            kinds.push_back(e.kind);
            CHECK(e.sessionId == config.conversation);
            text = e.kind == ai::StreamKind::Result ? e.resultText : text;
        }
    }
    using enum ai::StreamKind;
    CHECK(kinds == std::vector<ai::StreamKind>{Init, Init, UserMessage, Assistant, ToolResults, Assistant, Result});
    CHECK(text == "done");

    // An init that is not the launch that was checked.
    json wrong = said.lines.front();
    for (const auto& [key, value] : {std::pair{"model", "gemini-other"}, std::pair{"agent", "default"}, std::pair{"cwd", "/"},
                                     std::pair{"permission_mode", "always-proceed"}}) {
        json w = wrong;
        w["init"][key] = value;
        INFO(key);
        CHECK_FALSE(launch->checkInit(w).empty());
        w["init"].erase(key);
        CHECK_FALSE(launch->checkInit(w).empty());
    }
}
