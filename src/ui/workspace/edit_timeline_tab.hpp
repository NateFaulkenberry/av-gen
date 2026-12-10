#pragma once

// The Edit workspace's Timeline tab (ADR-2428; plan Phase E, E-8): Timeline-lite.
//
//   [Marker name] [Section|Cue] [+ Marker at playhead]  [Shot name] [length] [+ Shot at playhead]  [parameter] [+ Key]
//   ruler: shots as blocks, markers as lines, keys as dots, the playhead; a click seeks
//   [Shots] [Markers] [Keys]: each a table with the item's time (click to seek), its fields, and Go to / Remove
//
// Moving and deleting a key are `sequencer.move_key` / `sequencer.delete_key` (one call, one entry; ADR-2408); a shot's
// name, start and length, and removing a shot or a marker, are `document.patch` on the project's `sequence` block
// (ADR-2397; one gesture, one entry). A track the installed sequence owns is shown read-only: the sequence replaces its
// keys when it is installed again. Every control carries its tool's gate: during a show the tools tiered Paused or Never
// are disabled with the catalogue's reason.

#include "ui/edit/document_edit.hpp"
#include "ui/edit/field_edit.hpp"
#include "ui/edit/timeline_logic.hpp"
#include "ui/workspace/edit_tab_env.hpp"

#include <chrono>
#include <string>

namespace avgen::ui::workspace {

class TimelineTab {
public:
    using Clock = std::chrono::steady_clock;
    explicit TimelineTab(TabEnv env);

    void draw(Clock::time_point now, double pieceDuration);
    void reset();
    // Brings one list to the front: "shots", "markers" or "keys" (a capture asks; the tab otherwise remembers its own).
    void showList(const std::string& name) { wantedList_ = name == "markers" ? 1 : name == "keys" ? 2 : 0; }

    [[nodiscard]] const edit::TimelineView& view() const { return view_; }

private:
    void readAll();
    void drawAdd(Clock::time_point now);
    void drawRuler(Clock::time_point now);
    void drawShots(Clock::time_point now);
    void drawMarkers(Clock::time_point now);
    void drawKeys(Clock::time_point now);
    void patch(const std::string& label, nlohmann::json ops, Clock::time_point now);
    void single(const std::string& label, const session::ToolId& tool, nlohmann::json args, Clock::time_point now);
    bool field(const std::string& id, const char* format, double current, double speed, double lo, double hi, bool enabled,
               const session::Gate& gate, Clock::time_point now, double& committed);

    TabEnv env_;
    edit::DocumentEditor editor_;
    edit::FieldEdit fields_;
    LineNote note_;
    Parsed<edit::TimelineView> parsed_;               // shots and markers (the document)
    Parsed<std::vector<edit::TrackRow>> tracksParsed_; // key times (`sequencer.get_state {keys}`)
    edit::TimelineView sequence_;
    std::vector<edit::TrackRow> tracks_;
    edit::TimelineView view_;
    int wantedList_ = -1;
    double playhead_ = 0.0;
    double duration_ = 0.0;

    char markerName_[64] = {};
    int markerKind_ = 0;
    char shotName_[64] = {};
    float shotLength_ = 8.0f;
    char keyTarget_[160] = {};
    std::string keyTargetFor_;
};

} // namespace avgen::ui::workspace
