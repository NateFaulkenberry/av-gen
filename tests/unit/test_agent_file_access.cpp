// ADR-3085..3087: what Studio's Claude roles may read. The readable-folder setting's checks (every closed place, a
// symlink escape, `..`, broad roots), the launch's exact allow and deny strings for each role, the art agent's read
// guard, and the setting's storage. The real Claude Code's handling of these rules is the [.claude-cli] contract case
// (test_claude_files_contract.cpp).

#include "ai/agent_roles.hpp"
#include "ai/claude_session.hpp"
#include "ai/file_access.hpp"
#include "ai/read_guard.hpp"
#include "ai/context.hpp"
#include "app/claude_accounts.hpp"
#include "app/settings.hpp"
#include "take/take_audio.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

#include <sys/wait.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Tree {
    fs::path root;
    fs::path home;
    ai::FileAccessEnv env;
    Tree() {
        std::random_device rd;
        root = fs::canonical(fs::temp_directory_path()) / ("avgen-fa-" + std::to_string(rd()));
        home = root / "home";
        for (const char* d : {"Desktop/refs", "Desktop/sub dir/new", ".ssh", ".claude", ".aws", ".config/gh", "Library/Keychains",
                              "Library/Application Support/avgen", "Documents", "prefs", "tmp/avgen-art-1-0", "outside"}) {
            fs::create_directories((d[0] == 'p' || d[0] == 't' || d[0] == 'o' ? root : home) / d);
        }
        std::ofstream(home / "Desktop" / "refs" / "a.txt") << "a";
        env.home = home;
        env.accountHome = home;
        env.prefsDir = root / "prefs";
        env.tempDir = root / "tmp";
    }
    ~Tree() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    [[nodiscard]] std::string refused(const std::string& entry) const {
        auto r = ai::checkReadableFolder(entry, env);
        return r ? std::string{} : r.error().message;
    }
};

std::string at(const std::vector<std::string>& argv, const std::string& flag) {
    const auto it = std::find(argv.begin(), argv.end(), flag);
    return it == argv.end() || it + 1 == argv.end() ? std::string("<absent>") : *(it + 1);
}

std::vector<std::string> all(const std::vector<std::string>& argv, const std::string& flag) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag) {
            out.push_back(argv[i + 1]);
        }
    }
    return out;
}

} // namespace

