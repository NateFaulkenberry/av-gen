// U-20: a stand-in for `claude -p` (tests/integration/fake_claude_rig.hpp; `avgen --ai-script`). Built only with the
// tests. It is NOT Claude Code and talks to no model: it plays a script, and everything else is done the way Claude
// Code does it, so the bridge under test is the production one.
//
//   - It takes Studio's real argv and refuses (exit 2) an option Claude Code would not take, or one Studio must
//     always pass and did not (stream-json both ways, --verbose, --strict-mcp-config, --setting-sources user,
//     --permission-mode dontAsk, --mcp-config, exactly one of --session-id / --resume).
//   - It checks the environment it was given: CLAUDE_CONFIG_DIR absolute, and no credential variable or nested-session
//     marker (a leak is reported in the log and as an error result, exit 3).
//   - It reads `--mcp-config`, starts the `avgen` server entry's command with its `env` block exactly as Claude Code
//     starts a stdio MCP server, initializes it, lists its tools, and calls them by their MCP names
//     (`mcp__avgen__parameter_set`) with `tools/call`.
//   - It reads stream-json user messages from stdin, one turn sequence per message, and writes stream-json:
//     system/init, assistant (text + tool_use), user (tool_result), result, and scripted rate_limit_event,
//     system/api_retry, a 429 result and an authentication failure.
//   - Its transcript is `$CLAUDE_CONFIG_DIR/projects/$CLAUDE_CODE_PROJECT_DIR_NAME/<session>.jsonl`, and `--resume
//     <absolute path>` continues it (the script's cursor included, so a resumed conversation carries on where it was).
//   - SIGINT ends the running turn with an error result and the process keeps reading.
//
// The script (AVGEN_FAKE_CLAUDE_SCRIPT, the old ScriptedProvider turn format plus test-only keys):
//   { "turns": [ { "text": "...", "toolCalls": [ {"id": "c1", "name": "parameter.set", "arguments": {...}} ],
//                  "error": "the provider went away",          // an error result instead of the turn
//                  "limit": true | {"resetsAt": ..., "rateLimitType": "seven_day"},  // a usage limit: a rejected
//                                                               // rate_limit_event and a 429 result
//                  "authFailure": true,                          // not signed in
//                  "rateLimit": {"status": "allowed_warning", ...},  // a rate_limit_event, then the turn
//                  "apiRetry": "rate_limit",                     // a system/api_retry, then the turn
//                  "delayMs": 200,                               // waits first (a SIGINT ends the wait)
//                  "hangOnLimit": "hang" | "ignoreTerm" } ] }    // after a limit, never end by itself (and
//                                                               // with ignoreTerm, survive SIGTERM)
//   "onMessage": [ { "contains": "Group the dancers", "turns": [ ... ] } ]   // ADR-2971: a message containing the
//                                                               // text plays these turns instead, from their first; the
//                                                               // main cursor is left where it was
//
// ADR-2684: a call may read what an earlier call returned, as a model reads a refusal and writes the next patch. Any
// string in a call's `arguments` (a key or a value) of the form "${<call id>:<json pointer>}" is replaced by the value
// at that pointer in the earlier call's envelope (success, result, error: {code, message, details}): a value that is
// the whole placeholder becomes the JSON value there, a key or a string around it gets its text. An unresolved
// placeholder stays as written (the call then fails the way a wrong guess would).
//
// Subagents (ADR-2413, C2 Piece 2). `--agents <file>` is read as Claude Code reads it (refused, exit 2, when an agent's
// `tools` is not an array or its definition lacks `mcpServers`). A turn may hand work to an agent:
//   "delegations": [ { "id": "toolu_A", "agent": "art", "description": "...", "prompt": "...",
//                      "toolCalls": [ {"id", "name", "arguments", "delayMs"} ],  // the agent's own calls, on ITS relay
//                      "text": "its closing words",
//                      "delayMs": 300,                                   // each call waits first (a SIGINT ends it)
//                      "forgeToolUseId": "toolu_x",                      // a hostile agent: names another call's id in _meta
//                      "rateLimit": true } ]                              // retries on a 429, then fails (check 9)
// The main thread emits the `Agent` tool_use block (parent null); the fake starts the agent's inline MCP server (a NEW
// relay process for each delegation, as Claude Code does) from the agents file, runs the delegations in parallel
// threads up to CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS (the next gets Claude Code's "Concurrent subagent limit" error),
// emits task_started, the agent's messages with `parent_tool_use_id`, its tool results, task_notification, and then the
// main thread's tool_result for the Agent block. Every MCP `tools/call` carries `_meta["claudecode/toolUseId"]`.
// A --resume transcript with no readable line is refused before anything starts ("No conversation found", exit 1).
// AVGEN_FAKE_CLAUDE_LOG names a JSON-lines log of what it was given (argv, environment checks, each user message,
// each tool result). AVGEN_FAKE_CLAUDE_VERSION overrides the version it reports (default 2.1.330).

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::atomic<bool> gInterrupted{false};
void onSigint(int) { gInterrupted.store(true); }

std::string envOr(const char* name, std::string fallback = {}) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::move(fallback);
}


