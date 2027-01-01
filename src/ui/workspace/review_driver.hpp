#pragma once

// Runs the review set's renders (C1): asks `ReviewPlanner` (review_set_logic.hpp) what is due and does it through the
// operator session, the same `render.capture` path Render uses. One `sequence.get_state` read when the project has no
// moments yet, then one `render.capture` per moment (`history: seek`) for each iteration that finished this run. The
// journal gets the review set and one `review` record per iteration; the rail finds the images by `output.list`.
//
// UI thread. Not ImGui; the CPU suite covers the planner, not this wiring (a render needs the GPU).

#include "ui/workspace/create_logic.hpp"

#include <memory>

namespace avgen::ui::session {
class SessionClient;
} // namespace avgen::ui::session

namespace avgen::ui::workspace {

class ReviewDriver {
public:
    // Every frame. Does nothing while a step is in flight, a show runs, or nothing is due.
    void tick(CreateModel& model, session::SessionClient& client, studio::StudioStore& store,
              std::chrono::system_clock::time_point now, int projectWidth = 0);
    // What the planner needs to know now.
    [[nodiscard]] static ReviewFacts factsOf(const studio::StudioStore& store);
};

} // namespace avgen::ui::workspace