TEST_CASE("Readable folders: the Desktop can be added; every closed place, broad root, symlink escape and .. refused",
          "[ai][file-access][adr3085]") {
    Tree t;
    // The default resolves from the home it is given, never a hard-coded path.
    auto desktop = ai::checkReadableFolder("~/Desktop", t.env);
    REQUIRE(desktop.has_value());
    CHECK(*desktop == t.home / "Desktop");
    CHECK(ai::checkReadableFolder("~/Desktop/refs", t.env).value() == t.home / "Desktop" / "refs");
    CHECK(ai::checkReadableFolder((t.home / "Documents").string(), t.env).has_value());
    CHECK(ai::checkReadableFolder((t.root / "outside").string(), t.env).has_value());

    SECTION("every closed place, and anything inside one") {
        for (const char* closed : {"~/.claude", "~/.ssh", "~/.aws", "~/.config/gh", "~/Library/Keychains",
                                   "~/Library/Application Support/avgen"}) {
            INFO(closed);
            CHECK(t.refused(closed).find("may never read") != std::string::npos);
        }
        fs::create_directories(t.home / ".ssh" / "deep");
        CHECK(t.refused("~/.ssh/deep").find("is inside") != std::string::npos);
        CHECK(t.refused((t.root / "prefs").string()).find("may never read") != std::string::npos);
        // The art lane's scratch folders, and the temporary folder that holds them.
        CHECK(t.refused((t.root / "tmp" / "avgen-art-1-0").string()).find("art agent's scratch") != std::string::npos);
        CHECK(t.refused((t.root / "tmp").string()).find("contains") != std::string::npos);
    }
    SECTION("a folder that contains a closed place") {
        for (const char* broad : {"~/.config", "~/Library", "~/Library/Application Support"}) {
            INFO(broad);
            CHECK(t.refused(broad).find("contains") != std::string::npos);
        }
    }
    SECTION("broad roots") {
        for (const std::string& e : {std::string("/"), std::string("~"), std::string("~/"), std::string("/Users"),
                                     std::string("/System"), t.home.string(), t.home.parent_path().string()}) {
            INFO(e);
            CHECK_FALSE(t.refused(e).empty());
        }
        CHECK(t.refused("/").find("too broad") != std::string::npos);
        CHECK(t.refused("~").find("too broad") != std::string::npos);
        CHECK(t.refused("/System").find("too broad") != std::string::npos);
    }
    SECTION("a symlink that resolves to a closed place or a broad root") {
        fs::create_directory_symlink(t.home / ".ssh", t.home / "Desktop" / "keys");
        CHECK(t.refused("~/Desktop/keys").find("is inside") != std::string::npos);
        fs::create_directory_symlink(t.home, t.home / "Desktop" / "everything");
        CHECK(t.refused("~/Desktop/everything").find("too broad") != std::string::npos);
        fs::create_directory_symlink(t.home / "Library", t.root / "outside" / "lib");
        CHECK(t.refused((t.root / "outside" / "lib").string()).find("contains") != std::string::npos);
        // A link to an ordinary folder is fine, and resolves.
        fs::create_directory_symlink(t.root / "outside", t.home / "Desktop" / "elsewhere");
        CHECK(ai::checkReadableFolder("~/Desktop/elsewhere", t.env).value() == t.root / "outside");
    }
    SECTION("`..` is resolved before anything is checked") {
        CHECK(t.refused("~/Desktop/../.ssh").find("may never read") != std::string::npos);
        std::string climb = "~/Desktop"; // far enough to reach "/" from any temporary folder
        for (int i = 0; i < 40; ++i) {
            climb += "/..";
        }
        INFO(t.refused(climb));
        CHECK(t.refused(climb).find("too broad") != std::string::npos);
        CHECK(t.refused("~/Desktop/refs/../..").find("too broad") != std::string::npos);
    }
    SECTION("not a folder, not a full path, or a path the rules cannot carry") {
        CHECK(t.refused("~/Desktop/refs/a.txt").find("is not a folder") != std::string::npos);
        CHECK(t.refused("~/Desktop/nope").find("does not exist") != std::string::npos);
        CHECK(t.refused("Desktop").find("not a full path") != std::string::npos);
        CHECK_FALSE(t.refused("").empty());
        for (const char* odd : {"refs (old)", "a,b", "star*", "q?", "[x]", "{y}", "bang!", "back\\slash"}) {
            INFO(odd);
            fs::create_directories(t.home / "Desktop" / odd);
            CHECK(t.refused(std::string("~/Desktop/") + odd).find("cannot carry") != std::string::npos);
        }
    }
    SECTION("the account's own home is closed too when HOME points elsewhere") {
        ai::FileAccessEnv env = t.env;
        env.home = t.root / "outside";
        fs::create_directories(env.home / "Desktop");
        CHECK(ai::checkReadableFolder("~/Desktop", env).value() == t.root / "outside" / "Desktop");
        CHECK(ai::checkReadableFolder((t.home / ".ssh").string(), env).error().message.find("may never read") !=
              std::string::npos);
    }
}

TEST_CASE("Readable folders: the launch's set, each entry checked, a closed place that cannot be a rule closes all",
          "[ai][file-access][adr3085]") {
    Tree t;
    const ai::ReadAccess a = ai::resolveReadAccess({"~/Desktop", "~/Desktop", "~/.ssh", "/", "~/Documents"}, t.env);
    CHECK(a.folders == std::vector<fs::path>{t.home / "Desktop", t.home / "Documents"});
    CHECK(a.refused.size() == 2);
    // Every closed place, as written (and resolved when that differs), the art scratch as a pattern.
    for (const fs::path& p : {t.home / ".claude", t.home / "Library/Keychains", t.home / ".ssh", t.home / ".aws",
                              t.home / ".config/gh", t.home / "Library/Application Support/avgen", t.root / "prefs",
                              fs::path("/Library/Keychains")}) {
        INFO(p);
        CHECK(std::find(a.denied.begin(), a.denied.end(), p.string()) != a.denied.end());
    }
    CHECK(std::find(a.denied.begin(), a.denied.end(), (t.root / "tmp" / "avgen-art-*").string()) != a.denied.end());

    ai::FileAccessEnv odd = t.env;
    odd.prefsDir = t.root / "prefs (copy)";
    const ai::ReadAccess none = ai::resolveReadAccess({"~/Desktop"}, odd);
    CHECK(none.folders.empty());
    REQUIRE(none.refused.size() == 1);
    CHECK(none.refused[0].find("cannot be written as a rule") != std::string::npos);
}

