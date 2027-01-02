#include "ui/workspace/create_claude.hpp"

#include "ai/claude_usage.hpp"
#include "ai/control_plane.hpp"

#include <map>

// Bound to U-20 and its follow-ups (the Claude accounts plan, section 14): TaskState::Paused and TaskPause,
// AgentTask::contextSummarised, ControlPlane::resumeCurrentTask / stopCurrentTask / rateLimits / claude(), and the
// usage files ai/claude_usage writes.

namespace avgen::ui::workspace::claude {

namespace {

Usage fromInfo(const std::string& account, const ai::RateLimitInfo& info, std::string seenAt) {
    Usage u;
    u.account = account;
    u.status = info.status;
    u.resetsAt = info.resetsAt;
    u.rateLimitType = info.rateLimitType;
    u.utilization = info.utilization;
    u.fiveHour = info.fiveHour;
    u.sevenDay = info.sevenDay;
    u.seenAt = std::move(seenAt);
    return u;
}

} // namespace

bool bound() { return true; }

std::optional<Pause> pauseOf(const ai::AgentTask& task) {
    if (task.state() != ai::TaskState::Paused) {
        return std::nullopt;
    }
    Pause out;
    if (const std::optional<ai::TaskPause> p = task.pause()) {
        out.reason = p->reason == ai::TaskPause::Reason::SignIn  ? Pause::Reason::SignIn
                     : p->reason == ai::TaskPause::Reason::Error ? Pause::Reason::Error
                                                                 : Pause::Reason::UsageLimit;
        out.assistant = task.assistant();
        out.account = p->account;
        out.message = p->message;
        out.resetsAt = p->resetsAt;
        out.rateLimitType = p->rateLimitType;
        out.cutOff = p->cutOff;
    }
    return out;
}

bool contextSummarised(const ai::AgentTask& task) { return task.contextSummarised(); }

std::string activeAccount(const ai::ControlPlane& plane) {
    return plane.assistant() == ai::AssistantKind::Gemini ? std::string(ai::assistantWords(ai::AssistantKind::Gemini).id) : plane.claude().account;
}

bool resume(ai::ControlPlane& plane) { return plane.resumeCurrentTask(); }

bool stop(ai::ControlPlane& plane, bool keepChanges) { return plane.stopCurrentTask(keepChanges); }

std::optional<Usage> usage(const ai::ControlPlane* plane, const std::filesystem::path& prefsDir,
                           const std::string& account) {
    if (account.empty()) {
        return std::nullopt;
    }
    std::filesystem::path dir = prefsDir.empty() ? std::filesystem::path{} : prefsDir / "claude" / "usage";
    if (plane != nullptr) {
        const std::map<std::string, ai::RateLimitInfo> limits = plane->rateLimits();
        if (const auto it = limits.find(account); it != limits.end()) {
            return fromInfo(account, it->second, {});
        }
        const std::filesystem::path set = account == ai::assistantWords(ai::AssistantKind::Gemini).id ? plane->gemini().usageDir : plane->claude().usageDir;
        if (!set.empty()) {
            dir = set;
        }
    }
    if (dir.empty()) {
        return std::nullopt;
    }
    auto read = ai::readClaudeUsage(dir, account);
    if (!read) {
        return std::nullopt; // none seen yet (or not readable): the meter says so
    }
    return fromInfo(account, read->info, read->seenAt);
}

} // namespace avgen::ui::workspace::claude
