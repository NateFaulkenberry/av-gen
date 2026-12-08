#pragma once

// Claude Code's stream-json, both ways (U-20; the Claude accounts plan, sections 2.2 and 6).
//
// Out of `claude -p --output-format stream-json --verbose` comes one JSON object per line. The ones Studio reads:
//
//   system/init          the session id, the CLI version, the tools and the MCP servers (and whether they connected)
//   assistant            a message: text blocks and tool_use blocks; `error: "authentication_failed"` when not signed in
//   user                 the tool results Claude Code fed back (Studio's own calls answered them; read for the log)
//   result               the end of one user message's turn: success, or `is_error` with `api_error_status` (429 is a
//                        usage limit), `num_turns`, `usage`, `permission_denials`
//   rate_limit_event     `rate_limit_info`: status allowed / allowed_warning / rejected, resetsAt, rateLimitType
//   system/api_retry     a retry, whose `error` is one of a closed set (rate_limit, authentication_failed, ...)
//   system/task_*        a subagent (Claude Code's Agent tool): started, progress, updated, notification (ADR-2413)
//   tool_progress        a heartbeat; inside a subagent it may carry `subagent_retry` (a silent retry of a rate limit)
//   system/permission_*  a refused tool (Studio's allowlist should make these never happen; logged when they do)
//
// Everything else is `Other` and ignored. A line that is not JSON is `Invalid`, never fatal.
//
// Into its stdin (`--input-format stream-json`) goes one user message per Create iteration (`userMessageLine`).
//
// Limits and sign-in are classified here (`classifyInterruption`), as av-agent's `is_limit` does, with its wording as
// a fallback. A usage limit or a needed sign-in is a PAUSE of the iteration, never a failure.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

enum class StreamKind : std::uint8_t {
    Init, Assistant, ToolResults, Result, RateLimit, ApiRetry, PermissionDenied,
    Task, // ADR-2413: a subagent's system/task_started, task_progress, task_updated, task_notification, or a tool_progress
    Other, Invalid
};
[[nodiscard]] const char* streamKindName(StreamKind kind);

struct StreamToolUse {
    std::string id;
    std::string name; // as Claude Code names it: "mcp__avgen__parameter_set", "Read", "Task"
    nlohmann::json input = nlohmann::json::object();
};

struct StreamToolResult {
    std::string toolUseId;
    bool isError = false;
    nlohmann::json content; // as it came
};

struct RateLimitInfo {
    std::string status;        // "allowed", "allowed_warning", "rejected"
    std::optional<double> resetsAt; // seconds since the epoch, when given
    std::string rateLimitType; // "seven_day", "five_hour", ...
    std::optional<double> utilization;
    nlohmann::json raw;        // `rate_limit_info` as it came, for the per-account usage file
    [[nodiscard]] bool rejected() const { return status == "rejected"; }
};

struct StreamUsage {
    std::uint64_t inputTokens = 0;
    std::uint64_t outputTokens = 0;
    std::uint64_t cachedInputTokens = 0;
};

struct StreamEvent {
    StreamKind kind = StreamKind::Other;
    std::string type;    // the line's "type"
    std::string subtype; // "init", "success", "error_max_turns", "api_retry", ...
    std::string sessionId;

    // Init.
    std::string version; // "2.1.330"
    std::string model;
    std::vector<std::string> tools;
    std::vector<std::pair<std::string, std::string>> mcpServers; // name, status

    // Assistant.
    std::string messageId;
    std::string text; // the text blocks, joined
    std::vector<StreamToolUse> toolUses;
    std::string error; // the message's own error: "authentication_failed", "rate_limit", ...
    std::string parentToolUseId; // set when a subagent said it
    StreamUsage messageUsage;    // ADR-2413: this message's own usage (per message, keyed by parent for a per-agent total)
    std::string messageModel;

    // ToolResults.
    std::vector<StreamToolResult> toolResults;

    // Result.
    bool isError = false;
    std::string resultText;
    std::optional<int> apiErrorStatus;
    int numTurns = 0;
    StreamUsage usage;
    std::vector<nlohmann::json> permissionDenials;

    // RateLimit.
    RateLimitInfo rateLimit;

    // ApiRetry.
    std::string retryError;
    int attempt = 0;

    // Task (ADR-2413). `parentToolUseId` above is set for a tool_progress inside a subagent.
    std::string taskId;
    std::string taskToolUseId;   // the Agent tool_use block's id: the delegation's id
    std::string taskDescription;
    std::string taskAgent;       // `subagent_type`
    std::string taskStatus;      // task_notification: "completed", "failed", "stopped"; task_updated's patch status
    std::string taskSummary;
    std::uint64_t taskTotalTokens = 0;
    std::uint64_t taskToolUses = 0;
    std::uint64_t taskDurationMs = 0;
    bool subagentRetry = false;  // a tool_progress that says the subagent is retrying
    bool subagentRateLimited = false; // ... because of a rate limit (429 / "rate_limit")

    nlohmann::json raw;
};

[[nodiscard]] StreamEvent parseStreamLine(std::string_view line);

// What an event means for the iteration, beside its own content.
enum class Interruption : std::uint8_t {
    None,
    UsageLimit, // a rejected rate_limit_event, a 429 result, or the limit wording
    SignIn,     // not signed in, or the sign-in expired
};
[[nodiscard]] const char* interruptionName(Interruption interruption);
[[nodiscard]] Interruption classifyInterruption(const StreamEvent& event);
// av-agent's wording fallback: "You've hit your weekly limit · resets 3am", "usage limit reached", ...
[[nodiscard]] bool limitWording(std::string_view text);
[[nodiscard]] bool signInWording(std::string_view text);

// One user message for `--input-format stream-json`, newline included.
[[nodiscard]] std::string userMessageLine(std::string_view text);

// "2.1.330" -> {2, 1, 330}; empty when it is not three numbers (a suffix after them is ignored).
struct CliVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;
    auto operator<=>(const CliVersion&) const = default;
};
[[nodiscard]] std::optional<CliVersion> parseCliVersion(std::string_view text);
// The oldest Claude Code Studio runs: the first whose `auth status` reports `loginExpiresAt` (plan section 3).
inline constexpr CliVersion kMinimumClaudeVersion{2, 1, 318};

} // namespace avgen::ai
