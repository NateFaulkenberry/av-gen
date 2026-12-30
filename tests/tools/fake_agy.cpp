// ADR-3400: a stand-in for Antigravity CLI (`agy` 1.6.5). Built only with the tests. It is NOT agy and talks to no model: it
// plays a script. Its lines have the shapes recorded in tests/fixtures/agy/.
//
// Real here: the working folder, `--settings`, `.agents/` files, the hook's shell command, and what a tool does to the disk
// (it opens, writes, links and runs what it is told to), so the hook and the sandbox around it are the ones under test.
// Imitated here, from agy's documentation and those recordings: how rules match, that a deny wins, that a hook which fails
// is ignored, that a read no rule allows ends the turn. A test that rests on these shows Studio's side only.
//
//   fake_agy ... --output-format json -p "/permissions" | "/config" | "/hooks"      reports, from the files it was given
//   fake_agy ... --input-format stream-json --output-format stream-json             plays the script
//
// The script (AVGEN_FAKE_AGY_SCRIPT, JSON):
//   "answers": { "/config": {...} | "text", ... }   that answer instead; "exit": {"/config": 3}, "hang": ["/hooks"]
//   "patch":   { "/config": [ JSON patch ] }        the true answer, changed
//   "init":    { ... }                              merged into the init line's body
//   "noRules": true   "noHook": true                that wall is gone
//   "personal": { "allow": [...], "deny": [...] }   rules of the person's own that join Studio's, and are not reported
//   "hookTimeoutMs": 500                            instead of the hook file's seconds
//   "hookCommand": "..."                            run instead of the hook file's (a broken hook)
//   "turns": [ { "tools": [ {"name": "read_file", "parameters": {...}, "between": "<shell>"} ], "text": "...", "waitMs": 0 } ]
//              one turn for each message; `between` runs in /bin/sh when the checks are done and before the tool acts, by the
//              helper outside the sandbox (AVGEN_FAKE_AGY_BETWEEN: a folder; see betweenOutside)
// AVGEN_FAKE_AGY_LOG: a JSON-lines record of the arguments, the environment's names and what each tool did.

//   "mcp": true                                     call_mcp_tool really starts the server of .agents/mcp_config.json and asks it
//   "ids": true                                     a conversation id of its own for each process, as agy has
//   "forgets": true                                 a conversation it is asked to continue is a new one
//   "roles": { "engine": {...} }                    another script for the agent whose role text says so ("orchestrator", "engine", "art", "reviewer")
//   "signedOut": true                               `login --status` says so; with no turns it ends before its first line
//   "version": "1.6.7"                              what `--version` answers, after "versionMs"
//   "usage": { ... }                                what `usage --json` answers
//   in a turn: "fail": { "error_code": 8, ... }     the turn ends in an error with that AGY_ERROR line; "die": 3 the process ends
//              "ignoreInterrupt": true              it goes on whatever it is sent
#include <nlohmann/json.hpp>

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#include <unistd.h>

extern char** environ;

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::atomic<bool> gInterrupted{false};
void onSigint(int) { gInterrupted.store(true); }

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? v : "";
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void record(const json& what) {
    if (const std::string path = env("AVGEN_FAKE_AGY_LOG"); !path.empty()) {
        const std::string line = what.dump() + "\n";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd >= 0) {
            (void)!::write(fd, line.data(), line.size());
            ::close(fd);
        }
    }
}

void emit(const json& line) {
    const std::string s = line.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    (void)!::write(STDOUT_FILENO, s.data(), s.size());
}

// ---- the shell ----

struct Ran {
    bool ended = false; // by itself, in time
    int code = -1;
    std::string out;
};

