#include "ui/session/gates.hpp"

namespace avgen::ui::session {

const char* gateStateName(GateState s) {
    switch (s) {
    case GateState::Hidden: return "hidden";
    case GateState::Locked: return "locked";
    case GateState::Disabled: return "disabled";
    case GateState::Busy: return "busy";
    case GateState::Enabled: return "enabled";
    }
    return "enabled";
}

Gate gateFor(const ToolFacts& facts, const std::optional<BusyMark>& lastBusy, const std::optional<Gate>& overlay) {
    if (!facts.supported) {
        return Gate{GateState::Hidden, "not in this build", {}};
    }
    if (!facts.permitted) {
        return Gate{GateState::Locked, facts.deniedReason.empty() ? "not permitted in this session" : facts.deniedReason,
                    {}};
    }
    if (!facts.available) {
        return Gate{GateState::Disabled,
                    facts.unavailableReason.empty() ? "not available right now" : facts.unavailableReason, {}};
    }
    if (overlay && !overlay->enabled()) {
        return *overlay;
    }
    if (lastBusy) {
        return Gate{GateState::Busy, lastBusy->reason, lastBusy->retry};
    }
    return Gate::ok();
}

Gate combine(std::span<const Gate> gates) {
    Gate worst = Gate::ok();
    for (const Gate& g : gates) {
        if (static_cast<int>(g.state) < static_cast<int>(worst.state)) {
            worst = g;
        }
    }
    return worst;
}

} // namespace avgen::ui::session
