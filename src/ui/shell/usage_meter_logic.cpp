#include "ui/shell/usage_meter_logic.hpp"

#include "ui/workspace/create_thread_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::shell {

UsageMeter usageMeterFrom(bool bound, const std::string& account, const std::string& label,
                          const std::optional<workspace::claude::Usage>& usage,
                          std::chrono::system_clock::time_point now, bool manualOnly, const std::string& program) {
    UsageMeter m;
    if (!bound || manualOnly || account.empty()) {
        return m;
    }
    m.shown = true;
    const std::string who = label.empty() ? std::string("This account") : label;
    if (!usage) {
        m.text = "Usage";
        m.tooltip = fmt::format("{}: no usage reported yet. {} reports it with each message.", who, program);
        return m;
    }
    std::string window = workspace::limitName(usage->rateLimitType);
    std::string short_ = usage->rateLimitType.starts_with("seven_day")   ? "Weekly"
                         : usage->rateLimitType.starts_with("five_hour") ? "5-hour"
                                                                         : "Usage";
    const std::string reset = usage->resetsAt ? workspace::resetText(*usage->resetsAt, now) : std::string{};
    if (usage->utilization) {
        m.fraction = static_cast<float>(std::clamp(*usage->utilization, 0.0, 1.0));
    }
    if (usage->status == "rejected") {
        m.text = "Limit reached";
        m.tone = AccountTone::Error;
        m.fraction = m.fraction < 0.0f ? 1.0f : m.fraction;
    } else if (m.fraction >= 0.0f) {
        m.text = fmt::format("{} {}%", short_, static_cast<int>(std::lround(m.fraction * 100.0f)));
        m.tone = usage->status == "allowed_warning" || m.fraction >= 0.8f ? AccountTone::Warning : AccountTone::Good;
    } else {
        m.text = usage->status == "allowed_warning" ? short_ + ": near the limit" : short_ + ": OK";
        m.tone = usage->status == "allowed_warning" ? AccountTone::Warning : AccountTone::Good;
    }
    m.tooltip = fmt::format("{}: {}{}{}", who,
                            usage->status == "rejected" ? "reached its " + window
                            : m.fraction >= 0.0f ? fmt::format("{}% of its {} used", std::lround(m.fraction * 100.0f), window)
                                                 : "within its " + window,
                            reset.empty() ? std::string{} : " (resets " + reset + ")",
                            usage->seenAt.empty() ? std::string{} : "\nAs " + program + " last reported it, " +
                                                                        workspace::relativeTime(usage->seenAt, now) + ".");
    return m;
}

} // namespace avgen::ui::shell
