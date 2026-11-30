// The environment of every Claude Code child (ADR-2298, ai/claude_env): always an explicit, absolute
// CLAUDE_CONFIG_DIR; never an inherited one; never a variable that outranks the folder's own sign-in.

#include "ai/claude_env.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace avgen::ai;

namespace {
bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
} // namespace

TEST_CASE("claude_env: the folder is required, absolute, and replaces an inherited one", "[claude-env]") {
    const std::vector<std::string> parent = {"PATH=/usr/bin", "CLAUDE_CONFIG_DIR=/elsewhere", "KEEP=1"};
    CHECK_FALSE(claude_env::accountEnvironment({}, parent));
    CHECK_FALSE(claude_env::accountEnvironment("relative/dir", parent));
    const auto env = claude_env::accountEnvironment("/tmp/acc-1", parent);
    REQUIRE(env);
    const auto configs = std::count_if(env->begin(), env->end(),
                                       [](const std::string& e) { return e.starts_with("CLAUDE_CONFIG_DIR="); });
    CHECK(configs == 1);
    CHECK(has(*env, "CLAUDE_CONFIG_DIR=/tmp/acc-1"));
    CHECK(has(*env, "KEEP=1"));
    CHECK(has(*env, "PATH=/usr/bin"));
}

TEST_CASE("claude_env: every credential variable and nested-session marker is scrubbed", "[claude-env]") {
    std::vector<std::string> parent = {"PATH=/usr/bin", "HOME=/h", "ANTHROPIC_BASE_URL_NOT_SCRUBBED=1"};
    for (const std::string& name : claude_env::scrubbedVariables()) {
        parent.push_back(name + "=from-the-parent");
    }
    const auto env = claude_env::accountEnvironment("/tmp/acc-2", parent);
    REQUIRE(env);
    for (const std::string& name : claude_env::scrubbedVariables()) {
        INFO(name);
        if (name == "CLAUDE_CONFIG_DIR") {
            CHECK_FALSE(has(*env, name + "=from-the-parent"));
            continue;
        }
        CHECK(std::none_of(env->begin(), env->end(), [&](const std::string& e) { return e.starts_with(name + "="); }));
    }
    // The list names at least the three that outrank a stored login, and the nesting marker.
    const auto& names = claude_env::scrubbedVariables();
    for (const char* must : {"CLAUDE_CONFIG_DIR", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "CLAUDE_CODE_OAUTH_TOKEN",
                             "CLAUDECODE"}) {
        CHECK(has(names, must));
    }
    CHECK(has(*env, "ANTHROPIC_BASE_URL_NOT_SCRUBBED=1")); // a name that merely starts like one is kept
    CHECK(env->size() == 4);                                // PATH, HOME, that one, and the folder
}