TEST_CASE("Readable folders: a default whose folder is missing is skipped quietly; a person's missing entry is refused",
          "[ai][file-access][adr3085]") {
    Tree t; // has Desktop and Documents, but no Documents/AV Gen
    const ai::ReadAccess missing = ai::resolveReadAccess({"~/Desktop", "~/Documents/AV Gen"}, t.env);
    CHECK(missing.folders == std::vector<fs::path>{t.home / "Desktop"});
    CHECK(missing.refused.empty());
    CHECK(ai::absentDefaultReadableFolder("~/Documents/AV Gen", t.env));
    // A person's own entry that has gone missing keeps the refusal.
    const ai::ReadAccess own = ai::resolveReadAccess({"~/Documents/Mine"}, t.env);
    REQUIRE(own.refused.size() == 1);
    CHECK(own.refused[0].find("does not exist") != std::string::npos);
    CHECK_FALSE(ai::absentDefaultReadableFolder("~/Documents/Mine", t.env));

    // Present: granted, and the launch carries it as --add-dir and as an allow rule, space and all.
    fs::create_directories(t.home / "Documents" / "AV Gen" / "Neon");
    const ai::ReadAccess present = ai::resolveReadAccess({"~/Desktop", "~/Documents/AV Gen"}, t.env);
    CHECK(present.refused.empty());
    REQUIRE(present.folders.size() == 2);
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/prefs/claude/accounts/acc-1";
    c.projectDir = "/Users/someone/Projects/Tide";
    c.projectKey = "p-1";
    c.roleText = "role";
    c.readableFolders = present.folders;
    c.deniedReads = present.denied;
    const auto argv = ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt);
    const std::string avgen = (t.home / "Documents" / "AV Gen").string();
    CHECK(all(argv, "--add-dir") == std::vector<std::string>{"/Users/someone/Projects/Tide", (t.home / "Desktop").string(), avgen});
    CHECK(at(argv, "--allowedTools").find("Read(/" + avgen + "/**)") != std::string::npos);
}