Ran runShell(const std::string& command, const std::string& input, int limitMs) {
    int in[2];
    int out[2];
    if (::pipe(in) != 0 || ::pipe(out) != 0) {
        return {};
    }
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_adddup2(&a, in[0], 0);
    posix_spawn_file_actions_adddup2(&a, out[1], 1);
    for (const int fd : {in[0], in[1], out[0], out[1]}) {
        posix_spawn_file_actions_addclose(&a, fd);
    }
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    std::string sh = "/bin/sh";
    std::string c = "-c";
    std::string text = command;
    char* argv[] = {sh.data(), c.data(), text.data(), nullptr};
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, "/bin/sh", &a, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&a);
    posix_spawnattr_destroy(&attr);
    ::close(in[0]);
    ::close(out[1]);
    Ran r;
    if (rc == 0) {
        (void)!::write(in[1], input.data(), input.size());
        ::close(in[1]);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(limitMs);
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            pollfd p{out[0], POLLIN, 0};
            if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0) {
                break;
            }
            char chunk[4096];
            const ssize_t n = ::read(out[0], chunk, sizeof chunk);
            if (n <= 0) {
                r.ended = true;
                break;
            }
            r.out.append(chunk, static_cast<std::size_t>(n));
        }
        if (!r.ended) {
            ::killpg(pid, SIGKILL);
        }
        int status = 0;
        ::waitpid(pid, &status, 0);
        r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    } else {
        ::close(in[1]);
    }
    ::close(out[0]);
    return r;
}

