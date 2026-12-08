#pragma once

// One explicit transaction per continuous gesture (ADR-2265; plan section 5.5, A4 section 5.6).
//
// Every continuous control (a slider drag, a gizmo drag, a colour wheel) is one `GestureTransaction`, so no panel
// writes its own:
//
//   press    begin()      transaction.begin {label}, inline
//   drag     set(...)     the latest value per target; at most ONE call per target per frame is sent, at the
//                         client's next beginFrame (the value the person sees after this frame), inside the
//                         transaction
//   release  commit()     sends any pending value, then transaction.commit: one undo entry, labelled
//   Esc      cancel()     transaction.rollback: nothing is committed and the project is as it was at press
//
// A gesture that is destroyed open is cancelled (focus loss, a panel closing mid-drag).
//
// With Studio's history sink installed on the operator session, the commit is one `EditHistory` entry in the one undo
// history the person and the agents share. Today the rollback point is the session's whole-document snapshot, which
// costs about 68 ms at press on a large scene. A gesture that writes named parameters only (a property row) opens a
// VALUES-scope transaction (ADR-2409, E40; ADR-2422): its rollback point is the bases of those parameters, so the
// press costs microseconds and the commit is still one undo entry.
//
// UI thread only. The calls are inline (`Route::Inline`): a gesture's begin, sets and commit must run in order, now.

#include "ui/session/session_client.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::session {

class GestureTransaction {
public:
    enum class State : std::uint8_t { Idle, Open, Committed, RolledBack, Refused };

    GestureTransaction(SessionClient& client, std::string label);
    // A values-scope gesture (ADR-2409): it may only `parameter.set` / `parameter.reset` the named `parameters`.
    GestureTransaction(SessionClient& client, std::string label, std::vector<std::string> parameters);
    ~GestureTransaction();
    GestureTransaction(const GestureTransaction&) = delete;
    GestureTransaction& operator=(const GestureTransaction&) = delete;

    // Press. False (state Refused, `error()` says why) when the session refused: another transaction is open on this
    // session, the session cannot roll back, or the call failed.
    bool begin();
    // Drag: records the latest arguments for `target` (one key per thing being changed: a parameter path, a node).
    // Nothing is sent until the client's next frame, or `commit`.
    void set(const ToolId& tool, nlohmann::json args, std::string target);
    // Release: the pending values, then commit. Returns the commit's envelope (refused when not open).
    api::CallResult commit();
    // Esc: roll back. Returns the rollback's envelope (refused when not open).
    api::CallResult cancel();

    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] bool open() const { return state_ == State::Open; }
    [[nodiscard]] const std::string& label() const { return label_; }
    [[nodiscard]] bool valuesScope() const { return !valuesOf_.empty(); }
    [[nodiscard]] const std::string& transactionId() const { return id_; }
    // The last refusal: begin's, a set's (the gesture stays open; the next value is tried), or commit's.
    [[nodiscard]] const std::optional<ai::ToolError>& error() const { return error_; }
    // Values sent inside the transaction so far.
    [[nodiscard]] std::size_t sent() const { return sent_; }

private:
    friend class SessionClient;
    void flushPending(); // the client's beginFrame
    void clientGone();

    struct Pending {
        ToolId tool;
        nlohmann::json args;
    };

    SessionClient* client_;
    std::string label_;
    std::vector<std::string> valuesOf_; // non-empty: scope "values" over these parameters
    State state_ = State::Idle;
    std::string id_;
    std::map<std::string, Pending> pending_;
    std::optional<ai::ToolError> error_;
    std::size_t sent_ = 0;
};

} // namespace avgen::ui::session
