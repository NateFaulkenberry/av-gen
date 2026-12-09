#pragma once

// One person's edit of the project document, as ONE history entry (ADR-2427; plan Phase E, E-7 and E-8).
//
// The Audio and Timeline tabs write through three kinds of call, and every one of them lands as a single entry in the
// one undo history (the edit system's sink on the operator session):
//
//   patch()    `document.patch {document: "project"}` (ADR-2397) inside a `GestureTransaction`: press opens the gesture,
//              the patch is the one write, release commits. A stem's gain, offset, role and label, the feeds, the tempo
//              override and anchor, a shot, a marker.
//   wrapped()  a session-class tool (`audio.import_stem`, `audio.remove_stem`, `asset.import_audio`) inside the same
//              gesture. These are not "mutating" to the session's own implicit transaction, so alone they leave no
//              entry; the explicit transaction's commit is measured by the edit capture (U-14) and does.
//   single()   one rebind tool (`sequence.add_marker`, `sequencer.move_key`, ...): the session's implicit transaction
//              makes it one entry. The call is deferred; `onDone` says how it ended.
//
// A refusal (a show, the writer, the session, the engine) changes nothing and reads as one line, the property row's.
// Nothing here knows about a show: the caller passes the gate its control already drew.
//
// UI thread only.

#include "ui/session/availability.hpp"
#include "ui/session/session_client.hpp"

#include <functional>
#include <string>

namespace avgen::ui::edit {

struct EditOutcome {
    bool ok = false;
    std::string say;                 // one line; empty on success
    nlohmann::json result;           // the tool's result on success (a wrapped or single call), else null
};

// The gate for an edit made through a gesture: `transaction.begin` and the tool that writes, the worst wins.
[[nodiscard]] session::Gate wrappedGate(const session::AvailabilityCache& availability, const session::ToolId& tool);

class DocumentEditor {
public:
    explicit DocumentEditor(session::SessionClient& client) : client_(&client) {}

    // `ops` is an RFC 6902 patch against `document.get {project}`. One entry labelled `label`.
    EditOutcome patch(const session::Gate& gate, const std::string& label, nlohmann::json ops);
    // A session tool inside its own transaction: one entry labelled `label`.
    EditOutcome wrapped(const session::Gate& gate, const std::string& label, const session::ToolId& tool, nlohmann::json args);
    // One rebind tool, deferred. False (and `say` set) when the gate refuses; `onDone` runs on the UI thread.
    bool single(const session::Gate& gate, const std::string& label, const session::ToolId& tool, nlohmann::json args,
                std::function<void(const EditOutcome&)> onDone);

    // The last outcome's line, for the tab's footer; cleared by `clear()`.
    [[nodiscard]] const std::string& say() const { return say_; }
    void clear() { say_.clear(); }

private:
    EditOutcome refused(const std::string& label, const session::Gate& gate);
    EditOutcome failed(const std::string& label, const std::optional<ai::ToolError>& error);

    session::SessionClient* client_;
    std::string say_;
};

} // namespace avgen::ui::edit
