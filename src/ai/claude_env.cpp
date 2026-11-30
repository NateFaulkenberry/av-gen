#include "ai/claude_env.hpp"

#include <algorithm>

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

} // namespace avgen::ai::claude_env