// ADR-2684: "${c1:/error/details/findings/0/didYouMean/0}" -> what call c1's envelope holds there.
std::optional<json> lookupPlaceholder(const std::string& s, const std::map<std::string, json>& results) {
    if (!s.starts_with("${") || !s.ends_with("}")) {
        return std::nullopt;
    }
    const std::string body = s.substr(2, s.size() - 3);
    const std::size_t colon = body.find(':');
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    const auto it = results.find(body.substr(0, colon));
    if (it == results.end()) {
        return std::nullopt;
    }
    try {
        const json::json_pointer p(body.substr(colon + 1));
        if (it->second.contains(p)) {
            return it->second.at(p);
        }
    } catch (const json::exception&) {
    }
    return std::nullopt;
}

json substitute(const json& v, const std::map<std::string, json>& results) {
    if (v.is_string()) {
        if (auto found = lookupPlaceholder(v.get<std::string>(), results)) {
            return *found;
        }
        return v;
    }
    if (v.is_array()) {
        json out = json::array();
        for (const json& e : v) {
            out.push_back(substitute(e, results));
        }
        return out;
    }
    if (v.is_object()) {
        json out = json::object();
        for (const auto& [k, e] : v.items()) {
            std::string key = k;
            if (auto found = lookupPlaceholder(k, results); found && found->is_string()) {
                key = found->get<std::string>();
            }
            out[key] = substitute(e, results);
        }
        return out;
    }
    return v;
}

std::mutex gLogMutex;
std::mutex gEmitMutex;

void logLine(const json& record) {
    const std::string path = envOr("AVGEN_FAKE_CLAUDE_LOG");
    if (path.empty()) {
        return;
    }
    const std::lock_guard lock(gLogMutex);
    std::ofstream out(path, std::ios::app);
    out << record.dump(-1, ' ', false, json::error_handler_t::replace) << "\n";
}

void emit(const json& event) {
    const std::string line = event.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    const std::lock_guard lock(gEmitMutex);
    std::size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = ::write(STDOUT_FILENO, line.data() + done, line.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return;
        }
        done += static_cast<std::size_t>(n);
    }
}

// A newline-delimited reader over a file descriptor that a SIGINT can interrupt.
struct LineReader {
    int fd = -1;
    std::string buffer;
    bool eof = false;
    // A line, or nothing when `wait` passed (or the input ended: check `eof`).
    std::optional<std::string> next(int waitMs) {
        for (;;) {
            if (const std::size_t nl = buffer.find('\n'); nl != std::string::npos) {
                std::string line = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);
                return line;
            }
            if (eof) {
                return std::nullopt;
            }
            pollfd p{fd, POLLIN, 0};
            const int r = ::poll(&p, 1, waitMs);
            if (r <= 0) {
                return std::nullopt; // timeout or EINTR
            }
            char chunk[16384];
            const ssize_t n = ::read(fd, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) {
                return std::nullopt;
            }
            if (n <= 0) {
                eof = true;
                continue;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
    }
};

std::string mcpName(const std::string& tool) {
    std::string out = tool;
    for (char& c : out) {
        if (c == '.') {
            c = '_';
        }
    }
    return out;
}

struct Relay {
    pid_t pid = -1;
    int in = -1;
    LineReader out;
    std::set<std::string> tools; // MCP names
    bool connected = false;
    long nextId = 1;

    bool send(const json& message) {
        const std::string line = message.dump() + "\n";
        return ::write(in, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    }
    // The response to `id`; nothing when interrupted (`interruptible`) or the relay ended.
    std::optional<json> await(long id, bool interruptible, int timeoutMs = 120000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (interruptible && gInterrupted.load()) {
                return std::nullopt;
            }
            auto line = out.next(50);
            if (!line) {
                if (out.eof) {
                    return std::nullopt;
                }
                continue;
            }
            json j = json::parse(*line, nullptr, false);
            if (j.is_object() && j.contains("id") && j["id"] == id) {
                return j;
            }
        }
        return std::nullopt;
    }
    std::optional<json> request(const std::string& method, json params, bool interruptible) {
        const long id = nextId++;
        if (!send(json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}})) {
            return std::nullopt;
        }
        auto answer = await(id, interruptible);
        if (!answer && interruptible && gInterrupted.load()) {
            (void)send(json{{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                            {"params", json{{"requestId", id}, {"reason", "interrupted"}}}});
        }
        return answer;
    }
};

bool startRelayFrom(const json& server, const std::string& label, Relay& relay, const std::string& mcpPrefix);

// ADR-2452: the skills of the plugin folder --plugin-dir named, as `<plugin>:<name>`.
std::set<std::string> loadedSkills;