TEST_CASE("The launch: exact allow and deny rules for the orchestrator, the engine agent and the art agent",
          "[ai][file-access][adr3085][adr3086][adr3087]") {
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/prefs/claude/accounts/acc-1";
    c.projectDir = "/Users/someone/Projects/Tide";
    c.projectKey = "p-1";
    c.roleText = "role";
    c.readableFolders = {"/Users/someone/Desktop", "/Volumes/Work/refs"};
    c.deniedReads = {"/Users/someone/.claude", "/Users/someone/.ssh", "/private/var/folders/x/T/avgen-art-*"};
    c.agents = ai::defaultAgentRoles();
    const auto argv = ai::claudeArguments(c, "/run/mcp.json", "11111111-1111-4111-8111-111111111111", std::nullopt,
                                          fs::path("/run/agents.json"));
    // The orchestrator (session-wide: every agent runs under these rules).
    CHECK(at(argv, "--tools") == "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch,TaskStop");
    CHECK(at(argv, "--allowedTools") ==
          "mcp__avgen__*,Read(//Users/someone/Projects/Tide/**),Read(//Users/someone/Desktop/**),"
          "Read(//Volumes/Work/refs/**),"
          "Read(//prefs/claude/accounts/acc-1/projects/p-1/11111111-1111-4111-8111-111111111111/tool-results/**),"
          "WebSearch,WebFetch,TaskStop,mcp__avgen-engine__*,mcp__avgen-art__*,mcp__avgen-reviewer__*");
    CHECK(at(argv, "--disallowedTools") ==
          "Read(//**/takes/*/audio.wav),Read(//Users/someone/.claude/**),Read(//Users/someone/.ssh/**),"
          "Read(//private/var/folders/x/T/avgen-art-*/**)");
    CHECK(all(argv, "--add-dir") ==
          std::vector<std::string>{"/Users/someone/Projects/Tide", "/Users/someone/Desktop", "/Volumes/Work/refs"});
    for (const char* banned : {"Bash", "Edit", "Write", "NotebookEdit", "MultiEdit"}) {
        const std::string tools = "," + at(argv, "--tools") + ",";
        CHECK(tools.find(std::string(",") + banned + ",") == std::string::npos);
        CHECK(at(argv, "--allowedTools").find(banned) == std::string::npos);
    }
    // Never a bare Glob or Grep rule: that would let them look anywhere.
    const std::string allowed = "," + at(argv, "--allowedTools") + ",";
    CHECK(allowed.find(",Glob") == std::string::npos);
    CHECK(allowed.find(",Grep") == std::string::npos);

    // The agents: the engine agent lists and searches; the art agent keeps Read alone, behind its read guard.
    const std::map<std::string, std::string> tickets{{"engine", "te"}, {"art", "ta"}};
    const std::string guard = ai::readGuardShellCommand("/Applications/AV Gen.app/Contents/MacOS/avgen", c.projectDir);
    CHECK(guard == "'/Applications/AV Gen.app/Contents/MacOS/avgen' agent-read-guard '/Users/someone/Projects/Tide' || exit 2");
    const json file = json::parse(ai::agentsFileText(c.agents, "/app/avgen", {"mcp", "--attach"}, "/run/s", tickets, guard));
    CHECK(file.at("engine").at("tools") ==
          json::array({"mcp__avgen-engine__*", "Read", "Glob", "Grep", "WebSearch", "WebFetch"}));
    CHECK_FALSE(file.at("engine").contains("hooks"));
    CHECK(file.at("art").at("tools") == json::array({"mcp__avgen-art__*", "Read", "WebSearch", "WebFetch"}));
    CHECK(file.at("art").at("hooks") ==
          json::parse(R"({"PreToolUse":[{"matcher":"Read|Glob|Grep","hooks":[{"type":"command","command":)" +
                      json(guard).dump() + "}]}]}"));

    SECTION("no readable folders: the project alone, and the closed places still closed") {
        c.readableFolders.clear();
        const auto bare = ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt);
        CHECK(at(bare, "--allowedTools") ==
              "mcp__avgen__*,Read(//Users/someone/Projects/Tide/**),Read(//prefs/claude/accounts/acc-1/projects/p-1/s/tool-results/**),"
              "WebSearch,WebFetch,TaskStop,mcp__avgen-engine__*,mcp__avgen-art__*,mcp__avgen-reviewer__*");
        CHECK(all(bare, "--add-dir") == std::vector<std::string>{"/Users/someone/Projects/Tide"});
        CHECK(at(bare, "--disallowedTools") != "<absent>");
    }
    SECTION("a project path the rules cannot carry gets no rule of its own, only its --add-dir") {
        c.projectDir = "/Users/someone/a,Glob";
        c.readableFolders.clear();
        const auto odd = ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt);
        CHECK(at(odd, "--allowedTools") == "mcp__avgen__*,Read(//prefs/claude/accounts/acc-1/projects/p-1/s/tool-results/**),"
                                            "WebSearch,WebFetch,TaskStop,mcp__avgen-engine__*,mcp__avgen-art__*,mcp__avgen-reviewer__*");
        CHECK(all(odd, "--add-dir") == std::vector<std::string>{"/Users/someone/a,Glob"});
    }
}

