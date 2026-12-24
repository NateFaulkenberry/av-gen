#include "ai/claude_env.hpp"

#include <algorithm>

extern char** environ; // NOLINT

namespace avgen::ai::claude_env {

const std::vector<std::string>& scrubbedVariables() {
    static const std::vector<std::string> names = {
        "CLAUDE_CONFIG_DIR",               // replaced, never inherited
        "ANTHROPIC_API_KEY",               // each of these outranks the stored login
        "ANTHROPIC_AUTH_TOKEN",
        "CLAUDE_CODE_OAUTH_TOKEN",
        "CLAUDE_CODE_OAUTH_REFRESH_TOKEN",
        "CLAUDECODE",                      // nested-session markers
        "CLAUDE_CODE_ENTRYPOINT",
        "CLAUDE_CODE_SSE_PORT",
        "AVGEN_ATTACH_TICKET",             // the U-17 relay's ticket: no claude child ever inherits it
    };
    return names;
}

bool isScrubbed(std::string_view name) {
    if (name.starts_with(kScrubbedPrefix)) {
        return true; // every CLAUDE_CODE_* variable, named above or not
    }
    const auto& names = scrubbedVariables();
    return std::find(names.begin(), names.end(), name) != names.end();
}

Result<std::vector<std::string>> accountEnvironment(const std::filesystem::path& configDir,
                                                    const std::vector<std::string>& baseEnv) {
    if (configDir.empty() || !configDir.is_absolute()) {
        return fail("refusing to start Claude Code without an absolute CLAUDE_CONFIG_DIR");
    }
    std::vector<std::string> env;
    env.reserve(baseEnv.size() + 1);
    for (const std::string& e : baseEnv) {
        const std::string name = e.substr(0, e.find('='));
        if (name.empty() || isScrubbed(name)) {
            continue;
        }
        env.push_back(e);
    }
    env.push_back("CLAUDE_CONFIG_DIR=" + configDir.string());
    return env;
}

namespace {

std::string_view nameOf(std::string_view entry) {
    const std::size_t eq = entry.find('=');
    return eq == std::string_view::npos ? entry : entry.substr(0, eq);
}

} // namespace

Result<std::vector<std::string>> accountEnvironment(const std::filesystem::path& configDir,
                                                    const std::vector<std::string>& baseEnv,
                                                    const SessionVariables& session) {
    const std::string& project = session.projectDirName;
    if (!project.empty() && (project.find('/') != std::string::npos || project == "." || project == "..")) {
        return fail("claude: the project name '{}' is not one path component", project);
    }
    auto env = accountEnvironment(configDir, baseEnv);
    if (!env) {
        return env;
    }
    if (!project.empty()) {
        env->push_back("CLAUDE_CODE_PROJECT_DIR_NAME=" + project);
    }
    // U-4 (ADR-2391): a decision or a show hold keeps one `tools/call` open for as long as the person takes. Claude Code
    // aborts a stdio MCP call that has neither answered nor sent progress for 30 minutes unless this is 0 (docs:
    // code.claude.com/docs/en/mcp); the hard limit, MCP_TOOL_TIMEOUT, defaults to about 28 hours.
    env->push_back("CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT=0");
    // Claude Code's auto memory off: with it on, the system prompt tells the model it keeps notes in
    // `<CLAUDE_CONFIG_DIR>/projects/<project>/memory/`, a folder inside Studio's preferences that no role may read or
    // write (and no role has Write). Off, the model is never told of a memory it cannot reach. Claude Code 2.1.330 reads
    // a true value of this variable as "off" whatever the settings say.
    std::erase_if(*env, [](const std::string& e) { return nameOf(e) == "CLAUDE_CODE_DISABLE_AUTO_MEMORY"; }); // the parent's 0 too
    env->push_back("CLAUDE_CODE_DISABLE_AUTO_MEMORY=1");
    if (session.subagents) {
        env->push_back("CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH=1");
        env->push_back("CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS=" + std::to_string(std::max(1, session.subagents->maxConcurrent)));
    }
    // ADR-3272: agents work in the background, so the orchestrator can answer the person meanwhile. Three more settings go
    // with that: it says when nothing is left to do; a long MCP call stays in the turn that made it (a decision or a hold
    // keeps one open); and no agent is a copy of the orchestrator with the orchestrator's tools.
    env->push_back("CLAUDE_CODE_EMIT_SESSION_STATE_EVENTS=1");
    env->push_back("CLAUDE_CODE_MCP_AUTO_BACKGROUND_MS=0");
    env->push_back("CLAUDE_CODE_FORK_SUBAGENT=0");
    for (const auto& [name, value] : session.extra) {
        if (name.empty() || name.find('=') != std::string::npos || isScrubbed(name)) {
            continue;
        }
        std::erase_if(*env, [&](const std::string& e) { return nameOf(e) == name; });
        env->push_back(name + "=" + value);
    }
    return env;
}

std::vector<std::string> processEnvironment() {
    std::vector<std::string> out;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        out.emplace_back(*e);
    }
    return out;
}

std::string environmentValue(const std::vector<std::string>& env, std::string_view name) {
    for (const std::string& entry : env) {
        if (nameOf(entry) == name) {
            return entry.substr(name.size() + 1);
        }
    }
    return {};
}

} // namespace avgen::ai::claude_env