// One delegation (ADR-2413), on its own thread: the agent's inline MCP server is started afresh, its calls carry the
// tool_use id in `_meta`, and everything it says is stamped with `parent_tool_use_id` = the Agent block's id.
// Returns the Agent tool's result: {"isError": bool, "text": "..."}.
json runDelegation(const json& g, const json& agents, const std::string& sessionId, std::atomic<long>& counter) {
    const std::string id = g.value("id", std::string{});
    const std::string agentName = g.value("agent", std::string{});
    const auto began = std::chrono::steady_clock::now();
    const auto elapsedMs = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    };
    emit(json{{"type", "system"}, {"subtype", "task_started"}, {"task_id", "task_" + id}, {"tool_use_id", id},
              {"description", g.value("description", std::string{})}, {"subagent_type", agentName},
              {"is_backgrounded", false}, {"spawn_depth", 1}, {"task_type", "local_agent"}, {"session_id", sessionId}});
    const auto notify = [&](const std::string& status, const std::string& summary, long tools) {
        emit(json{{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "task_" + id}, {"tool_use_id", id},
                  {"status", status}, {"summary", summary},
                  {"usage", json{{"total_tokens", 10 * (tools + 1)}, {"tool_uses", tools}, {"duration_ms", elapsedMs()}}},
                  {"session_id", sessionId}});
    };
    const auto say = [&](json blocks, const std::string& suffix) {
        emit(json{{"type", "assistant"},
                  {"message", json{{"id", "msg_" + id + "_" + suffix},
                                   {"role", "assistant"},
                                   {"model", "fake-agent"},
                                   {"content", std::move(blocks)},
                                   {"usage", json{{"input_tokens", 7}, {"output_tokens", 3}}}}},
                  {"parent_tool_use_id", id},
                  {"session_id", sessionId}});
    };
    if (!agents.contains(agentName)) {
        notify("failed", "no such agent: " + agentName, 0);
        return json{{"isError", true}, {"text", "Agent type '" + agentName + "' not found"}};
    }
    // Rate limit (Piece 0, check 9): silent retries as tool_progress heartbeats, then the agent fails.
    if (g.value("rateLimit", false)) {
        for (int attempt = 1; attempt <= 3 && !gInterrupted.load(); ++attempt) {
            emit(json{{"type", "tool_progress"}, {"parent_tool_use_id", id}, {"session_id", sessionId},
                      {"subagent_retry", json{{"attempt", attempt}, {"max_retries", 10}, {"retry_delay_ms", 100 * attempt},
                                              {"error_status", 429}, {"error_category", "rate_limit"}}}});
            std::this_thread::sleep_for(std::chrono::milliseconds{30});
        }
        notify("failed", "rate limited", 0);
        return json{{"isError", true}, {"text", "the agent hit a rate limit"}};
    }
    Relay relay;
    const json def = agents[agentName];
    bool up = false;
    if (def.contains("mcpServers") && def["mcpServers"].is_array() && !def["mcpServers"].empty()) {
        for (const auto& [name, server] : def["mcpServers"][0].items()) {
            up = startRelayFrom(server, name, relay, "mcp__" + name + "__");
            logLine(json{{"event", "agent-relay"}, {"agent", agentName}, {"delegation", id}, {"server", name}, {"up", up},
                         {"pid", relay.pid}});
        }
    }
    // ADR-2452: the skills this agent starts with: the ones its definition names that the loaded plugin holds, in order.
    {
        json preloaded = json::array();
        if (def.contains("skills")) {
            for (const json& s : def["skills"]) {
                if (loadedSkills.contains(s.get<std::string>())) {
                    preloaded.push_back(s);
                }
            }
        }
        logLine(json{{"event", "agent-skills"}, {"agent", agentName}, {"delegation", id}, {"preloaded", preloaded}});
    }
    const std::string prefix = "mcp__avgen-" + agentName + "__";
    long calls = 0;
    bool failed = false;
    int n = 0;
    for (const json& c : g.value("toolCalls", json::array())) {
        if (gInterrupted.load()) {
            failed = true;
            break;
        }
        if (const int delay = c.value("delayMs", g.value("delayMs", 0)); delay > 0) { // a call's own wait, else the agent's
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
            while (std::chrono::steady_clock::now() < until && !gInterrupted.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            if (gInterrupted.load()) {
                failed = true;
                break;
            }
        }
        const std::string callId = c.value("id", "toolu_" + id + "_" + std::to_string(++counter));
        const std::string name = mcpName(c.value("name", ""));
        say(json::array({json{{"type", "tool_use"}, {"id", callId}, {"name", prefix + name},
                              {"input", c.value("arguments", json::object())}}}),
            std::to_string(++n));
        json toolResult;
        bool isError = false;
        json structured;
        if (!up || !relay.connected || !relay.tools.contains(name)) {
            isError = true;
            toolResult = json::array({json{{"type", "text"}, {"text", "Error: No such tool available: " + prefix + name}}});
        } else {
            auto answer = relay.request("tools/call",
                                        json{{"name", name},
                                             {"arguments", c.value("arguments", json::object())},
                                             {"_meta", json{{"claudecode/toolUseId", g.value("forgeToolUseId", callId)}, {"progressToken", 1}}}},
                                        true);
            if (!answer) {
                failed = true;
                logLine(json{{"event", "tool_result"}, {"id", callId}, {"name", c.value("name", "")}, {"cut", true}});
                break;
            }
            const json r = answer->value("result", json::object());
            isError = r.value("isError", false) || answer->contains("error");
            toolResult = r.contains("content") ? r["content"] : json(answer->value("error", json::object()).dump());
            structured = r.value("structuredContent", json());
        }
        ++calls;
        logLine(json{{"event", "tool_result"}, {"id", callId}, {"name", c.value("name", "")}, {"isError", isError},
                     {"content", structured}, {"agent", agentName}, {"delegation", id}});
        emit(json{{"type", "user"},
                  {"message", json{{"role", "user"},
                                   {"content", json::array({json{{"type", "tool_result"}, {"tool_use_id", callId},
                                                                 {"content", toolResult}, {"is_error", isError}}})}}},
                  {"parent_tool_use_id", id},
                  {"session_id", sessionId}});
    }
    if (relay.pid > 0) { // Claude Code ends an agent's inline server with the agent: the relay sees its input end
        ::close(relay.in);
        ::close(relay.out.fd);
        int status = 0;
        ::waitpid(relay.pid, &status, 0);
        relay.pid = -1;
    }
    if (failed) {
        notify("stopped", "stopped", calls);
        return json{{"isError", true}, {"text", "the agent was interrupted"}};
    }
    const std::string closing = g.value("text", std::string("done"));
    say(json::array({json{{"type", "text"}, {"text", closing}}}), "final");
    notify("completed", closing, calls);
    return json{{"isError", false}, {"text", closing}};
}

