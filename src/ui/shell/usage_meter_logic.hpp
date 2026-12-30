#pragma once

// The project bar's usage meter (ADR-2360; C0.3; the Claude accounts plan, sections 6 and 14): what the active
// account's last `rate_limit_event` said, beside the account menu. Words and tone only, with no ImGui, so the CPU
// suite checks them; the shell draws it (shell.cpp).
//
// Every number is Claude Code's own (`utilization`, `resetsAt`, `status`, `rateLimitType`), read through the Create
// workspace's adapter (`create_claude.hpp`) from the control plane or the account's usage file. Nothing is estimated:
// with no report yet the meter says so.

#include "ui/shell/account_menu_logic.hpp"
#include "ui/workspace/create_claude.hpp"

#include <chrono>
#include <optional>
#include <string>

namespace avgen::ui::shell {

struct UsageMeter {
    bool shown = false;      // false: nothing drawn (no seam in this build, no active account, or manual-only)
    std::string text;        // "Weekly 62%", "Limit reached", "Usage"
    std::string tooltip;     // the window, the reset and when it was seen
    float fraction = -1.0f;  // 0..1 for the bar; < 0: no bar (no utilization reported)
    AccountTone tone = AccountTone::Muted;
};

// `bound`: the build has the seam; `account`: the active account's id ("" none) and its label.
[[nodiscard]] UsageMeter usageMeterFrom(bool bound, const std::string& account, const std::string& label,
                                        const std::optional<workspace::claude::Usage>& usage,
                                        std::chrono::system_clock::time_point now, bool manualOnly,
                                        const std::string& program = "Claude Code"); // what reports it (ADR-3400)

} // namespace avgen::ui::shell
