#pragma once

// The three refusal kinds, one look everywhere (ADR-2263; plan sections 5.7 and 8 rule 6, A4 section 5.3).
//
// `gateFor` is pure. It maps the engine's own three answers for a tool (supported, permitted, available: the
// `session.info` capability answers), a BUSY the tool returned since the last info tick, and the show gate (the
// tool's catalogue tier, availability.cpp) to one of five states:
//
//   Hidden    not supported by this build: the control is not drawn
//   Locked    not permitted for this session: drawn disabled with a lock and `deniedReason`
//   Disabled  not available now: drawn disabled with `unavailableReason` and when to try again
//   Busy      valid, but not now (a live show, a refused BUSY): drawn disabled with the reason
//   Enabled
//
// A control that needs several tools takes the worst of their gates (`combine`). A refused call is never re-queued.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace avgen::ui::session {

// Ordered worst first, so `combine` is a minimum.
enum class GateState : std::uint8_t { Hidden, Locked, Disabled, Busy, Enabled };
[[nodiscard]] const char* gateStateName(GateState s);

struct Gate {
    GateState state = GateState::Enabled;
    std::string reason; // why not (empty when Enabled)
    std::string retry;  // "try again when ..." (Disabled and Busy), may be empty

    [[nodiscard]] bool enabled() const { return state == GateState::Enabled; }
    [[nodiscard]] bool visible() const { return state != GateState::Hidden; }
    friend bool operator==(const Gate&, const Gate&) = default;

    [[nodiscard]] static Gate ok() { return {}; }
};

// The engine's three answers for one tool (`api::ToolAvailability`, as session.info reports them).
struct ToolFacts {
    bool supported = true;
    bool available = true;
    bool permitted = true;
    std::string unavailableReason;
    std::string deniedReason;
};

// A BUSY refusal the tool returned after it was shown available: the race. Shown as Busy until the next info tick.
struct BusyMark {
    std::string reason;
    std::string retry;
};

[[nodiscard]] Gate gateFor(const ToolFacts& facts, const std::optional<BusyMark>& lastBusy = std::nullopt,
                           const std::optional<Gate>& show = std::nullopt);

// The worst of several gates (the first of the worst kind keeps its reason). An empty list is Enabled.
[[nodiscard]] Gate combine(std::span<const Gate> gates);

} // namespace avgen::ui::session
