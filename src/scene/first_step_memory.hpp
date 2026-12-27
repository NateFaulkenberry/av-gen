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
        float leaves = 0.0f; // how long before that it is already rolling off the ground
    };
    std::array<Leg, 2> legs;
    std::vector<std::array<Swing, 2>> swings; // by player state; empty lengths for a state that is no walk
    [[nodiscard]] bool steps(int state) const {
        return state >= 0 && static_cast<std::size_t>(state) < swings.size() &&
               (swings[static_cast<std::size_t>(state)][0].length > 0.0f || swings[static_cast<std::size_t>(state)][1].length > 0.0f);
    }
    [[nodiscard]] bool usable() const { return legs[0].foot >= 0 && legs[1].foot >= 0 && !swings.empty(); }
};

// Where the feet stood when the walk began, taken in the frame it begins, and how far off the planted one is when it is lifted,
// taken in that frame. What is drawn follows from them, the clip's clock and where the body is.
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
    // The planted foot, once the clip lifts it: how far it stood from where the clip has it. It goes the clip's way from there.
    std::array<bool, 2> lifted{};
    std::array<glm::vec3, 2> off{};
};

} // namespace avgen::scene
