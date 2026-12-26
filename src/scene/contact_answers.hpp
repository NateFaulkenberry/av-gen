#pragma once
// What the scene shows of its contacts this frame (ADR-3238): the rules' answers, ready to draw. Worked out from the
// contact log and the second, so it is the same however the frame was reached. Empty changes nothing that is drawn.

#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

namespace avgen::scene {

struct ContactGlow {
    glm::vec3 at{0.0f};
    float radius = 0.5f;
    glm::vec3 radiance{0.0f};
};

// Specks thrown from one contact, `age` seconds ago: where each is follows from this alone.
struct ContactBurst {
    glm::vec3 at{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    glm::vec3 along{0.0f}; // the way whoever touched was going, a little of which the specks take with them
    glm::vec3 color{1.0f};
    float glow = 0.0f;
    float count = 0.0f;
    float size = 0.03f, speed = 1.0f, life = 1.0f, spread = 0.5f, fall = 1.0f;
    float age = 0.0f;
    float wide = 0.0f; // metres round `at` they start from: a plant lets go all over, a foot where it is
    bool lies = true;  // `at` is on a surface and `normal` is its own: nothing goes through it
    std::uint32_t seed = 0;
};

// Rings on water from one place. `strength` is as of the moment it was touched.
struct WaterContact {
    glm::vec3 position{0.0f};
    float radius = 1.0f;
    float strength = 0.0f;
    float life = 1.0f;
    float age = 0.0f;
};

// A print, a dent, a piece of a trail or a worn place, as it is this frame (ADR-3246).
struct ContactMark {
    glm::vec3 at{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f}; // of the ground it is in
    glm::vec2 along{0.0f, 1.0f};        // xz, the way whoever left it faced
    float length = 0.3f, width = 0.12f; // metres
    float depth = 0.0f, rim = 0.0f;     // metres
    float wet = 0.0f, stain = 0.0f, glow = 0.0f;
    glm::vec3 color{1.0f};
    std::uint32_t shape = 0;  // contact::MarkShape
    std::uint32_t storey = 0; // 1 for one that lies over or under others, as on a bridge
    float trodden = 0.0f, tread = 0.0f; // of worn ground: how much of it prints cover (0..1), and how long they are
};

struct ContactAnswers {
    std::vector<ContactGlow> glows;
    std::vector<ContactBurst> bursts;
    std::vector<WaterContact> ripples;
    std::vector<ContactMark> marks;
};

} // namespace avgen::scene
