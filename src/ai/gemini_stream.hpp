#pragma once

// Antigravity CLI's stream-json (`agy --output-format stream-json`), read into the events the control plane already knows
// (ADR-3400). Seen on 1.6.5; the recordings are in tests/fixtures/agy/. One JSON object per line:
//
//   init          the conversation id, model, working folder, agent, permission mode, and a tool list that says nothing about
//                 what is allowed
//   step_update   one step: user_input (a message was read), agent_response (text in pieces, then usage), tool (ACTIVE, then
//                 DONE or ERROR), system_message
//   result        the end of one message's turn. `usage` and `num_turns` count from the conversation's start in this process
//
// agy gives a message no id in its lines, and reads messages one at a time in the order they were written. So the reader is
// told each id as it is written (`wrote`) and names them in that order.
//
// Claude Code begins every turn with an init line, and the control plane goes by that; agy says init once. So each message
// read makes an `Init` of its own.

#include "ai/claude_stream.hpp"

#include <nlohmann/json.hpp>

#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kGeminiMcpServer = "avgen";

class GeminiStreamReader {
public:
    // A message was written to the child. Any thread.
    void wrote(std::string uuid);
    // The events one line makes, in order; none for a line that says nothing Studio uses. A line that is not one of agy's is
    // one `Invalid` event.
    [[nodiscard]] std::vector<StreamEvent> read(std::string_view line);

private:
    std::mutex mutex_;
    std::deque<std::string> unread_;
    std::string conversation_;
    std::string turnMessage_;      // the message this turn answers
    std::string text_;             // the pieces of the answer so far
    std::string model_;
    std::string messageId_;        // the model's last message, which the tool calls after it belong to
    StreamUsage messageUsage_;
    std::set<std::string> opened_; // tool steps already told
    StreamUsage total_;            // what earlier results counted
};

// What `init` said that Studio holds a launch to: see checkGeminiInit (gemini_launch.hpp).
struct GeminiInit {
    std::string conversation;
    std::string model;
    std::string cwd;
    std::string agent;
    std::string permissionMode;
};
// Empty for a line that is not an `init` with all five, each a string.
[[nodiscard]] std::optional<GeminiInit> parseGeminiInit(const nlohmann::json& line);

// A tool as the rest of Studio names it: `mcp__avgen__<tool>` for AV Gen's own, "Read", "WebSearch", agy's name otherwise.
[[nodiscard]] std::string geminiToolName(const std::string& tool, const nlohmann::json& parameters);

// One message for `--input-format stream-json`, newline included.
[[nodiscard]] std::string geminiUserLine(std::string_view text);

} // namespace avgen::ai
