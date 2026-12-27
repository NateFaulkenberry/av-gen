#pragma once

// The Perform controller (ADR-2407; Studio UI overhaul plan Phase F, piece F-1).
//
// Until now nothing called `LocalHost::setPerformanceMode`, so "performance" was a show reason no one could raise.
// This is the one place that does. It belongs to Studio's person, never to the assistant:
//
//   * `enter` / `leave` write the host's flag and mirror it into `store.show.performanceMode` in the same call;
//   * `sync` (once a frame) re-reads the host, so the store can never disagree with it for longer than a frame, whoever
//     else touched the host;
//   * `request` is the entry for anything that arrives with a client kind (the setter ADR-2176 proposes, a future
//     tool): it refuses every kind `api::maySetPerformanceMode` refuses, the assistant's included.
//
// It does not run the Go-live gate (ui/studio/go_live_gate.hpp) and does not change the workspace: the gate decides
// whether to enter, the shell moves to Perform. Turning the mode on is the last step of a go-live; the gate has already
// handled saving, the agent task and the view (RF4: the gate runs before the mode turns on).

#include "api/session.hpp"
#include "ui/studio/store.hpp"

namespace avgen::app {

class PerformController {
public:
    PerformController(api::LocalHost& host, ui::studio::StudioStore& store);

    // Turns performance mode on. Returns the mode after the call (true). Idempotent.
    bool enter();
    // Turns it off. A show that an open output or a share keeps alive stays active: the host's `showState` still says
    // so ("SHOW · output"), which is the point of RF5. Playback stops and the playhead returns to the start (an open
    // output then shows that frame); nothing is marked unsaved.
    void leave();
    [[nodiscard]] bool active() const { return host_->performanceMode(); }

    // Per frame: the store follows the host. Returns true when the store changed. A mode that went off stops the
    // transport here.
    bool sync();

    // A request from a session of `kind`. Only the person's Studio session may set it; everything else is refused and
    // leaves host and store as they were. Returns whether the request was honoured.
    bool request(api::ClientKind kind, bool on);

private:
    api::LocalHost* host_;
    ui::studio::StudioStore* store_;
};

} // namespace avgen::app
