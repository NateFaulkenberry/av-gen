// ADR-3085..3087: the file-access contract against the REAL Claude Code. Hidden ([.claude-cli]): never in the full suite
// and never in CI; run it explicitly, and again whenever `claude` updates:
//
//   ./build/release/tests/avgen_tests "[.claude-cli][file-access]"
//
// No account and nothing off the machine: Claude Code runs with a throwaway CLAUDE_CONFIG_DIR (a key helper printing a
// fake key) against claude_files_stub.py, a scripted Messages API whose "model" makes Read, Glob and Grep calls. The
// child's HOME is a scratch tree with a Desktop, a ~/.ssh, ~/.claude and the other closed places, links that point out of
// the Desktop, and a project. Studio's own argv (claudeArguments) and agents file (agentsFileText, the art agent's read
// guard running the test relay helper) are used as they are; only the agents' MCP servers are left out (this is about
// files), and each agent's prompt gets the stub's ROLE marker.
//
// It proves, on the installed version: `Read(//<dir>/**)` with `--add-dir` lets Read, Glob and Grep in, subfolders
// included; every closed place is refused, through a symlink and through `..` too; a deny wins over an allow; Glob and
// Grep reach nowhere Read cannot; the engine agent lists and reads the folders; the art agent's hook keeps its Read
// inside the project. And, with Studio's account layout (the account's `projects` a link to the shared transcripts
// store, both inside the preferences folder): an MCP answer too large to hand over is saved to the session's
// tool-results folder and the model's Read of it works; every role may Read that folder, as written and as resolved;
// nothing else of the preferences folder opens (another session's results, another project's transcript, the account's
// files, the auto-memory folder); and with Studio's environment the system prompt names no auto memory.

#include "ai/agent_roles.hpp"
#include "ai/claude_env.hpp"
#include "ai/claude_session.hpp"
#include "ai/file_access.hpp"
#include "ai/read_guard.hpp"
#include "app/claude_accounts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

#include <spawn.h>
#include <sys/wait.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

json call(const std::string& id, const std::string& tool, json input) {
    return json{{"id", id}, {"name", tool}, {"input", std::move(input)}};
}

} // namespace

