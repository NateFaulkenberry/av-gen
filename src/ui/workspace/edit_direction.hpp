#pragma once

// The camera's direction and shot spans, drawn under the Edit inspector's Camera section (ADR-2462; plan Phase E, E-14).
//
//   Direction   shot mode, the shot timing, the speed and view-swing limits, shots per subject, song freedom, seed
//   Shot spans  one row per span of the director's cut: start, end, travels, spotlights, the subject; add and remove
//
// The rows are `edit::directionRows()` and the spans are `cameraShotSpans`; the pointer table's `/autoDirector` and
// `/cameraShotSpans` land here. Every write is one `document.patch {project}` and one history entry (project_fields.hpp).

#include "ui/edit/direction_logic.hpp"
#include "ui/workspace/edit_tab_env.hpp"
#include "ui/workspace/project_fields.hpp"

#include <chrono>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

class DirectionSection {
public:
    using Clock = std::chrono::steady_clock;
    explicit DirectionSection(TabEnv env) : env_(std::move(env)), fields_(*env_.client, env_.store->availability) {}

    void draw(Clock::time_point now);
    void reset();

private:
    void drawDirection(Clock::time_point now);
    void drawSpans(Clock::time_point now);
    void drawLastCut(Clock::time_point now);
    void set(const edit::DirectionRow& row, const nlohmann::json& value, Clock::time_point now);

    TabEnv env_;
    ProjectFields fields_;
    Parsed<nlohmann::json> directionParsed_;
    Parsed<std::vector<edit::SpanRow>> spansParsed_;
    nlohmann::json direction_ = edit::directionDefaults();
    std::vector<edit::SpanRow> spans_;
    bool known_ = false;
    std::string lastRefusal_; // the engine's words for a value it would refuse
};

} // namespace avgen::ui::workspace
