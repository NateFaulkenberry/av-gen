#pragma once

// The flash limit (ADR-3462): lightning never flashes more than twice in any second, however many strikes
// a scene, a piece of music or a macro asks for.
//
// A FLASH is a stroke at full strength: the channel, the light it throws, its shadows and the sky rise and
// fall together. The limit is a rule about the scene, not about one effect, so every stroke of every
// Lightning is put in one list, and each gets a strength:
//   * 1 for a flash, and for a stroke that lands with one, within a sixtieth of a second (the two are one flash);
//   * a small share of it for any other, so small that all of them together stay under a tenth of a flash,
//     which is not seen as one. The strength scales the bolt and its light alike, so neither is ever there
//     without the other.
//
// **A pure function of the stroke times**, with no state: a scrub, a play and an offline render agree. What a
// stroke gets depends only on strokes before it, so live input, where the next one is not known, agrees too.
// Taking a stroke when fewer than two were taken in the last second needs to know which were taken, back to
// the start of the piece; so time is cut into blocks of four seconds, and in the last second of each a stroke
// is taken only if fewer than two strokes of ANY strength came in the second before it. That needs no
// knowledge of what was taken, and the next block starts from it.

#include "world/effects/effect_timing.hpp"

#include <span>
#include <vector>

namespace avgen::world {

struct EffectInstance;

// More than a second, so that a film's frames, which see a peak up to a frame late, hold to the second too.
inline constexpr double kFlashWindowSeconds = 1.05;
inline constexpr int kMaxFlashesPerWindow = 2;
inline constexpr double kFlashBlockSeconds = 4.0;
// How long a flash stays at its peak. A film of 24 frames a second or more always has a frame of it.
inline constexpr double kFlashHoldSeconds = 1.0 / 24.0;
// A stroke this soon after a flash is part of it, and no other flash comes before the gap has passed: closer
// than that, the light has not fallen yet, and every stroke on top of it would show as one more flicker.
inline constexpr double kFlashMergeSeconds = 1.0 / 60.0;
inline constexpr double kFlashGapSeconds = 0.1;
// How far back of the earliest stroke whose strength is wanted the list must reach.
inline constexpr double kFlashLookbackSeconds = kFlashBlockSeconds + 2.0 * kFlashWindowSeconds;
// All the strokes that are not flashes, together, as a share of one.
inline constexpr float kSoftFlash = 0.09f;

struct FlashSchedule {
    std::vector<double> strokes;  // ascending
    std::vector<float> strengths; // one each
    // The strength of the stroke at exactly `t`; kSoftFlash for a time that is not in the list.
    [[nodiscard]] float strengthAt(double t) const;
};

// Sorts `strokes`, drops repeats, and fills `strengths`.
void limitFlashes(FlashSchedule& schedule);

// Every stroke of every Lightning in `effects` that can still be seen at `ctx.seconds`, and their strengths.
// Defined with the type (kinds/lightning_effect.cpp).
void scheduleLightning(std::span<const EffectInstance> effects, const EffectContext& ctx, FlashSchedule& out);

// How far back the events of one Lightning must still be known for that (what an owner's history must hold when
// a Proximity trigger fires it).
[[nodiscard]] double lightningLookbackSeconds(const EffectInstance& effect);

// `ctx` with the scene's flash schedule in it, for the builders that draw and light the effects. The schedule
// is kept per thread and lasts until the next call.
[[nodiscard]] EffectContext withFlashSchedule(std::span<const EffectInstance> effects, const EffectContext& ctx);

} // namespace avgen::world