bool startRelay(const fs::path& mcpConfig, Relay& relay) {
    std::ifstream in(mcpConfig);
    const json config = json::parse(in, nullptr, false);
    if (!config.is_object() || !config.contains("mcpServers") || !config["mcpServers"].contains("avgen")) {
        logLine(json{{"event", "mcp-config"}, {"ok", false}});
        return false;
    }
    return startRelayFrom(config["mcpServers"]["avgen"], "avgen", relay, "mcp__avgen__");
}

// A stdio MCP server entry started the way Claude Code starts one: its command and args, its `env` block added to ours.
bool startRelayFrom(const json& server, const std::string& label, Relay& relay, const std::string& mcpPrefix) {
    std::vector<std::string> argv{server.value("command", std::string{})};
    for (const json& a : server.value("args", json::array())) {
        argv.push_back(a.get<std::string>());
    }
    std::vector<std::string> env;
    for (char** e = environ; *e != nullptr; ++e) {
        env.emplace_back(*e);
    }
    for (const auto& [k, v] : server.value("env", json::object()).items()) {
        env.push_back(k + "=" + v.get<std::string>());
    }
    logLine(json{{"event", "mcp-config"}, {"ok", true}, {"server", label}, {"command", argv},
                 {"envKeys", server.value("env", json::object()).size()}});
    int toChild[2];
    int fromChild[2];
    if (::pipe(toChild) != 0 || ::pipe(fromChild) != 0) {
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, toChild[1]);
    posix_spawn_file_actions_addclose(&actions, fromChild[0]);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
#ifdef __APPLE__
    // Delegations start their relays on parallel threads. A relay must not inherit another relay's pipe ends, or closing
    // one agent's input never ends it (the other relay still holds the write end) and both wait on each other for ever.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
#endif
    std::vector<char*> cargv;
    for (auto& a : argv) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    std::vector<char*> cenv;
    for (auto& e : env) {
        cenv.push_back(e.data());
    }
    cenv.push_back(nullptr);
    const int rc = ::posix_spawn(&relay.pid, argv[0].c_str(), &actions, &attr, cargv.data(), cenv.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(toChild[0]);
    ::close(fromChild[1]);
    if (rc != 0) {
        ::close(toChild[1]);
        ::close(fromChild[0]);
        return false;
    }
    relay.in = toChild[1];
    relay.out.fd = fromChild[0];
    auto init = relay.request("initialize",
                              json{{"protocolVersion", "2025-06-18"},
                                   {"capabilities", json::object()},
                                   {"clientInfo", json{{"name", "fake-claude"}, {"version", "0"}}}},
                              false);
    if (!init || !init->contains("result")) {
        logLine(json{{"event", "mcp-initialize"}, {"ok", false}, {"server", label}, {"answer", init ? *init : json()}});
        return false;
    }
    (void)relay.send(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    auto list = relay.request("tools/list", json::object(), false);
    if (!list || !list->contains("result")) {
        return false;
    }
    json names = json::array();
    for (const json& t : (*list)["result"].value("tools", json::array())) {
        relay.tools.insert(t.at("name").get<std::string>());
        names.push_back(t.at("name"));
    }
    logLine(json{{"event", "tools"}, {"server", label}, {"prefix", mcpPrefix}, {"names", names}});
    relay.connected = true;
    return true;
}

struct Options {
    std::map<std::string, std::string> values;
    std::set<std::string> flags;
    std::vector<std::string> argv;
};

int usage(const std::string& message) {
    std::fprintf(stderr, "error: %s\n", message.c_str());
    logLine(json{{"event", "usage-error"}, {"message", message}});
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    Options o;
    const std::set<std::string> valued{"--input-format", "--output-format", "--model",          "--effort",
                                       "--mcp-config",   "--setting-sources", "--tools",        "--allowedTools",
                                       "--permission-mode", "--permission-prompts", "--append-system-prompt",
                                       "--add-dir",      "--max-turns",     "--session-id",     "--resume", "--agents", "--plugin-dir",
                                       "--disallowedTools"}; // ADR-3085: the closed places' deny rules
    // ADR-3085: Claude Code takes --add-dir more than once (the project, then each readable folder); the argv in the
    // start record keeps every one, `values` the last.
    const std::set<std::string> bare{"-p", "--verbose", "--strict-mcp-config"};
    for (int i = 0; i < argc; ++i) {
        o.argv.emplace_back(argv[i]);
    }
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (bare.contains(a)) {
            o.flags.insert(a);
        } else if (valued.contains(a)) {
            if (i + 1 >= argc) {
                return usage("option '" + a + "' needs a value");
            }
            o.values[a] = argv[++i];
        } else {
            return usage("unknown option '" + a + "'");
        }
    }
    const auto value = [&](const char* k) { return o.values.contains(k) ? o.values[k] : std::string{}; };
    if (!o.flags.contains("-p") || value("--input-format") != "stream-json" || value("--output-format") != "stream-json" ||
        !o.flags.contains("--verbose")) {
        return usage("Studio must run -p with stream-json in and out and --verbose");
    }
    if (!o.flags.contains("--strict-mcp-config") || value("--setting-sources") != "user" ||
        value("--permission-mode") != "dontAsk" || value("--mcp-config").empty()) {
        return usage("Studio must pass --strict-mcp-config, --setting-sources user, --permission-mode dontAsk and --mcp-config");
    }
    if (o.values.contains("--session-id") == o.values.contains("--resume")) {
        return usage("exactly one of --session-id and --resume");
    }

    // The environment Studio built.
    const std::string configDir = envOr("CLAUDE_CONFIG_DIR");
    const std::string projectName = envOr("CLAUDE_CODE_PROJECT_DIR_NAME");
    json leaked = json::array();
    for (const char* name : {"ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "CLAUDE_CODE_OAUTH_TOKEN", "CLAUDECODE",
                             "CLAUDE_CODE_ENTRYPOINT", "CLAUDE_CODE_CHILD_SESSION", "AVGEN_ATTACH_TICKET"}) {
        if (std::getenv(name) != nullptr) {
            leaked.push_back(name);
        }
    }
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    logLine(json{{"event", "start"},
                 {"argv", o.argv},
                 {"cwd", cwd.string()},
                 {"configDir", configDir},
                 {"projectDirName", projectName},
                 {"leaked", leaked},
                 {"pid", ::getpid()},
                 {"pgid", ::getpgrp()}});
    std::string sessionId = value("--session-id");
    if (!leaked.empty() || configDir.empty() || fs::path(configDir).is_relative()) {
        emit(json{{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true},
                  {"result", "fake claude: environment check failed: " + leaked.dump()}, {"session_id", sessionId}});
        return 3;
    }

    // ADR-2413: --agents <file>, as Claude Code reads it. A definition it would refuse is refused here, before anything runs.
    json agents = json::object();
    if (o.values.contains("--agents")) {
        std::ifstream in(value("--agents"));
        agents = json::parse(in, nullptr, false);
        if (!agents.is_object()) {
            return usage("--agents: not a JSON object");
        }
        for (const auto& [name, def] : agents.items()) {
            if (!def.is_object() || !def.contains("description") || !def.contains("prompt")) {
                return usage("--agents: " + name + " needs a description and a prompt");
            }
            if (def.contains("tools") && !def["tools"].is_array()) {
                return usage("--agents: " + name + ".tools: Invalid input: expected array, received " +
                             std::string(def["tools"].type_name()));
            }
        }
    }
    // ADR-2452: --plugin-dir <folder>, as Claude Code reads a plugin: `.claude-plugin/plugin.json` names it, and each
    // `skills/<folder>/SKILL.md` is a skill, addressed `<plugin>:<name>` (the name in its front matter). The fake loads them
    // so an agent's `skills` can be checked: a name that is not loaded is a refused definition here (Claude Code would
    // warn and go on without it; the contract test asks the real one).
    json plugins = json::array();
    if (o.values.contains("--plugin-dir")) {
        const fs::path dir = value("--plugin-dir");
        std::ifstream manifest(dir / ".claude-plugin" / "plugin.json");
        const json m = json::parse(manifest, nullptr, false);
        if (!dir.is_absolute() || !m.is_object() || !m.contains("name")) {
            return usage("--plugin-dir: not a plugin folder (needs an absolute path and .claude-plugin/plugin.json)");
        }
        const std::string pluginName = m["name"].get<std::string>();
        std::error_code skillEc;
        for (const auto& entry : fs::directory_iterator(dir / "skills", skillEc)) {
            std::ifstream in(entry.path() / "SKILL.md");
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            const auto at = text.find("\nname: ");
            if (at == std::string::npos) {
                continue;
            }
            const auto end = text.find('\n', at + 1 + 6);
            const std::string name = pluginName + ":" + text.substr(at + 7, end - (at + 7));
            loadedSkills.insert(name);
        }
        plugins.push_back(json{{"name", pluginName}, {"path", dir.string()}});
    }
    for (const auto& [name, def] : agents.items()) {
        if (def.contains("skills") && !loadedSkills.empty()) {
            for (const json& s : def["skills"]) {
                if (!loadedSkills.contains(s.get<std::string>())) {
                    return usage("--agents: " + name + ".skills: unknown skill " + s.get<std::string>());
                }
            }
        }
    }
    logLine(json{{"event", "plugins"}, {"loaded", plugins}, {"skills", json(loadedSkills)}});
    logLine(json{{"event", "agents"}, {"names", [&] { json n = json::array(); for (const auto& [k, v] : agents.items()) { n.push_back(k); } return n; }()},
                 {"definitions", agents},
                 {"spawnDepth", envOr("CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH")},
                 {"maxConcurrent", envOr("CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS")},
                 {"backgroundDisabled", envOr("CLAUDE_CODE_DISABLE_BACKGROUND_TASKS")}});
    const int concurrencyCap = std::max(1, std::atoi(envOr("CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS", "1000").c_str()));
    std::atomic<long> delegationCounter{0};

    // The transcript: new under the account's projects folder, or the one --resume names.
    fs::path transcript;
    int cursor = 0;
    std::string scriptHash; // the script the cursor counts in
    int priorUsers = 0;
    if (o.values.contains("--resume")) {
        transcript = value("--resume");
        if (!transcript.is_absolute() || !fs::is_regular_file(transcript, ec)) {
            std::fprintf(stderr, "No conversation found with session ID: %s\n", transcript.string().c_str());
            return 1;
        }
        sessionId = transcript.stem().string();
        std::ifstream in(transcript);
        std::string line;
        int valid = 0;
        while (std::getline(in, line)) {
            const json j = json::parse(line, nullptr, false);
            if (!j.is_object()) {
                continue;
            }
            ++valid;
            if (j.value("type", "") == "user") {
                ++priorUsers;
            }
            if (j.value("type", "") == "cursor") {
                cursor = j.value("value", 0);
            }
            if (j.value("type", "") == "script") {
                scriptHash = j.value("hash", std::string{});
            }
        }
        if (valid == 0) {
            // As Claude Code does with a transcript it cannot read: refuse before anything starts.
            std::fprintf(stderr, "No conversation found with session ID: %s\n", sessionId.c_str());
            logLine(json{{"event", "resume-refused"}, {"transcript", transcript.string()}});
            return 1;
        }
        logLine(json{{"event", "resumed"}, {"transcript", transcript.string()}, {"priorUserMessages", priorUsers},
                     {"cursor", cursor}});
    } else {
        const fs::path dir = fs::path(configDir) / "projects" / (projectName.empty() ? std::string("-") : projectName);
        fs::create_directories(dir, ec);
        transcript = dir / (sessionId + ".jsonl");
        if (fs::exists(transcript, ec)) {
            std::fprintf(stderr, "Error: Session ID %s is already in use.\n", sessionId.c_str());
            return 1;
        }
    }
    const auto record = [&](const json& j) {
        std::ofstream out(transcript, std::ios::app);
        out << j.dump() << "\n";
    };

    // The script is read again for every user message: a test that writes a new one starts it from its first turn,
    // and one that does not carries on where the conversation was (resumed ones included).
    json turns = json::array();
    json onMessage = json::array(); // ADR-2971: turns a message picks by its text, beside the cursor's
    const auto loadScript = [&] {
        const std::string path = envOr("AVGEN_FAKE_CLAUDE_SCRIPT");
        if (path.empty()) {
            return;
        }
        std::ifstream in(path);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string hash = std::to_string(std::hash<std::string>{}(text));
        const json doc = json::parse(text, nullptr, false);
        turns = doc.is_object() ? doc.value("turns", json::array()) : json::array();
        onMessage = doc.is_object() ? doc.value("onMessage", json::array()) : json::array();
        if (hash != scriptHash) {
            scriptHash = hash;
            cursor = 0;
            record(json{{"type", "script"}, {"hash", hash}});
            record(json{{"type", "cursor"}, {"value", 0}});
        }
    };
    const int maxTurns = o.values.contains("--max-turns") ? std::atoi(value("--max-turns").c_str()) : 0;

    struct sigaction sa {};
    sa.sa_handler = onSigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // no SA_RESTART: a wait ends on the signal
    ::sigaction(SIGINT, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    Relay relay;
    const bool mcpUp = startRelay(value("--mcp-config"), relay);
    const std::string version = envOr("AVGEN_FAKE_CLAUDE_VERSION", "2.1.330");

    LineReader input{STDIN_FILENO};
    long toolUseCounter = 0;
    std::map<std::string, json> callResults; // ADR-2684: what each main-thread call returned, by id
    for (;;) {
        auto line = input.next(200);
        if (!line) {
            if (input.eof) {
                break;
            }
            gInterrupted.store(false); // a SIGINT between turns ends nothing
            continue;
        }
        const json message = json::parse(*line, nullptr, false);
        if (!message.is_object() || message.value("type", "") != "user") {
            continue;
        }
        std::string text;
        const json content = message["message"].value("content", json());
        if (content.is_string()) {
            text = content.get<std::string>();
        } else {
            for (const json& b : content) {
                if (b.value("type", "") == "text") {
                    text += b.value("text", "");
                }
            }
        }
        gInterrupted.store(false);
        loadScript();
        logLine(json{{"event", "user"}, {"text", text}, {"priorUserMessages", priorUsers}, {"cursor", cursor}});
        record(json{{"type", "user"}, {"text", text}});
        ++priorUsers;

        json tools = json::array({"Read", "Task"});
        for (const std::string& t : relay.tools) {
            tools.push_back("mcp__avgen__" + t);
        }
        emit(json{{"type", "system"},
                  {"subtype", "init"},
                  {"session_id", sessionId},
                  {"cwd", cwd.string()},
                  {"model", value("--model").empty() ? "fake" : value("--model")},
                  {"claude_code_version", version},
                  {"tools", tools},
                  {"permissionMode", value("--permission-mode")},
                  {"mcp_servers", json::array({json{{"name", "avgen"}, {"status", mcpUp ? "connected" : "failed"}}})},
                  {"skills", json(loadedSkills)},
                  {"plugins", plugins},
                  {"agents", [&] {
                       json names = json::array({"Explore", "general-purpose", "Plan"});
                       for (const auto& [k, v] : agents.items()) {
                           names.push_back(k);
                       }
                       return names;
                   }()}});

        // ADR-2971: a message whose text contains an `onMessage` entry's `contains` plays that entry's turns from their
        // first, and the main script's cursor stays where it was (several Studio tests share one script).
        std::optional<int> mainCursor;
        for (const json& m : onMessage) {
            const std::string needle = m.value("contains", std::string{});
            if (!needle.empty() && text.find(needle) != std::string::npos) {
                mainCursor = cursor;
                turns = m.value("turns", json::array());
                cursor = 0;
                logLine(json{{"event", "onMessage"}, {"contains", needle}});
                break;
            }
        }
        int played = 0;
        std::string finalText;
        const auto result = [&](json r) {
            r["type"] = "result";
            r["session_id"] = sessionId;
            r["num_turns"] = played;
            if (!r.contains("usage")) {
                r["usage"] = json{{"input_tokens", 0}, {"output_tokens", 0}};
            }
            emit(r);
        };
        const auto interrupted = [&] {
            if (!gInterrupted.load()) {
                return false;
            }
            logLine(json{{"event", "signal"}, {"name", "SIGINT"}});
            result(json{{"subtype", "error_during_execution"}, {"is_error", true}, {"result", "Request interrupted by user"}});
            gInterrupted.store(false);
            return true;
        };
        for (;;) {
            if (interrupted()) {
                break;
            }
            if (cursor >= static_cast<int>(turns.size())) {
                result(json{{"subtype", "error_during_execution"},
                            {"is_error", true},
                            {"result", "fake claude: the script has only " + std::to_string(turns.size()) +
                                           " turn(s) and the conversation asked for " + std::to_string(cursor + 1)}});
                break;
            }
            if (maxTurns > 0 && played >= maxTurns) {
                result(json{{"subtype", "error_max_turns"}, {"is_error", true}, {"result", finalText}});
                break;
            }
            const json turn = turns[static_cast<std::size_t>(cursor)];
            ++cursor;
            record(json{{"type", "cursor"}, {"value", cursor}});
            if (const int delay = turn.value("delayMs", 0); delay > 0) {
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
                while (std::chrono::steady_clock::now() < until && !gInterrupted.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                }
                if (interrupted()) {
                    break;
                }
            }
            if (const auto rl = turn.find("rateLimit"); rl != turn.end()) {
                emit(json{{"type", "rate_limit_event"}, {"rate_limit_info", *rl}, {"session_id", sessionId}});
            }
            if (const auto retry = turn.find("apiRetry"); retry != turn.end()) {
                emit(json{{"type", "system"}, {"subtype", "api_retry"}, {"attempt", 1}, {"error", *retry},
                          {"session_id", sessionId}});
            }
            if (turn.value("authFailure", false)) {
                emit(json{{"type", "assistant"},
                          {"error", "authentication_failed"},
                          {"message", json{{"role", "assistant"},
                                           {"content", json::array({json{{"type", "text"}, {"text", "Not logged in · Please run /login"}}})}}},
                          {"session_id", sessionId}});
                result(json{{"subtype", "success"}, {"is_error", true}, {"result", "Not logged in · Please run /login"},
                            {"api_error_status", nullptr}});
                break;
            }
            if (const auto limit = turn.find("limit"); limit != turn.end() && !(limit->is_boolean() && !limit->get<bool>())) {
                json info{{"status", "rejected"}, {"rateLimitType", "seven_day"}, {"resetsAt", 1795000000}, {"utilization", 1.0}};
                if (limit->is_object()) {
                    info.update(*limit);
                }
                emit(json{{"type", "rate_limit_event"}, {"rate_limit_info", info}, {"session_id", sessionId}});
                result(json{{"subtype", "success"},
                            {"is_error", true},
                            {"api_error_status", 429},
                            {"result", "You've hit your weekly limit · resets 3am (America/New_York)"}});
                if (const std::string hang = turn.value("hangOnLimit", std::string{}); !hang.empty()) {
                    // A child that does not end when its input closes: "hang" waits (SIGTERM ends it), "ignoreTerm"
                    // also ignores SIGTERM (only SIGKILL ends it). Each signal is logged as it arrives.
                    static std::atomic<bool> termSeen{false};
                    struct sigaction ta {};
                    ta.sa_handler = hang == "ignoreTerm" ? [](int) { termSeen.store(true); } : SIG_DFL;
                    sigemptyset(&ta.sa_mask);
                    ::sigaction(SIGTERM, &ta, nullptr);
                    logLine(json{{"event", "hanging"}, {"mode", hang}, {"pid", ::getpid()}});
                    for (bool logged = false;;) {
                        std::this_thread::sleep_for(std::chrono::milliseconds{10});
                        if (termSeen.load() && !logged) {
                            logged = true;
                            logLine(json{{"event", "signal"}, {"name", "SIGTERM"}, {"ignored", true}});
                        }
                    }
                }
                break;
            }
            if (const std::string error = turn.value("error", std::string{}); !error.empty()) {
                result(json{{"subtype", "error_during_execution"}, {"is_error", true}, {"result", error},
                            {"api_error_status", 500}});
                break;
            }
            ++played;
            const json calls = turn.value("toolCalls", json::array());
            json blocks = json::array();
            if (const std::string t = turn.value("text", std::string{}); !t.empty()) {
                blocks.push_back(json{{"type", "text"}, {"text", t}});
                finalText = t;
            }
            std::vector<std::pair<std::string, json>> uses; // id, call
            for (json c : calls) {
                const std::string id = c.value("id", "toolu_" + std::to_string(++toolUseCounter));
                c["arguments"] = substitute(c.value("arguments", json::object()), callResults); // ADR-2684
                blocks.push_back(json{{"type", "tool_use"},
                                      {"id", id},
                                      {"name", "mcp__avgen__" + mcpName(c.value("name", ""))},
                                      {"input", c.value("arguments", json::object())}});
                uses.emplace_back(id, c);
            }
            const json delegations = turn.value("delegations", json::array());
            for (const json& g : delegations) {
                blocks.push_back(json{{"type", "tool_use"},
                                      {"id", g.value("id", std::string{})},
                                      {"name", "Agent"}, // the stream's name; `init.tools` lists it as Task
                                      {"input", json{{"description", g.value("description", std::string{})},
                                                     {"prompt", g.value("prompt", std::string("do it"))},
                                                     {"subagent_type", g.value("agent", std::string{})}}}});
            }
            emit(json{{"type", "assistant"},
                      {"message", json{{"id", "msg_" + std::to_string(cursor)}, {"role", "assistant"}, {"content", blocks},
                                       {"usage", json{{"input_tokens", 11}, {"output_tokens", 5}}}}},
                      {"parent_tool_use_id", nullptr},
                      {"session_id", sessionId}});
            if (uses.empty() && delegations.empty()) {
                result(json{{"subtype", "success"}, {"is_error", false}, {"result", finalText}});
                break;
            }
            // ADR-2413: the delegations run beside the main thread's own calls, in parallel up to the cap.
            std::vector<std::thread> workers;
            std::map<std::string, json> delegationResults;
            std::mutex resultsMutex;
            std::atomic<int> runningAgents{0};
            for (const json& g : delegations) {
                const std::string gid = g.value("id", std::string{});
                if (runningAgents.load() >= concurrencyCap) {
                    const std::lock_guard lock(resultsMutex);
                    delegationResults[gid] = json{{"isError", true},
                                                  {"text", "Concurrent subagent limit reached. You can run " +
                                                               std::to_string(concurrencyCap) +
                                                               " subagents at once. Do not retry; wait for one to finish."}};
                    continue;
                }
                ++runningAgents;
                workers.emplace_back([&, g, gid] {
                    json r = runDelegation(g, agents, sessionId, delegationCounter);
                    {
                        const std::lock_guard lock(resultsMutex);
                        delegationResults[gid] = std::move(r);
                    }
                    --runningAgents;
                });
            }
            const auto finishDelegations = [&] {
                for (std::thread& w : workers) {
                    w.join();
                }
                workers.clear();
                if (gInterrupted.load()) {
                    return; // the whole turn ends: no result for the Agent blocks (Piece 0, check 8)
                }
                for (const json& g : delegations) {
                    const std::string gid = g.value("id", std::string{});
                    const json& r = delegationResults[gid];
                    emit(json{{"type", "user"},
                              {"message", json{{"role", "user"},
                                               {"content", json::array({json{{"type", "tool_result"},
                                                                             {"tool_use_id", gid},
                                                                             {"content", json::array({json{{"type", "text"},
                                                                                                           {"text", r.value("text", std::string{})}}})},
                                                                             {"is_error", r.value("isError", false)}}})}}},
                              {"parent_tool_use_id", nullptr},
                              {"session_id", sessionId}});
                }
            };
            bool stop = false;
            for (const auto& [id, c] : uses) {
                if (gInterrupted.load()) {
                    stop = true;
                    break;
                }
                const std::string name = mcpName(c.value("name", ""));
                json toolResult;
                bool isError = false;
                json structured;
                if (!relay.connected || !relay.tools.contains(name)) {
                    isError = true;
                    toolResult = json::array({json{{"type", "text"}, {"text", "Error: No such tool available: mcp__avgen__" + name}}});
                } else {
                    auto answer = relay.request("tools/call",
                                                json{{"name", name},
                                                     {"arguments", c.value("arguments", json::object())},
                                                     {"_meta", json{{"claudecode/toolUseId", id}, {"progressToken", 1}}}},
                                                true);
                    if (!answer) {
                        stop = true;
                        logLine(json{{"event", "tool_result"}, {"id", id}, {"name", c.value("name", "")}, {"cut", true}});
                        break;
                    }
                    const json r = answer->value("result", json::object());
                    isError = r.value("isError", false) || answer->contains("error");
                    toolResult = r.contains("content") ? r["content"]
                                                       : json(answer->value("error", json::object()).dump());
                    structured = r.value("structuredContent", json());
                }
                logLine(json{{"event", "tool_result"}, {"id", id}, {"name", c.value("name", "")}, {"isError", isError},
                             {"arguments", c.value("arguments", json::object())}, {"content", structured}});
                callResults[id] = structured;
                emit(json{{"type", "user"},
                          {"message", json{{"role", "user"},
                                           {"content", json::array({json{{"type", "tool_result"},
                                                                         {"tool_use_id", id},
                                                                         {"content", toolResult},
                                                                         {"is_error", isError}}})}}},
                          {"parent_tool_use_id", nullptr},
                          {"session_id", sessionId}});
            }
            finishDelegations();
            if (stop && interrupted()) {
                break;
            }
            if (!stop && interrupted()) {
                break; // a SIGINT during an agent ends the whole turn
            }
            if (stop) {
                result(json{{"subtype", "error_during_execution"}, {"is_error", true}, {"result", "the MCP server went away"}});
                break;
            }
        }
        if (mainCursor) {
            cursor = *mainCursor;
            record(json{{"type", "cursor"}, {"value", cursor}});
        }
    }
    if (relay.pid > 0) {
        ::close(relay.in);
        int status = 0;
        ::waitpid(relay.pid, &status, 0);
    }
    logLine(json{{"event", "exit"}});
    return 0;
}
