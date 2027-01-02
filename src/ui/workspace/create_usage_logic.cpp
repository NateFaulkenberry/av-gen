#include "ui/workspace/create_usage_logic.hpp"

#include "ai/agent_roles.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

std::string compactCount(std::uint64_t n) {
    if (n < 1000) {
        return std::to_string(n);
    }
    if (n < 100'000) {
        return fmt::format("{:.1f}k", static_cast<double>(n) / 1000.0);
    }
    if (n < 1'000'000) {
        return fmt::format("{:.0f}k", static_cast<double>(n) / 1000.0);
    }
    return fmt::format("{:.1f}M", static_cast<double>(n) / 1'000'000.0);
}

namespace {

std::uint64_t u64(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) {
        return 0;
    }
    const double v = it->get<double>();
    return v > 0.0 ? static_cast<std::uint64_t>(v) : 0;
}

int rank(const std::string& role) { return isOrchestratorRole(role) ? 0 : role == "art" ? 1 : role == "engine" ? 2 : 3; }

std::string modelOf(const std::string& role, std::string_view orchestratorModel,
                    const std::map<std::string, std::string>& agentModels) {
    if (isOrchestratorRole(role)) {
        return std::string(orchestratorModel);
    }
    if (const auto m = agentModels.find(role); m != agentModels.end() && !m->second.empty()) {
        return m->second;
    }
    for (const ai::AgentRole& r : ai::defaultAgentRoles()) {
        if (r.name == role) {
            return r.model;
        }
    }
    return {};
}

} // namespace

std::vector<AgentUsage> agentUsage(const nlohmann::json& byAgent, std::string_view orchestratorModel,
                                   const std::map<std::string, std::string>& agentModels) {
    std::vector<AgentUsage> out;
    if (!byAgent.is_object()) {
        return out;
    }
    for (const auto& [role, v] : byAgent.items()) {
        if (!v.is_object()) {
            continue;
        }
        AgentUsage u;
        u.role = role;
        u.label = agentLabel(role);
        u.model = modelOf(role, orchestratorModel, agentModels);
        if (const auto t = v.find("tokens"); t != v.end() && t->is_object()) {
            u.in = u64(*t, "in") + u64(*t, "cacheWrite");
            u.outShared = t->value("outShared", false);
            u.out = u64(*t, "out");
            u.cached = u64(*t, "cached");
        }
        u.toolCalls = static_cast<int>(u64(v, "toolCalls"));
        if (const auto s = v.find("seconds"); s != v.end() && s->is_number()) {
            u.seconds = s->get<double>();
        }
        out.push_back(std::move(u));
    }
    std::stable_sort(out.begin(), out.end(), [](const AgentUsage& a, const AgentUsage& b) { return rank(a.role) < rank(b.role); });
    return out;
}

std::optional<double> WeeklyReading::share() const {
    if (!before || !after) {
        return std::nullopt;
    }
    return std::max(0.0, (*after - *before) * 100.0);
}

std::string weeklyShareText(const WeeklyReading& weekly) {
    const std::optional<double> s = weekly.share();
    if (!s) {
        return {};
    }
    if (*s < 0.05) {
        return "less than 0.1% of the weekly limit";
    }
    return fmt::format("about {:.1f}% of the weekly limit", *s);
}

UsageSummary usageSummary(const nlohmann::json& byAgent, double seconds, std::string_view account,
                          const WeeklyReading& weekly, std::string_view orchestratorModel,
                          const std::map<std::string, std::string>& agentModels, std::string_view reporter) {
    UsageSummary s;
    if (seconds >= 0.0) {
        s.heading = seconds < 60.0 ? durationText(seconds) : fmt::format("{} min", static_cast<int>(std::lround(seconds / 60.0)));
    }
    if (!account.empty()) {
        s.heading += (s.heading.empty() ? "" : ", ") + std::string(account);
    }
    std::uint64_t total = 0;
    for (const AgentUsage& u : agentUsage(byAgent, orchestratorModel, agentModels)) {
        total += u.in + u.out;
        UsageRowText r;
        r.agent = u.label;
        r.model = u.model;
        r.tokens = fmt::format("{} in \xc2\xb7 {}{} out", compactCount(u.in), u.outShared ? "about " : "", compactCount(u.out));
        if (u.cached > 0) {
            r.cache = fmt::format("(cache {})", compactCount(u.cached));
        }
        s.rows.push_back(std::move(r));
    }
    if (total > 0) {
        s.total = tokensText(total);
    }
    if (s.rows.empty()) {
        s.note = "No usage was reported for this iteration.";
    }
    if (weekly.before && weekly.after) {
        s.weekly = fmt::format("Weekly limit: {:.1f}% -> {:.1f}% across this iteration (from {}'s reports)",
                               *weekly.before * 100.0, *weekly.after * 100.0, reporter);
    }
    return s;
}

} // namespace avgen::ui::workspace