TEST_CASE("The session's tool-results folder: every role may Read it, and Studio's preferences stay closed around it",
          "[ai][file-access][tool-results]") {
    // Claude Code saves an answer too large to hand over to <config>/projects/<key>/<session>/tool-results/ and tells the
    // model to Read it there; in Studio that is inside the preferences folder, a closed place, and the Read was refused.
    Tree t;
    const fs::path prefs = t.root / "prefs";
    const fs::path account = prefs / "claude" / "accounts" / "acc-1";
    const fs::path transcripts = prefs / "claude" / "transcripts";
    fs::create_directories(account);
    fs::create_directories(transcripts / "p-1" / "sess-1" / "tool-results");
    fs::create_directory_symlink(fs::path("..") / ".." / "transcripts", account / "projects");
    const fs::path project = t.root / "project";
    fs::create_directories(project);
    const ai::ReadAccess access = ai::resolveReadAccess({"~/Desktop"}, t.env);
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = account;
    c.projectDir = project;
    c.projectKey = "p-1";
    c.roleText = "role";
    c.readableFolders = access.folders;
    c.deniedReads = access.denied;
    c.studioData = ai::studioDataPaths(t.env);
    c.agents = ai::defaultAgentRoles();
    const fs::path written = account / "projects" / "p-1" / "sess-1" / "tool-results";
    const fs::path resolvedForm = transcripts / "p-1" / "sess-1" / "tool-results";

    const ai::ToolResultsAccess granted = ai::claudeToolResultsAccess(c, "sess-1", std::nullopt);
    INFO(granted.withheld);
    CHECK(granted.folders == std::vector<fs::path>{written, resolvedForm});
    const auto argv = ai::claudeArguments(c, "/run/mcp.json", "sess-1", std::nullopt, fs::path("/run/agents.json"));
    const std::string allowed = at(argv, "--allowedTools");
    CHECK(allowed.find(ai::readRule(written.string())) != std::string::npos);
    CHECK(allowed.find(ai::readRule(resolvedForm.string())) != std::string::npos);
    // The preferences folder's deny gives way (a deny wins over any allow), and only it: every other closed place stays.
    const std::string denied = at(argv, "--disallowedTools");
    CHECK(denied.find(ai::readRule(prefs.string())) == std::string::npos);
    for (const char* closed : {".ssh", ".claude", ".aws", ".config/gh", "Library/Keychains", "Library/Application Support/avgen"}) {
        INFO(closed);
        CHECK(denied.find(ai::readRule((t.home / closed).string())) != std::string::npos);
    }
    // No allow reaches anything else of the preferences folder: the allows are the project, the Desktop and the folder.
    std::size_t rules = 0;
    for (std::size_t at = allowed.find("Read("); at != std::string::npos; at = allowed.find("Read(", at + 1)) {
        ++rules;
    }
    CHECK(rules == 4);
    for (const fs::path& f : access.folders) {
        CHECK_FALSE(ai::pathWithin(f, prefs));
        CHECK_FALSE(ai::pathWithin(prefs, f));
    }

    SECTION("a resumed conversation's own folder beside its transcript is the session's too") {
        const ai::ToolResultsAccess resumed = ai::claudeToolResultsAccess(c, "sess-1", transcripts / "p-1" / "sess-1.jsonl");
        CHECK(resumed.folders == std::vector<fs::path>{written, resolvedForm});
    }
    SECTION("a project folder inside the preferences folder: nothing granted, every deny kept") {
        c.projectDir = prefs / "inside";
        fs::create_directories(c.projectDir);
        const ai::ToolResultsAccess none = ai::claudeToolResultsAccess(c, "sess-1", std::nullopt);
        CHECK(none.folders.empty());
        CHECK(none.denied == c.deniedReads);
        CHECK(at(ai::claudeArguments(c, "/run/mcp.json", "sess-1", std::nullopt), "--disallowedTools")
                  .find(ai::readRule(prefs.string())) != std::string::npos);
    }
    SECTION("an account folder inside a closed place that is not Studio's own data: nothing granted") {
        c.configDir = t.home / ".claude" / "acc";
        const ai::ToolResultsAccess none = ai::claudeToolResultsAccess(c, "sess-1", std::nullopt);
        CHECK(none.folders.empty());
        CHECK(none.denied == c.deniedReads);
    }
    SECTION("a session id that is not one path component: nothing granted") {
        CHECK(ai::claudeToolResultsAccess(c, "../x", std::nullopt).folders.empty());
        CHECK(ai::claudeToolResultsAccess(c, "", std::nullopt).folders.empty());
    }
    SECTION("the art agent's read guard lets it in too, and nowhere else of the preferences folder") {
        const auto read = [&](const fs::path& p) {
            return ai::readGuardRefusal(json{{"tool_name", "Read"}, {"tool_input", {{"file_path", p.string()}}}},
                                        std::vector<fs::path>{project, written});
        };
        std::ofstream(resolvedForm / "mcp-avgen-art-1.txt") << "x";
        CHECK(read(written / "mcp-avgen-art-1.txt").empty());
        CHECK(read(resolvedForm / "mcp-avgen-art-1.txt").empty());
        CHECK_FALSE(read(account / "projects" / "p-1" / "other" / "tool-results" / "x.txt").empty());
        CHECK_FALSE(read(written / ".." / ".." / "sess-1.jsonl").empty());
        CHECK_FALSE(read(prefs / "settings.json").empty());
        CHECK(ai::readGuardShellCommand("/app/avgen", project, {written}) ==
              "'/app/avgen' agent-read-guard '" + project.string() + "' '" + written.string() + "' || exit 2");
    }
}

