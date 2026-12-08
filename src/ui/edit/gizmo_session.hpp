#pragma once

// The viewport gizmo's Session half, ImGui-free (ADR-2423; plan Phase E, E-4).
//
// A gizmo drag is ONE `GestureTransaction`, the same shape as a property row's (kit::RowGesture):
//
//   press    press()      the gate (`transaction.begin`, `scene.set_node_transform`, `parameter.set`) then
//                         transaction.begin "Move <name>"; refused: nothing opens and the notice says why
//   drag     write(...)   the latest value per target, a node, a light's position, a camera's position and target;
//                         at most one call per target per frame, sent at the client's next beginFrame
//   release  release()    one history entry, authored by the operator session ("You")
//   Esc      cancel()     the values from the press go back through the same transaction and the commit then holds no
//                         change, which the history sink drops: no whole-document rollback (plan RE3)
//
// There is no other write path for a gizmo drag: the world editor holds no engine write of its own for it. A drag
// refused at the press never starts, so nothing moves and nothing snaps back. A drag whose values are refused midway
// (the show started, an agent took the writer) says so, and the world editor stops the drag.
//
// UI thread only.

#include "ui/session/availability.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/session_client.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <string>

namespace avgen::ui::edit {

class GizmoSession {
public:
    using Clock = std::chrono::steady_clock;
    enum class Phase : std::uint8_t { Idle, Dragging, Refused };

    GizmoSession(session::SessionClient& client, const session::AvailabilityCache& availability)
        : client_(&client), availability_(&availability) {}
    ~GizmoSession();

    // Press. False when refused (the notice is set, `phase()` is Refused and the caller must not start the drag).
    bool press(std::string label, Clock::time_point now);
    // Drag: the latest arguments for `target` (one key per thing written: "node:<name>", a parameter path). `before` is
    // what the same call would send to put the thing back as it was at the press; the first one given per target stands.
    void write(const session::ToolId& tool, nlohmann::json args, nlohmann::json before, std::string target);
    // Release: one history entry when something moved. True when committed.
    bool release(Clock::time_point now);
    // Esc, or the drag was dropped (a camera move, a workspace change): the press values go back and nothing is committed.
    void cancel();
    // The project changed under the drag: let go without writing anything.
    void abandon() { finish(); }
    // Once a frame: notices that a value of the drag was refused. True while the drag's writes are being refused.
    bool poll(Clock::time_point now);

    [[nodiscard]] Phase phase() const { return phase_; }
    [[nodiscard]] bool dragging() const { return phase_ == Phase::Dragging; }
    // The one-line refusal notice while it lives, else null.
    [[nodiscard]] const std::string* notice(Clock::time_point now) const;
    void clearNotice() { notice_.clear(); }

private:
    struct Target {
        session::ToolId tool;
        nlohmann::json before;
    };
    void finish();

    session::SessionClient* client_;
    const session::AvailabilityCache* availability_;
    std::unique_ptr<session::GestureTransaction> gesture_;
    Phase phase_ = Phase::Idle;
    std::string label_;
    std::map<std::string, Target> targets_;
    std::string notice_;
    bool writesRefused_ = false;
    Clock::time_point noticeAt_{};
};

} // namespace avgen::ui::edit
