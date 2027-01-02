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
    // The window shown: the one the report names, unless the weekly one is what is warning or refusing. A window whose
    // reset has passed has no share any more: the other one is shown, if it still holds.
    const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
    const auto past = [seconds](const std::optional<double>& resetsAt) { return resetsAt && *resetsAt <= seconds; };
    const auto live = [&](const std::optional<ai::UsageWindow>& w) { return w && !past(w->resetsAt); };
    std::string type = usage->rateLimitType;
    std::string status = usage->status;
    std::optional<double> used = usage->utilization;
    std::optional<double> resetsAt = usage->resetsAt;
    const auto show = [&](const char* name, const ai::UsageWindow& w) {
        type = name;
        status = w.status;
        used = w.utilization;
        resetsAt = w.resetsAt;
    };
    const bool windows = usage->fiveHour || usage->sevenDay; // Claude Code's reports; Antigravity's have none
    if (live(usage->sevenDay) && !type.starts_with("seven_day") &&
        (usage->sevenDay->status == "rejected" ||
         (usage->sevenDay->status == "allowed_warning" && status != "rejected"))) {
        show("seven_day", *usage->sevenDay);
    }
    if (windows && past(resetsAt)) {
        if (!type.starts_with("seven_day") && live(usage->sevenDay) && usage->sevenDay->utilization) {
            show("seven_day", *usage->sevenDay);
        } else if (type != "five_hour" && live(usage->fiveHour) && usage->fiveHour->utilization) {
            show("five_hour", *usage->fiveHour);
        } else {
            m.text = "Usage";
            m.tooltip = fmt::format("{}: its {} has reset since {} last reported it.", who, workspace::limitName(type),
                                    program);
            return m;
        }
    }
    const std::string window = workspace::limitName(type);
    const std::string short_ = type.starts_with("seven_day")   ? "Weekly"
                               : type.starts_with("five_hour") ? "5-hour"
                                                               : "Usage";
    const std::string reset = resetsAt ? workspace::resetText(*resetsAt, now) : std::string{};
    if (used) {
        m.fraction = static_cast<float>(std::clamp(*used, 0.0, 1.0));
    }
    if (status == "rejected") {
        m.text = "Limit reached";
        m.tone = AccountTone::Error;
        m.fraction = m.fraction < 0.0f ? 1.0f : m.fraction;
    } else if (m.fraction >= 0.0f) {
        m.text = fmt::format("{} {}%", short_, static_cast<int>(std::lround(m.fraction * 100.0f)));
        m.tone = status == "allowed_warning" || m.fraction >= 0.8f ? AccountTone::Warning : AccountTone::Good;
    } else {
        m.text = status == "allowed_warning" ? short_ + ": near the limit" : short_ + ": OK";
        m.tone = status == "allowed_warning" ? AccountTone::Warning : AccountTone::Good;
    }
    // The other window, under the shown one.
    std::string also;
    const bool weeklyShown = type.starts_with("seven_day");
    const std::optional<ai::UsageWindow>& other = weeklyShown ? usage->fiveHour : usage->sevenDay;
    if (live(other) && other->utilization) {
        also = fmt::format("\n{}% of its {} used", std::lround(*other->utilization * 100.0),
                           workspace::limitName(weeklyShown ? "five_hour" : "seven_day"));
        if (other->resetsAt) {
            also += " (resets " + workspace::resetText(*other->resetsAt, now) + ")";
        }
    }
    m.tooltip = fmt::format("{}: {}{}{}{}", who,
                            status == "rejected" ? "reached its " + window
                            : m.fraction >= 0.0f ? fmt::format("{}% of its {} used", std::lround(m.fraction * 100.0f), window)
                                                 : "within its " + window,
                            reset.empty() ? std::string{} : " (resets " + reset + ")",
                            also,
                            usage->seenAt.empty() ? std::string{} : "\nAs " + program + " last reported it, " +
                                                                        workspace::relativeTime(usage->seenAt, now) + ".");
    return m;
}

} // namespace avgen::ui::shell
