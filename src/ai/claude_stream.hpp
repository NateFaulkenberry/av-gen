#pragma once

// Claude Code's stream-json, both ways (U-20; the Claude accounts plan, sections 2.2 and 6).
//
// Out of `claude -p --output-format stream-json --verbose` comes one JSON object per line. The ones Studio reads:
//
//   system/init          the session id, the CLI version, the tools and the MCP servers (and whether they connected)
//   assistant            a message: text blocks and tool_use blocks; `error: "authentication_failed"` when not signed in
//   user                 the tool results Claude Code fed back (Studio's own calls answered them; read for the log); with
//                        `isReplay`, a message as it goes into the conversation: the person's (its `uuid`) or an agent's report
//                        (`origin.runId`) (ADR-3272)
//   result               the end of one user message's turn: success, or `is_error` with `api_error_status` (429 is a
//                        usage limit), `num_turns`, `usage`, `permission_denials`
//   rate_limit_event     `rate_limit_info`: status allowed / allowed_warning / rejected, resetsAt, rateLimitType
//   system/api_retry     a retry, whose `error` is one of a closed set (rate_limit, authentication_failed, ...)
//   system/task_*        a subagent (Claude Code's Agent tool): started, progress, updated, notification (ADR-2413)
//   tool_progress        a heartbeat; inside a subagent it may carry `subagent_retry` (a silent retry of a rate limit)
//   system/background_tasks_changed   every agent that is working now (ADR-3272)
//   system/session_state_changed      running or idle; idle only when nothing is left to do (ADR-3272)
//   command_lifecycle    a message of Studio's arrived (`queued`) or was dropped (`cancelled`). Not documented: nothing but the
//                        word "Delivered" may depend on it (ADR-3272)
//   system/permission_*  a refused tool (Studio's allowlist should make these never happen; logged when they do)
//
// Everything else is `Other` and ignored. A line that is not JSON is `Invalid`, never fatal.
//
// Into its stdin (`--input-format stream-json`) goes one user message per request, and any the person
// sends while it runs (`userMessageLine`).
//
// Limits and sign-in are classified here (`classifyInterruption`), as av-agent's `is_limit` does, with its wording as
// a fallback. A usage limit or a needed sign-in is a PAUSE of the iteration, never a failure.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

enum class StreamKind : std::uint8_t {
    Init, Assistant, ToolResults, Result, RateLimit, ApiRetry, PermissionDenied,
    Task, // ADR-2413: a subagent's system/task_started, task_progress, task_updated, task_notification, or a tool_progress
    // ADR-3272:
    UserMessage,     // a message as it goes into the conversation (`uuid`, or `originRunId` for an agent's report)
    MessageState,    // command_lifecycle: what became of a message Studio sent (`uuid`, `messageState`)
    SessionState,    // session_state_changed: `idle`
    BackgroundTasks, // background_tasks_changed: `runningTasks`, all of them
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

// One window of an account's limit: the 5-hour or the weekly one.
struct UsageWindow {
    std::string status;                // "allowed", "allowed_warning", "rejected"; "" when not said
    std::optional<double> utilization; // 0..1
    std::optional<double> resetsAt;    // seconds since the epoch
};

struct RateLimitInfo {
    std::string status;        // "allowed", "allowed_warning", "rejected"
    std::optional<double> resetsAt; // seconds since the epoch, when given
    std::string rateLimitType; // "seven_day", "five_hour", ...
    std::optional<double> utilization; // the named window's, 0..1
    // Both windows, from `unifiedWindows` (Claude Code 2.1.357) or, for the named one, from the numbers above.
    std::optional<UsageWindow> fiveHour;
    std::optional<UsageWindow> sevenDay;
    nlohmann::json raw;        // `rate_limit_info` as it came, for the per-account usage file
    [[nodiscard]] bool rejected() const { return status == "rejected"; }
};

struct StreamUsage {
    std::uint64_t inputTokens = 0;
    std::uint64_t outputTokens = 0;
    std::uint64_t cachedInputTokens = 0; // read from the prompt cache
    std::uint64_t cacheWriteTokens = 0;  // written to it
    // Everything the model was given.
    [[nodiscard]] std::uint64_t context() const { return inputTokens + cachedInputTokens + cacheWriteTokens; }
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
    // ADR-2413: this message's own usage (per message, keyed by parent for a per-agent total). Its input counts are final; its
    // outputTokens are what the message had when it BEGAN, a token or two (ADR-3275).
    StreamUsage messageUsage;
    std::string messageModel;

    // ToolResults.
    std::vector<StreamToolResult> toolResults;
    bool asyncLaunched = false; // an Agent call answered at once: the agent works on in the background
    std::string asyncAgentId;   // ... and its task id

    // ADR-3272. Where a turn or a replayed message came from, and which of Studio's messages it is about.
    std::string originKind;  // "human", "task-notification", ""
    std::string originRunId; // the agent's run whose report it is
    std::string uuid;        // UserMessage, MessageState: the message's id
    std::string messageState; // MessageState: "queued", "started", "completed", "cancelled"
    std::vector<std::string> userMessageUuids; // Assistant, Result: the messages answered here
    bool idle = false;       // SessionState
    std::vector<std::string> runningTasks; // BackgroundTasks: task ids

    // Result.
    bool isError = false;
    std::string resultText;
    std::optional<int> apiErrorStatus;
    int numTurns = 0;
    StreamUsage usage; // the main thread's, for this turn
    // ADR-3275: `modelUsage`: everything the conversation has spent by model, the agents' included. It goes on counting
    // through a resume.
    std::map<std::string, StreamUsage> modelUsage;
    std::vector<nlohmann::json> permissionDenials;

    // RateLimit.
    RateLimitInfo rateLimit;

    // ApiRetry.
    std::string retryError;
    int attempt = 0;

    // Task (ADR-2413). `parentToolUseId` above is set for a tool_progress inside a subagent.
    std::string taskId;
    std::string taskRunId;       // one run of it
    std::string taskType;        // "local_agent" for an agent; "" from a version that does not say
    bool taskBackground = false; // task_started: `is_backgrounded`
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

// One user message for `--input-format stream-json`, newline included. `uuid` names it in every line about it. It is the
// person's, read at the next chance and never by cutting off what runs, and taken as written ("/" and "@" mean nothing).
[[nodiscard]] std::string userMessageLine(std::string_view text, std::string_view uuid);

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