TEST_CASE("The art agent's read guard: inside the project only, symlinks and .. resolved, closed on anything odd",
          "[ai][file-access][adr3087]") {
    Tree t;
    const fs::path project = t.root / "project";
    fs::create_directories(project / "references");
    std::ofstream(project / "references" / "r.txt") << "r";
    fs::create_directory_symlink(t.home / "Desktop", project / "desk-link");
    const auto call = [&](const std::string& tool, json input, const std::string& cwd = {}) {
        json in{{"tool_name", tool}, {"tool_input", std::move(input)}};
        if (!cwd.empty()) {
            in["cwd"] = cwd;
        }
        return ai::readGuardRefusal(in, project);
    };
    CHECK(call("Read", {{"file_path", (project / "references" / "r.txt").string()}}).empty());
    CHECK(call("Read", {{"file_path", "references/r.txt"}}, project.string()).empty());
    CHECK(call("Glob", {{"pattern", "**/*"}}, project.string()).empty());
    CHECK(call("Grep", {{"pattern", "/needle/"}, {"path", (project / "references").string()}}).empty());
    CHECK_FALSE(call("Read", {{"file_path", (t.home / "Desktop" / "refs" / "a.txt").string()}}).empty());
    CHECK_FALSE(call("Read", {{"file_path", (project / "references" / ".." / ".." / "home" / ".ssh" / "id").string()}}).empty());
    CHECK_FALSE(call("Read", {{"file_path", (project / "desk-link" / "refs" / "a.txt").string()}}).empty());
    CHECK_FALSE(call("Read", {{"file_path", "~/Desktop/refs/a.txt"}}).empty());
    CHECK_FALSE(call("Read", {{"file_path", "../home/Desktop/refs/a.txt"}}, project.string()).empty());
    CHECK_FALSE(call("Glob", {{"pattern", (t.home / "Desktop" / "**").string()}}, project.string()).empty());
    CHECK_FALSE(call("Glob", {{"pattern", "../**"}}, project.string()).empty());
    CHECK_FALSE(call("Grep", {{"pattern", "x"}, {"path", t.home.string()}}).empty());
    CHECK_FALSE(call("Grep", {{"pattern", "x"}, {"glob", "/etc/*"}}, project.string()).empty());
    CHECK_FALSE(call("Bash", {{"command", "ls"}}).empty());
    CHECK_FALSE(ai::readGuardRefusal(json("garbage"), project).empty());
    CHECK_FALSE(ai::readGuardRefusal(json{{"tool_name", "Read"}, {"tool_input", json::object()}}, project).empty());
    // A project-relative path with no cwd cannot be placed: refused.
    CHECK_FALSE(call("Read", {{"file_path", "references/r.txt"}}).empty());

#ifdef AVGEN_ATTACH_HELPER
    SECTION("the hook command as Claude Code runs it: exit 0 inside, 2 outside, 2 when the executable cannot run") {
        const auto run = [&](const std::string& command, const json& in) {
            const fs::path input = t.root / "hook-in.json";
            std::ofstream(input) << in.dump();
            const std::string sh = "/bin/sh -c " + json(command).dump() + " < '" + input.string() + "' 2>/dev/null";
            const int status = std::system(sh.c_str());
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        };
        const std::string guard = ai::readGuardShellCommand(AVGEN_ATTACH_HELPER, project);
        const json inside{{"tool_name", "Read"}, {"tool_input", {{"file_path", (project / "references" / "r.txt").string()}}}};
        const json outside{{"tool_name", "Read"}, {"tool_input", {{"file_path", (t.home / ".ssh").string()}}}};
        CHECK(run(guard, inside) == 0);
        CHECK(run(guard, outside) == 2);
        CHECK(run(ai::readGuardShellCommand(t.root / "no-such-avgen", project), inside) == 2);
    }
#endif
}

