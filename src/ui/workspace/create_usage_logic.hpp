#pragma once

// What each agent spent, without a window (ADR-2450; C2 plan sections 5.2, 5.5 and 6.4).
//
// One source for three places: the status bar's agent tooltip (live), Details > Usage (live, then the journal's
// `byAgent` after a restart) and the weekly share across an iteration. Every number is copied: tokens, calls and
// seconds are the control plane's `byAgent` (the stream's per-message usage summed by delegation, the runner's call
// counts); the model is the role table's (the orchestrator's is Settings'); the weekly figures are Claude Code's own
// `rate_limit_event` utilisation, read when the iteration began and when it ended. Nothing is estimated, and no cost in
// money is shown: it means little on a subscription (plan 6.4).
//
// ImGui-free: tests/unit/test_create_usage.cpp.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

// "340", "6.1k", "31.0k", "120k", "1.2M": a count of tokens in a line.
[[nodiscard]] std::string compactCount(std::uint64_t n);

// One agent's totals for an iteration, from `byAgent[role]`.
struct AgentUsage {
    std::string role;  // "avgen", "art", "engine"
    std::string label; // "Orchestrator", "Art", "Engine"
    std::string model; // "opus", "sonnet"; "" when not known
    std::uint64_t in = 0;     // new to the model: not read from its cache (what it wrote to the cache is in it)
    std::uint64_t out = 0;
    bool outShared = false;   // `out` is a share of what two agents on one model wrote
    std::uint64_t cached = 0; // read from the cache
    int toolCalls = 0;
    double seconds = 0.0;
    [[nodiscard]] std::uint64_t tokens() const { return in + out; }
};
// The roles in `byAgent` in the plan's order (the orchestrator, then Art, Engine, then any other); empty for a null or
// malformed block. `orchestratorModel` is Settings' model ("" when it names none); a delegated role's is `agentModels` (ADR-2451: what Settings says now), else the role table's.
[[nodiscard]] std::vector<AgentUsage> agentUsage(const nlohmann::json& byAgent, std::string_view orchestratorModel = {},
                                                 const std::map<std::string, std::string>& agentModels = {});

// How much of the week an iteration spent: both are Claude Code's weekly utilisation, 0..1. "60.4% -> 61.9%".
struct WeeklyReading {
    std::optional<double> before;
    std::optional<double> after;
    // Percentage points spent (never negative: a window that reset between the two reads as nothing), when both are known.
    [[nodiscard]] std::optional<double> share() const;
};
// "about 1.4% of the weekly limit"; "less than 0.1% of the weekly limit"; "" when either reading is missing.
[[nodiscard]] std::string weeklyShareText(const WeeklyReading& weekly);

// Details > Usage, as lines.
struct UsageRowText {
    std::string agent;  // "Orchestrator"
    std::string model;  // "opus"
    std::string tokens; // "6.1k in \xc2\xb7 1.2k out"
    std::string cache;  // "(cache 40k)", "" when none
};
struct UsageSummary {
    std::string heading;           // "12 min, Studio"
    std::string total;             // "18k tokens", or ""
    std::vector<UsageRowText> rows;
    std::string weekly;            // "Weekly limit: 60.4% -> 61.9% across this iteration (from Claude Code's reports)", or ""
    std::string note;              // why there is nothing to list ("No usage was reported for this iteration.")
};
// `seconds` is the iteration's length (< 0: unknown); `account` is the account's label ("" omits it).
[[nodiscard]] UsageSummary usageSummary(const nlohmann::json& byAgent, double seconds, std::string_view account,
                                        const WeeklyReading& weekly, std::string_view orchestratorModel = {},
                                        const std::map<std::string, std::string>& agentModels = {},
                                        std::string_view reporter = "Claude Code"); // whose weekly figures these are (ADR-3400)

} // namespace avgen::ui::workspace
