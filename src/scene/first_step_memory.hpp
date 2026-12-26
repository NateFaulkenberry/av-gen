#pragma once

// What the first step of a walk needs to know and to remember (ADR-3253). The step itself is `scene/first_step.hpp`.

#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <vector>

namespace avgen::scene {

struct FirstStep {
    struct Leg {
        int hip = -1;
        int knee = -1;
        int foot = -1;
        glm::vec3 ball{0.0f}; // the ball of the foot, in the foot joint's own frame
    };
    // When a clip has a foot in the air: from which of its seconds, and for how long. No length: it never lifts it.
    struct Swing {
        float from = 0.0f;
        float length = 0.0f;
    };
    std::array<Leg, 2> legs;
    std::vector<std::array<Swing, 2>> swings; // by player state; empty lengths for a state that is no walk
    [[nodiscard]] bool steps(int state) const {
        return state >= 0 && static_cast<std::size_t>(state) < swings.size() &&
               (swings[static_cast<std::size_t>(state)][0].length > 0.0f || swings[static_cast<std::size_t>(state)][1].length > 0.0f);
    }
    [[nodiscard]] bool usable() const { return legs[0].foot >= 0 && legs[1].foot >= 0 && !swings.empty(); }
};

// Where the feet stood when the walk began. It is taken once, in the frame the walk begins, and never changes after; what is
// drawn follows from it, the clip's clock and where the body is.
struct FirstStepMemory {
    bool on = false;
    bool done = false;   // both feet have stepped
    double since = 0.0;  // the second the walk began
    int state = -1;
    double entry = 0.0;  // the clip second it began at
    glm::vec3 heading{0.0f, 0.0f, 1.0f};
    std::array<glm::vec3, 2> ankle{};
    std::array<glm::vec3, 2> ball{};
    std::array<float, 2> stretch{}; // how straight each leg stood, 0..1
};

} // namespace avgen::scene
