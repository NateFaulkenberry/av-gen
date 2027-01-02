#pragma once

// The controls the project-document rows share (ADR-2462; plan Phase E, E-14): the camera's direction and spans in the
// Edit inspector and the Render workspace's codec, quality, supersample and AOVs.
//
// None of these is a registered parameter, so none can be a property row; each is written with
// `document.patch {document: "project"}` as the Audio and Timeline tabs write theirs: ONE history entry per edit, named
// for what changed, committed when a drag ends, Esc cancels, and a control the show or the writer refuses is drawn
// disabled with the catalogue's reason in its tooltip. UI thread only.

#include "ui/edit/document_edit.hpp"
#include "ui/edit/field_edit.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/session_client.hpp"
#include "ui/workspace/edit_tab_env.hpp"

#include <chrono>
#include <functional>
#include <string>

namespace avgen::ui::workspace {

class ProjectFields {
public:
    using Clock = std::chrono::steady_clock;
    ProjectFields(session::SessionClient& client, const session::AvailabilityCache& availability)
        : availability_(&availability), editor_(client) {}

    // The gate every project patch is drawn under: the transaction and the patch tool, the worst wins.
    [[nodiscard]] session::Gate gate() const;
    // One patch as one history entry; the outcome is the note's line.
    edit::EditOutcome patch(const std::string& label, nlohmann::json ops, Clock::time_point now);

    // A number that commits once when its drag or typing ends. Returns true when a value is due (in `committed`).
    bool number(const std::string& id, const char* format, double current, double speed, double lo, double hi, float width,
                const session::Gate& gate, Clock::time_point now, double& committed);
    // The same with the kit's slider, over the rest of the row.
    bool slider(const std::string& id, const char* format, double current, double lo, double hi, const session::Gate& gate,
                Clock::time_point now, double& committed);
    // A checkbox; true when it was clicked (the new state in `value`).
    bool checkbox(const std::string& id, const char* label, bool& value, const session::Gate& gate);
    // The last outcome, faded after a few seconds; draws nothing when there is none.
    void drawNote(Clock::time_point now, float indent = 0.0f); // indent applies only when a note is drawn

    void reset();

private:
    // `draw` draws the control over its value and says whether it moved.
    bool held(const std::string& id, double current, const session::Gate& gate, Clock::time_point now, double& committed,
              const std::function<bool(float&)>& draw);

    const session::AvailabilityCache* availability_;
    edit::DocumentEditor editor_;
    edit::FieldEdit fields_;
    LineNote note_;
};

} // namespace avgen::ui::workspace