TEST_CASE("Settings > Folders and files: only the AV Gen folder by default, kept as written, odd entries dropped",
          "[app][claude][file-access][adr3085]") {
    namespace cl = app::claude;
    const cl::ClaudeSettings fresh;
    const std::vector<std::string> defaults{"~/Documents/AV Gen"};
    CHECK(fresh.readableFolders == defaults);
    CHECK(fresh.toJson().at("readableFolders") == json::array({"~/Documents/AV Gen"}));
    // Absent: the default. Present and empty: none (the person removed every folder).
    CHECK(cl::ClaudeSettings::fromJson(json::object())->readableFolders == defaults);
    // A saved list is kept as written: an old file's ["~/Desktop"] does not gain the newer default (no migration).
    CHECK(cl::ClaudeSettings::fromJson(json{{"readableFolders", json::array({"~/Desktop"})}})->readableFolders ==
          std::vector<std::string>{"~/Desktop"});
    CHECK(cl::ClaudeSettings::fromJson(json{{"readableFolders", json::array()}})->readableFolders.empty());
    const auto read = cl::ClaudeSettings::fromJson(
        json{{"readableFolders", json::array({"~/Desktop", "/Volumes/Work/refs", "relative/x", 7, "~/Desktop", "", "~user/x",
                                              std::string("/a\nb")})}});
    REQUIRE(read.has_value());
    CHECK(read->readableFolders == std::vector<std::string>{"~/Desktop", "/Volumes/Work/refs"});
    CHECK(cl::ClaudeSettings::fromJson(read->toJson())->readableFolders == read->readableFolders);
    json many = json::array();
    for (int i = 0; i < 40; ++i) {
        many.push_back("/f/" + std::to_string(i));
    }
    CHECK(cl::ClaudeSettings::fromJson(json{{"readableFolders", many}})->readableFolders.size() == cl::kReadableFoldersMax);
    CHECK(cl::validFolderEntry("~"));
    CHECK(cl::validFolderEntry("~/x"));
    CHECK(cl::validFolderEntry("/x"));
    CHECK_FALSE(cl::validFolderEntry("x"));
    CHECK_FALSE(cl::validFolderEntry("~x"));
}

TEST_CASE("A saved list of readable folders that names the Desktop is loaded and saved as it was",
          "[app][claude][file-access]") {
    Tree t;
    const fs::path file = t.root / "settings.json";
    json saved = app::AppSettings{}.toJson(); // a settings file as Studio writes one, with the old default in it
    saved["claude"]["readableFolders"] = json::array({"~/Desktop", "~/Documents/AV Gen"});
    std::ofstream(file) << saved.dump(2);
    auto loaded = app::AppSettings::load(file);
    REQUIRE(loaded.has_value());
    CHECK(loaded->claude.readableFolders == std::vector<std::string>{"~/Desktop", "~/Documents/AV Gen"});
    REQUIRE(loaded->save(file).has_value());
    auto again = app::AppSettings::load(file);
    REQUIRE(again.has_value());
    CHECK(again->claude.readableFolders == std::vector<std::string>{"~/Desktop", "~/Documents/AV Gen"});
}

TEST_CASE("The orchestrator says which setting to change for a file it may not read", "[ai][file-access]") {
    const std::string role = ai::claudeRoleText();
    CHECK(role.find("in Settings > Folders and files") != std::string::npos);
    CHECK(role.find("Documents/AV Gen") != std::string::npos);
    CHECK(role.find("Add a folder...") != std::string::npos);
}

TEST_CASE("The orchestrator is told the readable folders; no folders, no paragraph", "[ai][file-access][adr3085]") {
    CHECK(ai::readableFoldersRoleText({}).empty());
    const std::string text = ai::readableFoldersRoleText({"/Users/someone/Desktop"});
    CHECK(text.find("/Users/someone/Desktop") != std::string::npos);
    CHECK(text.find("never write") != std::string::npos);
    CHECK(text.find("Glob") != std::string::npos);
}