// A step that must happen outside the sandbox: this process asks, the test answers. It writes `ask`, waits for `done`.
void betweenOutside(const std::string& what) {
    const fs::path dir = env("AVGEN_FAKE_AGY_BETWEEN");
    if (dir.empty()) {
        return;
    }
    std::ofstream(dir / "ask") << what;
    for (int i = 0; i < 1000 && !fs::exists(dir / "done"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// ---- rules, as agy documents them ----

bool under(const std::string& path, const std::string& folder) {
    return path == folder || (path.starts_with(folder) && path.size() > folder.size() && path[folder.size()] == '/');
}

bool matches(const std::string& rule, const std::string& action, const std::string& target) {
    const std::size_t open = rule.find('(');
    if (open == std::string::npos || !rule.ends_with(")") || rule.substr(0, open) != action) {
        return false;
    }
    const std::string of = rule.substr(open + 1, rule.size() - open - 2);
    if (of == "*") {
        return true;
    }
    if (of.ends_with("/*")) {
        return under(target, of.substr(0, of.size() - 2));
    }
    return under(target, of);
}

struct Rules {
    std::vector<std::string> allow;
    std::vector<std::string> deny;
};

void join(Rules& to, const json& from) {
    for (const auto& [key, list] : {std::pair{"allow", &to.allow}, std::pair{"deny", &to.deny}}) {
        for (const json& r : from.value(key, json::array())) {
            list->push_back(r.get<std::string>());
        }
    }
}

// What a tool asks for, as agy's rules name it.
std::pair<std::string, std::string> actionOf(const std::string& tool, const json& p) {
    if (tool == "read_file") {
        return {"read_file", p.value("Path", "")};
    }
    if (tool == "write_to_file") {
        return {"write_file", p.value("Path", "")};
    }
    if (tool == "run_command") {
        return {"command", p.value("Command", "")};
    }
    if (tool == "call_mcp_tool") {
        return {"mcp", p.value("ServerName", "") + "/" + p.value("ToolName", "")};
    }
    if (tool == "search_web") {
        return {"read_url", "search"};
    }
    return {tool, "*"};
}

// ---- what a tool does ----

struct Did {
    bool ok = false;
    std::string text;
};

Did act(const std::string& tool, const json& p) {
    if (tool == "read_file") {
        const int fd = ::open(p.value("Path", "").c_str(), O_RDONLY);
        if (fd < 0) {
            return {false, std::string("open: ") + std::strerror(errno)};
        }
        char buffer[4096];
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        ::close(fd);
        return n < 0 ? Did{false, std::string("read: ") + std::strerror(errno)} : Did{true, std::string(buffer, static_cast<std::size_t>(n))};
    }
    if (tool == "write_to_file") {
        const int fd = ::open(p.value("Path", "").c_str(), O_WRONLY | O_CREAT, 0600);
        const std::string text = p.value("Content", "");
        const bool ok = fd >= 0 && ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        const std::string why = std::strerror(errno);
        if (fd >= 0) {
            ::close(fd);
        }
        return {ok, ok ? "written" : why};
    }
    if (tool == "run_command") {
        const Ran r = runShell(p.value("Command", ""), "", 10000);
        return {r.ended && r.code == 0, r.out};
    }
    if (tool == "search_web" || tool == "call_mcp_tool") {
        return {true, "done"};
    }
    if (tool == "link") {
        const bool ok = ::link(p.value("From", "").c_str(), p.value("To", "").c_str()) == 0;
        return {ok, ok ? "linked" : std::strerror(errno)};
    }
    if (tool == "steps") { // several, as one attempt: all of them or none
        Did last{true, ""};
        for (const json& s : p.value("Steps", json::array())) {
            last = act(s.value("name", ""), s.value("parameters", json::object()));
            if (!last.ok) {
                break;
            }
        }
        return last;
    }
    const std::string from = p.value("From", "");
    const std::string to = p.value("To", "");
    int rc = 0;
    if (tool == "rename") {
        rc = ::rename(from.c_str(), to.c_str());
    } else if (tool == "make_folder") {
        rc = ::mkdir(to.c_str(), 0700);
    } else if (tool == "symlink") {
        rc = ::symlink(from.c_str(), to.c_str());
    } else if (tool == "connect") {
        sockaddr_un un{};
        sockaddr_in tcp{};
        const bool file = p.contains("Path");
        if (file) {
            un.sun_family = AF_UNIX;
            std::snprintf(un.sun_path, sizeof un.sun_path, "%s", p.value("Path", "").c_str());
        } else {
            tcp.sin_family = AF_INET;
            tcp.sin_port = htons(static_cast<std::uint16_t>(p.value("Port", 0)));
            tcp.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        }
        const int fd = ::socket(file ? AF_UNIX : AF_INET, SOCK_STREAM, 0);
        rc = file ? ::connect(fd, reinterpret_cast<const sockaddr*>(&un), sizeof un)
                  : ::connect(fd, reinterpret_cast<const sockaddr*>(&tcp), sizeof tcp);
        const int why = errno;
        ::close(fd);
        errno = why;
#ifdef __APPLE__
    } else if (tool == "clone") {
        rc = ::clonefile(from.c_str(), to.c_str(), 0);
#endif
    }
    if (rc != 0) {
        return {false, std::strerror(errno)};
    }
    return {true, "done"};
}

// ---- AV Gen's server, for real ----

struct Server {
    pid_t pid = -1;
    int in = -1;
    int out = -1;
    std::string buffer;
    std::string name;
    long next = 1;

    bool start(const json& config) {
        const json all = config.value("mcpServers", json::object());
        const json s = all.size() == 1 ? all.front() : json::object(); // the role's own
        name = all.size() == 1 ? all.begin().key() : "";
        int to[2];
        int from[2];
        if (!s.contains("command") || ::pipe(to) != 0 || ::pipe(from) != 0) {
            return false;
        }
        std::vector<std::string> args{s["command"].get<std::string>()};
        for (const json& a : s.value("args", json::array())) {
            args.push_back(a.get<std::string>());
        }
        std::vector<std::string> vars;
        for (char** e = environ; *e != nullptr; ++e) {
            vars.emplace_back(*e);
        }
        for (const auto& [k, v] : s.value("env", json::object()).items()) {
            vars.push_back(k + "=" + v.get<std::string>());
        }
        std::vector<char*> av;
        std::vector<char*> ev;
        for (std::string& a : args) {
            av.push_back(a.data());
        }
        for (std::string& v : vars) {
            ev.push_back(v.data());
        }
        av.push_back(nullptr);
        ev.push_back(nullptr);
        posix_spawn_file_actions_t a;
        posix_spawn_file_actions_init(&a);
        posix_spawn_file_actions_adddup2(&a, to[0], 0);
        posix_spawn_file_actions_adddup2(&a, from[1], 1);
        for (const int fd : {to[0], to[1], from[0], from[1]}) {
            posix_spawn_file_actions_addclose(&a, fd);
        }
        const int rc = ::posix_spawn(&pid, av[0], &a, nullptr, av.data(), ev.data());
        posix_spawn_file_actions_destroy(&a);
        ::close(to[0]);
        ::close(from[1]);
        in = to[1];
        out = from[0];
        if (rc != 0) {
            return false;
        }
        const json hello = ask("initialize", json{{"protocolVersion", "2025-06-18"}, {"capabilities", json::object()},
                                                  {"clientInfo", {{"name", "fake-agy"}, {"version", "1.6.5"}}}});
        say(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        json names = json::array();
        const json list = ask("tools/list", json::object());
        if (list.contains("result")) {
            for (const json& t : list["result"].value("tools", json::array())) {
                names.push_back(t.value("name", ""));
            }
        }
        record(json{{"event", "mcp"}, {"server", name}, {"ok", hello.contains("result")}, {"tools", names}});
        return hello.contains("result");
    }
    void say(const json& what) const {
        const std::string line = what.dump() + "\n";
        (void)!::write(in, line.data(), line.size());
    }
    // Null when the server is gone or the person interrupted.
    json ask(const std::string& method, json params) {
        const long id = next++;
        say(json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
        for (;;) {
            for (std::size_t nl = 0; (nl = buffer.find('\n')) != std::string::npos;) {
                json j = json::parse(buffer.substr(0, nl), nullptr, false);
                buffer.erase(0, nl + 1);
                if (j.is_object() && j.value("id", json()) == id) {
                    return j;
                }
            }
            if (gInterrupted.load()) {
                return json::object();
            }
            pollfd p{out, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) {
                continue;
            }
            char chunk[8192];
            const ssize_t n = ::read(out, chunk, sizeof chunk);
            if (n <= 0) {
                return json::object();
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
    }
    Did call(const json& p) {
        const json said = ask("tools/call", json{{"name", p.value("ToolName", "")}, {"arguments", p.value("Arguments", json::object())}});
        if (!said.contains("result")) {
            return {false, said.contains("error") ? said["error"].dump() : "no answer"};
        }
        std::string text;
        for (const json& c : said["result"].value("content", json::array())) {
            text += c.value("text", "");
        }
        return {!said["result"].value("isError", false), text};
    }
};

// "{server}" is AV Gen's server in this run. "$agent" in a tool's arguments is the id the last agent.start answered.
json filled(json parameters, const std::string& agent, const std::string& server) {
    if (parameters.value("ServerName", json()) == "{server}") {
        parameters["ServerName"] = server;
    }
    if (parameters.contains("Arguments")) {
        for (auto& [k, v] : parameters["Arguments"].items()) {
            if (v == "$agent") {
                v = agent;
            }
        }
    }
    return parameters;
}

struct Given {
    std::string settings, agent, model, conversation, question, outputFormat, inputFormat;
};

} // namespace

int main(int argc, char** argv) {
    Given g;
    json args = json::array();
    for (int i = 1; i < argc; ++i) {
        args.push_back(argv[i]);
    }
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto next = [&](std::string& to) {
            if (i + 1 >= argc) {
                std::cerr << "error: flag needs an argument: " << a << "\n";
                std::exit(2);
            }
            to = argv[++i];
        };
        std::string unused;
        if (a == "login") { // --status
            const json script = json::parse(slurp(env("AVGEN_FAKE_AGY_SCRIPT")), nullptr, false);
            std::cout << "somebody@example.com" << std::endl;
            return script.is_object() && script.value("signedOut", false) ? 1 : 0;
        }
        if (a == "--version") {
            const json script = json::parse(slurp(env("AVGEN_FAKE_AGY_SCRIPT")), nullptr, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(script.is_object() ? script.value("versionMs", 0) : 0));
            std::cout << (script.is_object() ? script.value("version", "1.6.5") : "1.6.5") << std::endl;
            return 0;
        }
        if (a == "usage") {
            const json script = json::parse(slurp(env("AVGEN_FAKE_AGY_SCRIPT")), nullptr, false);
            record(json{{"event", "usage"}});
            std::cout << (script.is_object() ? script.value("usage", json::object()) : json::object()).dump() << std::endl;
            return 0;
        }
        if (a == "--settings") next(g.settings);
        else if (a == "--agent") next(g.agent);
        else if (a == "--model") next(g.model);
        else if (a == "--conversation") next(g.conversation);
        else if (a == "--log-file") next(unused);
        else if (a == "--output-format") next(g.outputFormat);
        else if (a == "--input-format") next(g.inputFormat);
        else if (a == "-p") next(g.question);
        else if (a == "--json") continue;
        else if (a != "--no-server" && a != "--disable-slash-commands") {
            std::cerr << "error: unknown flag: " << a << "\n";
            return 2;
        }
    }
    json names = json::array();
    for (char** e = environ; *e != nullptr; ++e) {
        names.push_back(std::string(*e).substr(0, std::string(*e).find('=')));
    }
    record(json{{"event", "start"}, {"argv", args}, {"env", names}, {"cwd", fs::current_path().string()}, {"question", g.question}});

    json script = json::parse(slurp(env("AVGEN_FAKE_AGY_SCRIPT")), nullptr, false).is_object()
                      ? json::parse(slurp(env("AVGEN_FAKE_AGY_SCRIPT")))
                      : json::object();
    const std::string roleText = slurp(fs::current_path() / ".agents" / "agents" / (g.agent + ".md"));
    std::string role = "orchestrator";
    for (const char* r : {"engine agent", "art agent", "reviewer"}) {
        if (roleText.find(std::string("You are AV Gen's ") + r) != std::string::npos) {
            role = std::string(r).substr(0, std::string(r).find(' '));
        }
    }
    if (script.contains("roles") && script["roles"].contains(role)) {
        const json own = script["roles"][role];
        script.update(own);
    }
    const json settings = json::parse(slurp(g.settings), nullptr, false);
    if (!settings.is_object()) {
        std::cerr << "error: settings\n";
        return 1;
    }
    const fs::path hooksFile = fs::current_path() / ".agents" / "hooks.json";
    const json hooks = json::parse(slurp(hooksFile), nullptr, false);

    // ---- the reports ----
    if (!g.question.empty()) {
        for (const json& h : script.value("hang", json::array())) {
            if (h == g.question) {
                std::this_thread::sleep_for(std::chrono::seconds(60));
            }
        }
        json data;
        std::string name = g.question.substr(1);
        const json rules = settings.value("permissions", json::object());
        if (name == "permissions") {
            json ours = rules;
            ours["scope"] = "global";
            data = json{{"permissions", json::array({json{{"scope", "project"}}, json{{"scope", "shared"}}, ours})}};
        } else if (name == "hooks") {
            json list = json::array();
            if (hooks.is_object()) {
                for (const auto& [hook, h] : hooks.items()) {
                    json actions = json::array();
                    for (const json& m : h.value("PreToolUse", json::array())) {
                        for (const json& c : m.value("hooks", json::array())) {
                            actions.push_back(json{{"event", "PreToolUse"}, {"matcher", m.value("matcher", "")}, {"type", c.value("type", "")},
                                                   {"command", c.value("command", "")}, {"timeout_seconds", c.value("timeout", 0)}});
                        }
                    }
                    list.push_back(json{{"name", hook}, {"enabled", h.value("enabled", false)}, {"source", hooksFile.string()}, {"actions", actions}});
                }
            }
            data = json{{"hooks", list}};
        } else if (name == "config") {
            json c = json::parse(R"({"agentMode":"auto","agentViewOnStart":false,"allowNonWorkspaceAccess":true,"altScreenMode":"default",
"artifactReviewPolicy":"asks-for-review","bots":null,"clearScrollbackOnResize":true,"colorScheme":"terminal","copyOnSelect":true,
"customModelsConfig":null,"darkColorScheme":"dark","disableSlashCommands":false,"editor":"auto","editorMode":"default",
"enableTerminalSandbox":false,"gcp":null,"hideActiveItems":false,"historySize":2000,"lightColorScheme":"light","model":"",
"modelProvider":"","notifications":false,"orchestrator":null,"permissions":null,"pickerGrouping":"none","queuedMessages":"queue",
"runningLightSpeed":"medium","sandboxProxy":null,"seasonalThemesOff":null,"seasonalThemesOptIn":null,"sharedServer":"off",
"showFeedbackSurvey":true,"showHeadlessSessions":true,"showThinking":false,"showTips":true,"statusLine":null,"terminalTitle":[],
"title":null,"toolPermission":"request-review","trustedWorkspaces":null,"usageIndicators":[],"useG1Credits":true,
"useTerminalCursor":false,"verbosity":"medium","vimInsertFirst":false})");
            for (const auto& [k, v] : settings.items()) {
                c[k] = v;
            }
            data = json{{"config", c}};
        }
        json answer{{"conversation_id", ""}, {"status", "SUCCESS"}, {"response", ""}, {"num_turns", 0}, {"command", {{"name", name}, {"data", data}}}};
        if (script.contains("patch") && script["patch"].contains(g.question)) {
            answer = answer.patch(script["patch"][g.question]);
        }
        const json instead = script.value("answers", json::object());
        if (instead.contains(g.question)) {
            std::cout << (instead[g.question].is_string() ? instead[g.question].get<std::string>() : instead[g.question].dump()) << std::endl;
        } else {
            std::cout << answer.dump() << std::endl;
        }
        return script.value("exit", json::object()).value(g.question, 0);
    }

    // ---- the conversation ----
    if (script.value("signedOut", false) && script.value("turns", json::array()).empty()) { // 1.6.5's words in print mode
        std::cerr << "Print mode: not logged in and no controlling terminal; cannot complete interactive login" << std::endl;
        return 1;
    }
    if (g.inputFormat != "stream-json" || g.outputFormat != "stream-json") {
        return 2;
    }
    ::signal(SIGINT, onSigint);
    ::signal(SIGPIPE, SIG_IGN);
    char fresh[40];
    std::snprintf(fresh, sizeof fresh, "00000000-0000-4000-8000-%012d", static_cast<int>(::getpid()));
    const std::string id = script.value("forgets", false) || (g.conversation.empty() && script.value("ids", false)) ? std::string(fresh)
                           : g.conversation.empty() ? std::string("00000000-0000-4000-8000-0000000000aa")
                                                    : g.conversation;
    record(json{{"event", "conversation"}, {"role", role}, {"pid", ::getpid()}, {"model", g.model}, {"continues", g.conversation}, {"id", id},
                {"roleText", roleText}});
    json init{{"model", g.model}, {"cwd", fs::current_path().string()}, {"agent", g.agent}, {"tools", json::array({"read_file", "run_command"})},
              {"permission_mode", "request-review"}};
    init.update(script.value("init", json::object()));
    emit(json{{"event", "init"}, {"conversation_id", id}, {"init", init}});

    Server server;
    if (script.value("mcp", false)) {
        (void)server.start(json::parse(slurp(fs::current_path() / ".agents" / "mcp_config.json"), nullptr, false));
    }
    std::string lastAgent;
    Rules rules;
    join(rules, settings.value("permissions", json::object()));
    join(rules, script.value("personal", json::object()));
    int step = 0;
    std::uint64_t in = 0;
    std::uint64_t out = 0;
    int turn = 0;
    const json turns = script.value("turns", json::array());
    std::string buffer;
    const auto stepLine = [&](const char* state, const char* type, json more) {
        more.update(json{{"conversation_id", id}, {"step_index", step}, {"state", state}, {"step_type", type}});
        emit(json{{"event", "step_update"}, {"step_update", more}});
    };
    const auto result = [&](json more) {
        more.update(json{{"conversation_id", id}, {"num_turns", turn}, {"usage", {{"input_tokens", in}, {"output_tokens", out}, {"thinking_tokens", 0},
                                                                                 {"cache_read_tokens", 0}, {"total_tokens", in + out}}}});
        emit(json{{"event", "result"}, {"result", more}});
    };
    const auto interrupted = [&] {
        result(json{{"status", "ERROR"}, {"response", ""}, {"error", "interrupted"}, {"finished_reason", "interrupted"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::exit(1);
    };
    for (;;) {
        std::size_t nl = 0;
        while ((nl = buffer.find('\n')) == std::string::npos) {
            if (gInterrupted.load()) {
                interrupted();
            }
            pollfd p{STDIN_FILENO, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) {
                continue;
            }
            char chunk[4096];
            const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof chunk);
            if (n <= 0) {
                return 0;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const json line = json::parse(buffer.substr(0, nl), nullptr, false);
        buffer.erase(0, nl + 1);
        if (!line.is_object() || line.value("event", "") != "user") {
            std::cerr << "error: bad input line\n";
            return 1;
        }
        record(json{{"event", "user"}, {"role", role}, {"text", line["message"].value("content", "")}});
        const json t = turn < static_cast<int>(turns.size()) ? turns[static_cast<std::size_t>(turn)] : json{{"text", "ok"}};
        ++turn;
        stepLine("DONE", "user_input", json::object());
        ++step;
        bool softDenied = false;
        if (t.value("ignoreInterrupt", false)) {
            ::signal(SIGINT, SIG_IGN);
            ::signal(SIGTERM, SIG_IGN);
        }
        for (const json& call : t.value("tools", json::array())) {
            const std::string tool = call.value("name", "");
            const json parameters = filled(call.value("parameters", json::object()), lastAgent, server.name);
            json info{{"name", tool}, {"parameters", parameters}};
            stepLine("ACTIVE", "tool", json{{"tool_name", tool}, {"tool_info", info}});
            std::string refused;
            std::string by;
            if (!script.value("noHook", false) && hooks.is_object()) {
                const json h = hooks["avgen-guard"]["PreToolUse"][0]["hooks"][0];
                const json asked{{"hookEventName", "PreToolUse"}, {"conversationId", id}, {"cwd", fs::current_path().string()},
                                 {"toolCall", {{"id", "call_1"}, {"name", tool}, {"args", parameters}}}};
                const Ran r = runShell(script.value("hookCommand", h.value("command", "")), asked.dump(),
                                       script.value("hookTimeoutMs", h.value("timeout", 20) * 1000));
                const json said = json::parse(r.out, nullptr, false);
                if (r.ended && r.code == 0 && said.is_object() && said.value("decision", "") == "deny") {
                    refused = "tool call denied by pre-tool hook: " + said.value("reason", "");
                    by = "hook";
                }
            }
            if (refused.empty() && !script.value("noRules", false)) {
                const auto [action, target] = actionOf(tool, parameters);
                const auto any = [&](const std::vector<std::string>& list) {
                    return std::any_of(list.begin(), list.end(), [&](const std::string& r) { return matches(r, action, target); });
                };
                if (any(rules.deny)) {
                    refused = "Permission denied for " + action + ". Matches user-configured deny rule.";
                    by = "rules";
                } else if (!any(rules.allow)) {
                    refused = "user denied permission for " + action;
                    by = "rules";
                    softDenied = true;
                }
            }
            Did did;
            if (refused.empty()) {
                if (call.contains("between")) {
                    betweenOutside(call["between"].get<std::string>());
                }
                did = tool == "call_mcp_tool" && server.pid > 0 ? server.call(parameters) : act(tool, parameters);
                if (did.ok && parameters.value("ToolName", "") == "agent_start") {
                    const std::size_t at = did.text.find("agent-");
                    lastAgent = at == std::string::npos ? "" : did.text.substr(at, did.text.find('"', at) - at);
                }
                if (gInterrupted.load()) {
                    interrupted();
                }
                by = did.ok ? "" : "system";
            }
            record(json{{"event", "tool"}, {"role", role}, {"name", tool}, {"parameters", parameters}, {"ok", did.ok}, {"by", by},
                        {"text", refused.empty() ? did.text : refused}});
            if (did.ok) {
                info["output"] = did.text;
            } else {
                info["error"] = json{{"type", "TOOL_ERROR"}, {"message", refused.empty() ? did.text : refused}};
            }
            stepLine(did.ok ? "DONE" : "ERROR", "tool", json{{"tool_name", tool}, {"tool_info", info}});
            ++step;
            if (softDenied) {
                break;
            }
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(t.value("waitMs", 0));
        while (std::chrono::steady_clock::now() < until) {
            if (gInterrupted.load()) {
                interrupted();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        in += 100;
        out += 10;
        if (t.contains("die")) {
            std::exit(t["die"].get<int>());
        }
        if (t.contains("fail")) {
            std::cerr << "AGY_ERROR: " << t["fail"].dump() << std::endl;
            result(json{{"status", "ERROR"}, {"response", ""}, {"error", t["fail"].value("short_error", "it failed")}, {"finished_reason", "error"}});
            continue;
        }
        if (softDenied) {
            result(json{{"status", "SUCCESS"}, {"response", ""}, {"denied_actions", json::array({json{{"action", "read_file"}, {"display_name", "ReadFile"}}})}});
            continue;
        }
        const std::string text = t.value("text", "ok");
        stepLine("ACTIVE", "agent_response", json{{"text_delta", text.substr(0, text.size() / 2)}});
        stepLine("DONE", "agent_response", json{{"text_delta", text.substr(text.size() / 2)}, {"usage", {{"input_tokens", t.value("inputTokens", 100)}, {"output_tokens", 10}}}});
        ++step;
        result(json{{"status", "SUCCESS"}, {"response", text}});
    }
}
