#pragma once

// The first step of a walk (ADR-3253). A walk clip opens with one foot planted and the other already in the air, and a
// character that stands has both on the ground: blended, both slide along with the body. Here the planted one stays where it
// stood until the clip lifts it, and the other is lifted from where it stood and put down where the clip puts it down.
// Everything after that is the clip's.

#include "scene/animation.hpp"
#include "scene/first_step_memory.hpp"
#include "scene/skeleton.hpp"

#include <glm/glm.hpp>

#include <span>
#include <string>
#include <vector>

namespace avgen::scene {

// The two legs that end in `feet`, and when each of `states` lifts them. Not usable on a skeleton that has not two feet with a
// hip and a knee above them.
[[nodiscard]] FirstStep findFirstStep(const Skeleton& skeleton, const std::vector<AnimationClip>& clips,
                                      const std::vector<AnimationState>& states, std::span<const std::string> feet,
                                      std::span<const std::string> walks);

// Whether `now` is a moment `memory` has yet to take something from: a walk begins, or its planted foot is lifted. A seek poses
// those steps and no others.
[[nodiscard]] bool firstStepRemembers(const FirstStep& step, const FirstStepMemory& memory, const std::vector<AnimationClip>& clips,
                                      const AnimationPlayer& player, double now);

// Moves the legs of `pose`. `world` places the model's space in the world.
void applyFirstStep(const FirstStep& step, FirstStepMemory& memory, const Skeleton& skeleton, const std::vector<AnimationClip>& clips,
                    const AnimationPlayer& player, double now, const glm::mat4& world, Pose& pose, std::vector<glm::mat4>& scratch);

} // namespace avgen::scene