TEST_CASE("AV Gen/Examples is left out of what the assistant reads, unless the person lists it", "[ai][access]") {
    const fs::path home = "/Users/someone";
    const fs::path examples = home / "Documents" / "AV Gen" / "Examples";
    CHECK(ai::leftOutFolders({"~/Documents/AV Gen"}, home) == std::vector<fs::path>{examples});
    CHECK(ai::leftOutFolders({}, home) == std::vector<fs::path>{examples});
    CHECK(ai::leftOutFolders({"~/Documents/AV Gen", "~/Documents/AV Gen/Examples"}, home).empty());
    CHECK(ai::leftOutFolders({"~/Documents/AV Gen/Examples/Live"}, home).empty());
    CHECK(ai::leftOutFolders({"~/Documents/AV Gen"}, {}).empty());
}

TEST_CASE("The app's own content and assets are closed to every role's Read, unless the open project is inside one",
          "[ai][file-access][adr3101]") {
    Tree t;
    const fs::path app = t.root / "outside" / "app";
    fs::create_directories(app / "tests" / "fixtures" / "helix");
    fs::create_directories(app / "assets" / "models");
    fs::create_symlink(app / "assets", t.root / "outside" / "assets-link");
    const std::vector<fs::path> content{app / "tests/fixtures", t.root / "outside" / "assets-link", app / "missing",
                                        fs::path("relative/examples"), t.root / "outside" / "odd (copy)"};
    fs::create_directories(t.root / "outside" / "odd (copy)");
    const auto denied = ai::appContentDenials(content, t.home / "Documents" / "Night");
    // Each existing folder as written and as resolved; a missing, relative or unwritable one is skipped.
    CHECK(denied == std::vector<std::string>{(app / "tests/fixtures").string(), (t.root / "outside" / "assets-link").string(),
                                             (app / "assets").string()});
    // An open project inside one leaves that one open (as written or as resolved), and only that one.
    CHECK(ai::appContentDenials(content, app / "tests" / "fixtures" / "helix") ==
          std::vector<std::string>{(t.root / "outside" / "assets-link").string(), (app / "assets").string()});
    CHECK(ai::appContentDenials(content, t.root / "outside" / "assets-link" / "models") ==
          std::vector<std::string>{(app / "tests/fixtures").string()});

    // A launch that carries them denies them to Read (and so to Glob and Grep, and to every role: the agents run in the
    // same Claude Code), even when a readable folder holds them.
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/acc";
    c.projectDir = t.home / "Documents" / "Night";
    c.projectKey = "p";
    c.relayExecutable = "/app/avgen";
    c.readableFolders = {t.root / "outside"};
    c.deniedReads = denied;
    const std::string rules = at(ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt), "--disallowedTools");
    for (const std::string& d : denied) {
        INFO(d);
        CHECK(rules.find(ai::readRule(d)) != std::string::npos);
    }
}

TEST_CASE("No agent reads a take's audio: the launch rules, the art agent's guard and the sandbox",
          "[ai][file-access][take][adr3336]") {
    CHECK(take::isTakeAudio("/p/takes/night/audio.wav"));
    CHECK(take::isTakeAudio("/p/Takes/night/AUDIO.WAV"));
    CHECK_FALSE(take::isTakeAudio("/p/takes/night/take.json"));
    CHECK_FALSE(take::isTakeAudio("/p/assets/audio.wav"));

    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/acc";
    c.projectDir = "/projects/Tide";
    c.projectKey = "p";
    c.roleText = "role";
    const auto argv = ai::claudeArguments(c, "/run/mcp.json", "11111111-1111-4111-8111-111111111111", std::nullopt);
    CHECK(at(argv, "--disallowedTools").find("Read(//**/takes/*/audio.wav)") != std::string::npos);

    Tree t;
    const fs::path audio = t.root / "takes" / "night" / "audio.wav";
    fs::create_directories(audio.parent_path());
    std::ofstream(audio) << "a voice";
    fs::create_symlink(audio, t.root / "other.wav");
    for (const fs::path& named : {audio, t.root / "other.wav"}) {
        const nlohmann::json call = {{"tool_name", "Read"}, {"tool_input", {{"file_path", named.string()}}}};
        INFO(named.string());
        CHECK_FALSE(ai::readGuardRefusal(call, t.root).empty());
    }
}