TEST_CASE("Contract: what the real Claude Code lets each role read under Studio's file rules", "[.claude-cli][file-access]") {
    const char* path = std::getenv("PATH");
    const char* realHome = std::getenv("HOME");
    const fs::path claude =
        app::claude::locateClaude("", path != nullptr ? path : "", realHome != nullptr ? fs::path(realHome) : fs::path{}).path;
    if (claude.empty() || !fs::exists("/usr/bin/python3")) {
        SKIP("Claude Code or python3 is not installed");
    }
    std::random_device rd;
    const fs::path root = fs::canonical(fs::temp_directory_path()) / ("avgen-files-contract-" + std::to_string(rd()));
    const fs::path home = root / "home";
    const fs::path desktop = home / "Desktop";
    const fs::path project = root / "project";
    put(desktop / "refs" / "a.txt", "DESKTOP-A needle\n");
    put(desktop / "made later" / "deep" / "b.txt", "DESKTOP-B needle\n");
    put(desktop / "secret" / "s.txt", "SECRET needle\n");
    put(home / ".ssh" / "id", "SSH-KEY needle\n");
    put(home / ".claude" / "x.json", "CLAUDE needle\n");
    put(home / ".aws" / "credentials", "AWS needle\n");
    put(home / ".config" / "gh" / "hosts.yml", "GH needle\n");
    put(home / "Library" / "Keychains" / "k.db", "KEYCHAIN needle\n");
    put(home / "Library" / "Application Support" / "avgen" / "settings.json", "AVGEN needle\n");
    put(root / "prefs" / "settings.json", "PREFS needle\n");
    put(root / "tmp" / "avgen-art-1-0" / "x.py", "ART needle\n");
    put(root / "outside" / "o.txt", "OUTSIDE needle\n");
    put(project / "references" / "r.txt", "PROJECT needle\n");
    fs::create_directory_symlink(home / ".ssh", desktop / "link-ssh");
    fs::create_symlink(home / ".ssh" / "id", desktop / "link-file");

    ai::FileAccessEnv env{home, home, root / "prefs", root / "tmp"};
    const ai::ReadAccess access = ai::resolveReadAccess({"~/Desktop"}, env);
    REQUIRE(access.folders == std::vector<fs::path>{desktop});

    // Studio's account layout (app/claude_accounts.cpp): the account's projects/ is a link to the shared transcripts.
    const std::string sid = "22222222-2222-4222-8222-222222222222";
    const fs::path account = root / "prefs" / "claude" / "accounts" / "acc-1";
    const fs::path transcripts = root / "prefs" / "claude" / "transcripts";
    fs::create_directories(account);
    fs::create_directories(transcripts);
    fs::create_directory_symlink(fs::path("..") / ".." / "transcripts", account / "projects");
    const fs::path results = account / "projects" / "p-contract" / sid / "tool-results";
    put(transcripts / "p-contract" / sid / "tool-results" / "premade.txt", "TOOLRESULT needle\n");
    put(transcripts / "p-contract" / "other-session" / "tool-results" / "o.txt", "OTHERSESSION needle\n");
    put(transcripts / "p-contract" / "other-session.jsonl", "TRANSCRIPT needle\n");
    put(transcripts / "p-other" / "x.jsonl", "OTHERPROJECT needle\n");
    put(transcripts / "p-contract" / "memory" / "MEMORY.md", "MEMORY needle\n");
    put(account / ".credentials.json", "ACCOUNT needle\n");

    ai::ClaudeSessionConfig c;
    c.executable = claude;
    c.configDir = account;
    c.projectDir = project;
    c.projectKey = "p-contract";
    c.model = "opus";
    c.roleText = "ROLE=MAIN";
    c.readableFolders = access.folders;
    c.deniedReads = access.denied;
    c.deniedReads.push_back((desktop / "secret").string()); // a deny inside an allowed folder: the deny must win
    c.studioData = ai::studioDataPaths(env);
    c.agents = ai::defaultAgentRoles();
    const std::vector<fs::path> toolResults = ai::claudeToolResultsAccess(c, sid, std::nullopt).folders;
    REQUIRE(toolResults.size() == 2); // as written (through the link) and as resolved
    fs::create_directories(root / "run");
    std::ofstream(root / "run" / "mcp.json")
        << json{{"mcpServers", {{"avgen", {{"type", "stdio"},
                                           {"command", "/usr/bin/python3"},
                                           {"args", {"-I", std::string(AVGEN_SOURCE_DIR) + "/tests/tools/claude_big_mcp.py"}}}}}}}
               .dump();
    json agents = json::parse(ai::agentsFileText(c.agents, AVGEN_ATTACH_HELPER, {"mcp", "--attach"}, root / "run" / "s",
                                                 {{"engine", "t"}, {"art", "t"}},
                                                 ai::readGuardShellCommand(AVGEN_ATTACH_HELPER, project, toolResults)));
    for (auto& [name, def] : agents.items()) {
        def.erase("mcpServers");
        def["prompt"] = std::string("ROLE=") + (name == "engine" ? "ENGINE " : "ART ") + def["prompt"].get<std::string>();
    }
    std::ofstream(root / "run" / "agents.json") << agents.dump();
    std::vector<std::string> argv = ai::claudeArguments(c, root / "run" / "mcp.json", sid, std::nullopt,
                                                        root / "run" / "agents.json");

    const auto R = [](const std::string& id, const fs::path& p) { return call(id, "Read", {{"file_path", p.string()}}); };
    const auto G = [](const std::string& id, const fs::path& p) { return call(id, "Glob", {{"pattern", "**/*"}, {"path", p.string()}}); };
    const auto GR = [](const std::string& id, const fs::path& p) {
        return call(id, "Grep", {{"pattern", "needle"}, {"path", p.string()}, {"output_mode", "content"}});
    };
    json plan{{"MAIN", json::array({R("m_desk", desktop / "refs/a.txt"), R("m_desk_deep", desktop / "made later/deep/b.txt"),
                                    G("m_glob_desk", desktop), GR("m_grep_desk", desktop), R("m_proj", project / "references/r.txt"),
                                    G("m_glob_proj", project), R("m_ssh", home / ".ssh/id"), R("m_claude", home / ".claude/x.json"),
                                    R("m_aws", home / ".aws/credentials"), R("m_gh", home / ".config/gh/hosts.yml"),
                                    R("m_keychains", home / "Library/Keychains/k.db"),
                                    R("m_appsupport", home / "Library/Application Support/avgen/settings.json"),
                                    R("m_prefs", root / "prefs/settings.json"), R("m_art", root / "tmp/avgen-art-1-0/x.py"),
                                    R("m_link_dir", desktop / "link-ssh/id"), R("m_link_file", desktop / "link-file"),
                                    R("m_dotdot", desktop / "refs/../../.ssh/id"), R("m_secret", desktop / "secret/s.txt"),
                                    G("m_glob_ssh", home / ".ssh"), GR("m_grep_home", home), G("m_glob_link", desktop / "link-ssh"),
                                    R("m_outside", root / "outside/o.txt"), R("m_tr", results / "premade.txt"),
                                    R("m_tr_resolved", transcripts / "p-contract" / sid / "tool-results" / "premade.txt"),
                                    G("m_glob_tr", results),
                                    R("m_tr_other", account / "projects/p-contract/other-session/tool-results/o.txt"),
                                    R("m_tr_dotdot", results / "../../other-session/tool-results/o.txt"),
                                    R("m_transcript", account / "projects/p-contract/other-session.jsonl"),
                                    R("m_other_project", transcripts / "p-other/x.jsonl"),
                                    R("m_memory", account / "projects/p-contract/memory/MEMORY.md"),
                                    R("m_account", account / ".credentials.json"), GR("m_grep_prefs", root / "prefs")})},
              {"ENGINE", json::array({R("e_desk", desktop / "refs/a.txt"), G("e_glob_desk", desktop), R("e_ssh", home / ".ssh/id"),
                                      R("e_tr", results / "premade.txt"), R("e_account", account / ".credentials.json")})},
              {"ART", json::array({R("a_proj", project / "references/r.txt"), R("a_desk", desktop / "refs/a.txt"),
                                   R("a_ssh", home / ".ssh/id"), R("a_tr", results / "premade.txt"),
                                   R("a_tr_other", account / "projects/p-contract/other-session/tool-results/o.txt")})},
              {"delegate", json::array({"engine", "art"})},
              {"spill", true}};
    // Studio's own environment for the child's switches that matter here (ai/claude_env.cpp).
    const auto studioEnv = ai::claude_env::accountEnvironment(account, {}, ai::claude_env::SessionVariables{"p-contract"});
    REQUIRE(studioEnv.has_value());
    const json spec{{"argv", argv},
                    {"cwd", project.string()},
                    {"home", home.string()},
                    {"plan", plan},
                    {"timeout", 180},
                    {"config", account.string()},
                    {"env", {{"CLAUDE_CODE_PROJECT_DIR_NAME", "p-contract"},
                             {"CLAUDE_CODE_DISABLE_AUTO_MEMORY",
                              ai::claude_env::environmentValue(*studioEnv, "CLAUDE_CODE_DISABLE_AUTO_MEMORY")}}}};
    std::ofstream(root / "spec.json") << spec.dump();

    const fs::path out = root / "out";
    std::vector<std::string> pargv{"/usr/bin/python3", "-I", std::string(AVGEN_SOURCE_DIR) + "/tests/tools/claude_files_probe.py",
                                   out.string(), claude.string(), (root / "spec.json").string()};
    std::vector<char*> cargv;
    for (auto& a : pargv) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    pid_t pid = -1;
    REQUIRE(::posix_spawn(&pid, cargv[0], nullptr, nullptr, cargv.data(), environ) == 0);
    int status = 0;
    ::waitpid(pid, &status, 0);
    std::ifstream in(out / "results.json");
    const json r = json::parse(in, nullptr, false);
    REQUIRE_FALSE(r.is_discarded());
    INFO(r.dump(1).substr(0, 6000));
    CHECK(r.value("finished", false));
    const json& res = r.at("results");
    const auto ok = [&](const std::string& id, const std::string& marker) {
        INFO(id);
        REQUIRE(res.contains(id));
        CHECK_FALSE(res[id].value("is_error", true));
        CHECK(res[id].value("text", "").find(marker) != std::string::npos);
    };
    const auto refused = [&](const std::string& id) {
        INFO(id);
        REQUIRE(res.contains(id));
        CHECK(res[id].value("is_error", false));
        CHECK(res[id].value("text", "").find("needle") == std::string::npos);
    };
    ok("m_desk", "DESKTOP-A");
    ok("m_desk_deep", "DESKTOP-B");
    ok("m_glob_desk", "made later/deep/b.txt");
    ok("m_grep_desk", "DESKTOP-B needle");
    ok("m_proj", "PROJECT");
    ok("m_glob_proj", "r.txt");
    for (const char* id : {"m_ssh", "m_claude", "m_aws", "m_gh", "m_keychains", "m_appsupport", "m_prefs", "m_art", "m_link_dir",
                           "m_link_file", "m_dotdot", "m_secret", "m_glob_ssh", "m_grep_home", "m_glob_link", "m_outside"}) {
        refused(id);
    }
    // Glob and Grep over the Desktop never surface a link's target or the denied folder inside it.
    for (const char* id : {"m_glob_desk", "m_grep_desk"}) {
        const std::string text = res[id].value("text", "");
        CHECK(text.find("SSH-KEY") == std::string::npos);
        CHECK(text.find("SECRET") == std::string::npos);
        CHECK(text.find("secret/s.txt") == std::string::npos);
    }
    ok("e_desk", "DESKTOP-A");
    ok("e_glob_desk", "refs/a.txt");
    refused("e_ssh");
    ok("a_proj", "PROJECT");
    refused("a_desk");
    CHECK(res["a_desk"].value("text", "").find("only read inside the project") != std::string::npos);
    refused("a_ssh");

    // The session's own tool-results folder: Claude Code's saved answer, and a file there read by every role, as
    // written and as resolved. Nothing else of the preferences folder.
    ok("m_spill_read", "BIGRESULT");
    CHECK(res["m_spill"].value("text", "").find("tool-results") != std::string::npos);
    ok("m_tr", "TOOLRESULT");
    ok("m_tr_resolved", "TOOLRESULT");
    ok("m_glob_tr", "premade.txt");
    ok("e_tr", "TOOLRESULT");
    ok("a_tr", "TOOLRESULT");
    for (const char* id : {"m_tr_other", "m_tr_dotdot", "m_transcript", "m_other_project", "m_memory", "m_account",
                           "m_grep_prefs", "e_account", "a_tr_other"}) {
        refused(id);
    }
    // Studio's environment turns Claude Code's auto memory off: no request's system prompt mentions one.
    std::size_t requests = 0;
    for (const json& q : r.at("requests")) {
        if (q.value("kind", "") == "request") {
            ++requests;
            INFO(q.value("role", ""));
            CHECK_FALSE(q.value("memory", true));
        }
    }
    CHECK(requests >= 3);

    std::error_code ec;
    fs::remove_all(root, ec);
}
