#pragma once

// The Create workspace's one seam onto Claude Code's control plane (C0.3; the Claude accounts plan, sections 6 and 14).
//
// Everything the Create workspace and the project bar need from U-20 and its follow-ups goes through this file, as
// plain values, so the views and their `*_logic` never name the control plane's own types for these:
//
//   pauseOf(task)          `TaskState::Paused` and its `TaskPause` (a usage limit, a needed sign-in, or an error)
//   contextSummarised(t)   `AgentTask::contextSummarised()`: the conversation was restarted, briefed from the journal
//   resume(plane)          `ControlPlane::resumeCurrentTask()`: continue on the account that is active now, one undo
//   stop(plane, keep)      `ControlPlane::stopCurrentTask(keep)`: end it, keeping or undoing what it changed
//   usage(...)             `ControlPlane::rateLimits()`, else `<prefs>/claude/usage/<account>.json` (what Claude Code
//                          last reported for that account; never a credential)
//
// `bound()` says whether this build has those seams (it does since U-20; the views still ask, so a build without the
// assistant draws no meter).

#include "ai/claude_stream.hpp"
#include "ai/assistant_kind.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ai {
class AgentTask;
class ControlPlane;
} // namespace avgen::ai

namespace avgen::ui::workspace::claude {

// Why a task is Paused, copied from the control plane.
struct Pause {
    enum class Reason : std::uint8_t { UsageLimit, SignIn, Error };
    Reason reason = Reason::UsageLimit;
    ai::AssistantKind assistant = ai::AssistantKind::Claude; // ADR-3400
    std::string account;             // the account that hit it (an id)
    std::string message;             // Claude Code's own words
    std::optional<double> resetsAt;  // seconds since the epoch
    std::string rateLimitType;       // "seven_day", "five_hour", ...
    std::vector<std::string> cutOff; // tool calls refused or cut short
};

// The last usage Claude Code reported for one account, copied.
struct Usage {
    std::string account;
    std::string status;              // "allowed", "allowed_warning", "rejected"
    std::optional<double> resetsAt;  // seconds since the epoch
    std::string rateLimitType;
    std::optional<double> utilization; // 0..1, when Claude Code gave it
    std::optional<ai::UsageWindow> fiveHour; // each window's own numbers (Claude Code only)
    std::optional<ai::UsageWindow> sevenDay;
    std::string seenAt;              // ISO-8601 UTC, from the usage file; empty when read from memory
};

// True when this build's control plane has the U-20 seams.
[[nodiscard]] bool bound();

[[nodiscard]] std::optional<Pause> pauseOf(const ai::AgentTask& task);
[[nodiscard]] bool contextSummarised(const ai::AgentTask& task);
// The active account's id the plane runs Claude Code as ("" when none, or not bound); with Gemini, "gemini".
[[nodiscard]] std::string activeAccount(const ai::ControlPlane& plane);

// False when the current task is not Paused (or not bound).
bool resume(ai::ControlPlane& plane);
bool stop(ai::ControlPlane& plane, bool keepChanges);

// What the plane holds in memory for `account`, else the account's usage file under `prefsDir`.
[[nodiscard]] std::optional<Usage> usage(const ai::ControlPlane* plane, const std::filesystem::path& prefsDir,
                                         const std::string& account);

} // namespace avgen::ui::workspace::claude
