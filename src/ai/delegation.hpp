#pragma once

// Delegations: what the stream says about Claude Code's subagents (ADR-2413; the C2 plan, sections 3.1 and 3.3).
//
// Claude Code delegates with its `Agent` tool. Studio defines two delegated roles (`engine`, `art`; ai/agent_roles), each
// with its own MCP server declared only in its own agent definition, so the role of a call is the connection's (the
// ticket's) and never anything the model wrote. What the connection cannot say is WHICH delegation a call belongs to
// (two `art` delegations can overlap). That comes from the stream Studio already reads:
//
//   main thread  ── assistant: tool_use{id: toolu_A, name: "Agent", input: {subagent_type: "art", description}}
//   subagent     ── assistant (parent_tool_use_id = toolu_A): tool_use{id: toolu_B, name: "mcp__avgen-art__asset_import"}
//   MCP call     ── tools/call ... _meta["claudecode/toolUseId"] = toolu_B      (AttachCall::toolUseId)
//
// `resolve(role, toolu_B)` is toolu_A when the stream showed that chain AND toolu_A is a delegation of that same role;
// anything else (an id the stream never showed, one of another role's, a made-up one) resolves to nothing, and the call is
// attributed to its role alone. The ledger is fed on the stream's reader thread, before the control plane sees the line,
// so a call that arrives a moment after its `tool_use` block can find it; `resolve` waits briefly for a block that is
// about to be read.
//
// Nothing here touches the engine, a file or a credential. Thread-safe.

#include "ai/claude_stream.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace avgen::ai {

// The orchestrator's role name: the main thread's own connection (one MCP server entry, `avgen`).
inline constexpr const char* kOrchestratorRole = "avgen";

struct Delegation {
    enum class State : std::uint8_t { Running, Completed, Failed, Stopped };
    std::string id;          // the Agent tool_use block's id
    std::string role;        // `subagent_type`: "engine" or "art"; an unknown type is kept as the stream said it
    std::string description; // the orchestrator's one-line brief
    // ADR-3272: an agent in the background. Its Agent call is answered when it starts; its own notice ends it.
    bool background = false;
    std::string taskId;      // Claude Code's id for it, and for this run of it
    std::string runId;
    State state = State::Running;
    double startedAt = 0.0;  // seconds since the ledger's epoch (the task start)
    double endedAt = 0.0;
    int toolCalls = 0;       // calls its connection made through the runner (`noteCall`)
    std::uint64_t tokens = 0; // task_notification's total_tokens, when given (a cross-check of the per-message sums)
    bool rateLimited = false; // it retried because of a rate limit (the plan section 6: a pause, not a failure)
    bool endedByLimit = false; // ... and gave up: its notice may still be to come (ADR-3272)
    std::string summary;
    // ADR-2419: the files the art lane saw this delegation's calls write under `<project>/art/` ({path, bytes, sha256}).
    nlohmann::json produced = nlohmann::json::array();
    [[nodiscard]] nlohmann::json toJson() const;
};
[[nodiscard]] const char* delegationStateName(Delegation::State state);

// Tokens and time per role, as the stream and the runner told them.
struct AgentTotals {
    std::uint64_t inputTokens = 0;
    std::uint64_t outputTokens = 0;
    std::uint64_t cachedInputTokens = 0;
    int toolCalls = 0;
    double seconds = 0.0;
};

class DelegationLedger {
public:
    // A new iteration: forget everything; times count from now.
    void reset();

    // The reader thread, for every stream line, before it is queued.
    void observe(const StreamEvent& event);
    // The runner, for a call that ran on `role`'s connection.
    void noteCall(const std::string& role, const std::string& delegation);
    // ADR-2419: the runner's art lane, for the files one of `delegation`'s calls produced (`ProducedFile::toJson`s).
    void noteProduced(const std::string& delegation, const nlohmann::json& files);

    // The delegation `toolUseId` belongs to for a call on `role`'s connection, or empty. Waits up to `wait` for a
    // `tool_use` block the reader has not yet seen.
    [[nodiscard]] std::string resolve(const std::string& role, const std::string& toolUseId,
                                      std::chrono::milliseconds wait = std::chrono::milliseconds{250}) const;

    [[nodiscard]] std::vector<Delegation> delegations() const;
    [[nodiscard]] std::optional<Delegation> find(const std::string& id) const;
    // Started and not yet finished.
    [[nodiscard]] int outstanding() const;
    [[nodiscard]] bool anyRateLimited() const;
    // Stop: every running delegation ends as Stopped. Returns their ids. What a late notice says changes nothing.
    std::vector<std::string> stopAll();
    // The roles' totals; the orchestrator's (`kOrchestratorRole`) is the main thread's messages and calls.
    [[nodiscard]] std::map<std::string, AgentTotals> totals() const;
    // The role of a running delegation, for `session.info.assistant.agents[]`.
    [[nodiscard]] double now() const;

private:
    struct Message {
        std::string role;
        StreamUsage usage;
    };
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    std::chrono::steady_clock::time_point epoch_ = std::chrono::steady_clock::now();
    std::vector<Delegation> delegations_;
    std::vector<std::string> list_; // task ids: Claude Code's newest list of running agents (ADR-3272)
    std::set<std::string> listed_;  // delegations a list has named
    std::map<std::string, std::string> parentOf_;  // a subagent's tool_use id -> its delegation's id
    std::map<std::string, Message> messages_;      // message id -> role and usage (a block's repeat overwrites)
    std::map<std::string, int> calls_;             // role -> calls
    [[nodiscard]] double nowLocked() const;
    Delegation* findLocked(const std::string& id);
    // The one a task event is about: by the Agent call's id, else by Claude Code's task id.
    Delegation* ofTaskLocked(const StreamEvent& event);
};

} // namespace avgen::ai
