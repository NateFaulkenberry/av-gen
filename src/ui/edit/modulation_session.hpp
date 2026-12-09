#pragma once

// The Modulation tab's Session halves, ImGui-free (ADR-2433; plan Phase E, E-6).
//
//   DepthGesture   one open drag on one route's depth, bound to a `GestureTransaction` (ADR-2406): press opens
//                  "Depth: <route>", drag sends the latest value once per frame, release commits ONE history entry, Esc
//                  puts the before value back and commits nothing (the sink drops an empty command)
//   RouteWrites    create, edit in place and remove: one tool call each, one history entry each; the call's own refusal or warning is
//                  the notice the page shows
//
// The gates are the caller's (`availability.gate(...)`: the engine's answers plus the live overlay), so a show, a task
// holding the writer and a denied session read the same here as on every other control. A refused write is never queued.
//
// UI thread only.

#include "ui/edit/modulation_logic.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/session_client.hpp"

#include <chrono>
#include <memory>
#include <string>

namespace avgen::ui::edit {

// A depth drag needs `transaction.begin` and `modulation.set_depth`: the worst gate of the two.
[[nodiscard]] session::Gate depthGate(const session::AvailabilityCache& availability);
[[nodiscard]] session::Gate createGate(const session::AvailabilityCache& availability);
[[nodiscard]] session::Gate removeGate(const session::AvailabilityCache& availability);
[[nodiscard]] session::Gate editGate(const session::AvailabilityCache& availability); // modulation.set_route (ADR-2434)

class DepthGesture {
public:
    using Clock = std::chrono::steady_clock;
    enum class Phase : std::uint8_t { Idle, Dragging, Refused };

    explicit DepthGesture(session::SessionClient& client) : client_(&client) {}
    ~DepthGesture() = default; // an open gesture is rolled back by the transaction's own destructor

    // Press on route `index`. False when refused (the notice says why).
    bool press(const session::Gate& gate, const RouteRow& row, Clock::time_point now);
    void drag(double amount);
    // Release: one history entry when the value moved. True when committed.
    bool release(Clock::time_point now);
    // Esc: nothing committed.
    void cancel();
    // Once a frame while the row is drawn: notices that the session refused a drag's values.
    void poll(Clock::time_point now);

    [[nodiscard]] Phase phase() const { return phase_; }
    [[nodiscard]] bool active() const { return phase_ != Phase::Idle; }
    [[nodiscard]] int index() const { return index_; }
    [[nodiscard]] double latest() const { return latest_; }
    // The depth the row must show while a press or its writes are refused, else null.
    [[nodiscard]] const double* snapBack() const { return phase_ == Phase::Refused || writesRefused_ ? &before_ : nullptr; }
    [[nodiscard]] const std::string* notice(Clock::time_point now) const;

private:
    void refuse(std::string text, Clock::time_point now);
    void finish();

    session::SessionClient* client_;
    std::unique_ptr<session::GestureTransaction> gesture_;
    Phase phase_ = Phase::Idle;
    int index_ = -1;
    std::string label_;
    double before_ = 0.0;
    double latest_ = 0.0;
    bool writesRefused_ = false;
    std::string notice_;
    Clock::time_point noticeAt_{};
};

class RouteWrites {
public:
    using Clock = std::chrono::steady_clock;
    explicit RouteWrites(session::SessionClient& client) : client_(&client) {}

    // False when refused by the gate or still waiting on the last write (one at a time).
    bool create(const session::Gate& gate, const RouteDraft& draft, Clock::time_point now);
    bool remove(const session::Gate& gate, const RouteRow& row, Clock::time_point now);
    // The route changed in place: `modulation.set_route`, one entry. False when nothing changed (the notice says so).
    bool edit(const session::Gate& gate, const RouteRow& before, const RouteDraft& now, Clock::time_point when);
    // The route's on/off switch: `modulation.set_depth {enabled}`, one entry.
    bool setEnabled(const session::Gate& gate, const RouteRow& row, bool enabled, Clock::time_point now);
    // Once a frame: settles the call that finished.
    void poll(Clock::time_point now);

    [[nodiscard]] bool busy() const { return call_.valid() && !call_.done(); }
    // The one-line outcome while it lives: what was made or removed, a warning on it, or why it was refused.
    [[nodiscard]] const std::string* notice(Clock::time_point now) const;
    [[nodiscard]] bool noticeIsError() const { return error_; }
    // True once after a create succeeded (the form clears itself).
    [[nodiscard]] bool takeCreated() {
        const bool c = created_;
        created_ = false;
        return c;
    }
    // True once after an edit succeeded (the form closes).
    [[nodiscard]] bool takeEdited() {
        const bool c = edited_;
        edited_ = false;
        return c;
    }
    void clear() {
        notice_.clear();
        created_ = false;
        edited_ = false;
    }

private:
    void say(std::string text, bool error, Clock::time_point now);

    session::SessionClient* client_;
    session::CallHandle call_;
    enum class Kind : std::uint8_t { None, Create, Remove, Toggle, Edit } kind_ = Kind::None;
    std::string subject_;
    std::string notice_;
    bool error_ = false;
    bool created_ = false;
    bool edited_ = false;
    Clock::time_point noticeAt_{};
};

} // namespace avgen::ui::edit
