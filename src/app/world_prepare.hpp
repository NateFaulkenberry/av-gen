#pragma once

// ADR-3452: when the window prepares a world it has not drawn yet, how much of a frame it spends on it, and whether the
// world waits for it. Home, Overview and Create show no viewport and an unwatched world is not drawn (ADR-3063), so
// without this the first frame of Inspect or Advanced did the whole texture upload in one stall.

#include <chrono>

namespace avgen::app {

struct WorldPrepareFacts {
    bool prepared = true;  // nothing left to do for the scene as it is now
    bool watched = false;  // a canvas, an output or a share shows the world this frame
    bool drawn = false;    // this scene has been drawn before, so there is a picture of it and an edit is not a first view
    bool returning = false; // the world was not drawn last frame
    bool live = false;     // a show, an output, the projector or a share: the audience's picture comes first
    bool suspended = false; // a render or a speed measurement has the GPU
    bool input = false;    // the person is typing, clicking or scrolling
    bool working = false;  // a render job or an agent's task is running
    bool capture = false;  // an automated capture, which grabs a fixed frame
};

struct WorldPreparePlan {
    bool prepare = false;               // do a piece of it this frame
    std::chrono::microseconds budget{}; // and for about this long
    bool holdWorld = false;             // the world is not drawn yet: the interface is, and stays live
};

inline constexpr std::chrono::microseconds kWorldPrepareAhead{4000};   // nobody is waiting for the world
inline constexpr std::chrono::microseconds kWorldPrepareWaiting{30000}; // the viewport is on screen without it
inline constexpr std::chrono::microseconds kWorldPrepareWaitingInput{8000}; // and the person is using the interface

[[nodiscard]] inline WorldPreparePlan planWorldPrepare(const WorldPrepareFacts& f) {
    WorldPreparePlan plan;
    if (f.prepared || f.live || f.suspended || f.capture) {
        return plan;
    }
    if (!f.watched) {
        // Ahead of time, and only when nothing else wants the frame.
        plan.prepare = !f.input && !f.working;
        plan.budget = plan.prepare ? kWorldPrepareAhead : std::chrono::microseconds{};
        return plan;
    }
    // Shown while it is unprepared: a first view or a return. An edit under the person's eyes is drawn as it always was.
    if (f.drawn && !f.returning) {
        return plan;
    }
    plan.prepare = true;
    plan.holdWorld = true;
    plan.budget = f.input ? kWorldPrepareWaitingInput : kWorldPrepareWaiting;
    return plan;
}

} // namespace avgen::app
