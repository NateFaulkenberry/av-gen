#pragma once

// The hook Studio gives every Gemini role (ADR-3400): `avgen agent-gemini-guard <policy.json>`, which agy runs before each
// tool call with the call as JSON on stdin. It answers `{"decision":"allow"}` or `{"decision":"deny","reason":...}` on
// stdout and always exits 0. agy ignores a hook that fails, so nothing here may fail quietly:
//   - whatever cannot be read, understood or decided is a deny;
//   - it ends itself long before agy's time limit, and the shell command that runs it answers "deny" when it ended any
//     way but well (geminiGuardShellCommand).
//
// Three tools exist for a role: read_file, search_web and call_mcp_tool on AV Gen's server. Any other, a new one of agy's
// included, is refused. A read must lead, once links are followed, into the project, a folder the person listed, agy's own
// notes on AV Gen's tools or the pictures of this very conversation. A recording's audio, a closed place and a file with a
// second name (a hard link) are refused wherever they are.
//
// Standard library, nlohmann::json and file_access only: the test helper carries it too.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kGeminiGuardCommand = "agent-gemini-guard";
inline constexpr int kGeminiGuardSeconds = 8;      // it gives up by itself after this ...
inline constexpr int kGeminiHookTimeoutSeconds = 20; // ... and agy after this

struct GeminiGuardPolicy {
    std::filesystem::path home;                 // whose `.gemini` agy uses
    std::vector<std::filesystem::path> folders; // the project first, then the person's readable folders
    std::vector<std::string> closed;            // file_access.hpp's closed places
    std::vector<std::filesystem::path> shut;    // folders in the ones above that stay shut too (the project's takes)
    std::string server = "avgen";               // AV Gen's server in this run
    [[nodiscard]] nlohmann::json toJson() const;
};
// "avgen", or "avgen-" and a role.
[[nodiscard]] bool isGeminiServer(std::string_view name);
// False when it is not exactly such a policy.
[[nodiscard]] bool parseGeminiGuardPolicy(const nlohmann::json& in, GeminiGuardPolicy& out);

// "" when the call may go on, or why not, in words for the model.
[[nodiscard]] std::string geminiGuardRefusal(const nlohmann::json& call, const GeminiGuardPolicy& policy);

int runGeminiGuard(int argc, char** argv);

// The hook's command line, for /bin/sh.
[[nodiscard]] std::string geminiGuardShellCommand(const std::filesystem::path& executable, const std::filesystem::path& policy);

} // namespace avgen::ai
