#include "world/effects/flash_limit.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::world {

float FlashSchedule::strengthAt(double t) const {
    const auto at = std::lower_bound(strokes.begin(), strokes.end(), t);
    if (at == strokes.end() || *at != t) {
        return kSoftFlash;
    }
    return strengths[static_cast<std::size_t>(at - strokes.begin())];
}

void limitFlashes(FlashSchedule& schedule) {
    std::vector<double>& times = schedule.strokes;
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    schedule.strengths.assign(times.size(), 0.0f);
    constexpr double kNever = -std::numeric_limits<double>::infinity();

    // How many strokes of any strength came in the window before stroke `i`.
    const auto before = [&](std::size_t i) {
        std::size_t n = 0;
        while (n < i && times[i] - times[i - 1 - n] < kFlashWindowSeconds) {
            ++n;
        }
        return n;
    };
    const auto quiet = [&](std::size_t i) { return before(i) < static_cast<std::size_t>(kMaxFlashesPerWindow); };

    double block = kNever; // the start of the block the last stroke was in
    double last = kNever;  // the newest flash, and the one before it
    double previous = kNever;
    const auto flash = [&](double t) {
        previous = last;
        last = t;
    };
    for (std::size_t i = 0; i < times.size(); ++i) {
        const double t = times[i];
        const double start = std::floor(t / kFlashBlockSeconds) * kFlashBlockSeconds;
        if (start != block) {
            // A new block knows only what the last second before it took, by that second's own rule.
            block = start;
            last = kNever;
            previous = kNever;
            std::size_t k = i;
            while (k > 0 && times[k - 1] >= start - kFlashWindowSeconds) {
                --k;
            }
            for (; k < i; ++k) {
                if (quiet(k)) {
                    flash(times[k]);
                }
            }
        }
        if (t - last <= kFlashMergeSeconds) {
            schedule.strengths[i] = 1.0f; // the same flash
            continue;
        }
        const bool closing = t >= start + kFlashBlockSeconds - kFlashWindowSeconds;
        if (t - last >= kFlashGapSeconds && (closing ? quiet(i) : t - previous >= kFlashWindowSeconds)) {
            schedule.strengths[i] = 1.0f;
            flash(t);
            continue;
        }
        const std::size_t crowd = before(i) + 1;
        schedule.strengths[i] = kSoftFlash / static_cast<float>(std::max<std::size_t>(crowd, 3) - 2);
    }
}

EffectContext withFlashSchedule(std::span<const EffectInstance> effects, const EffectContext& ctx) {
    static thread_local FlashSchedule schedule;
    EffectContext limited = ctx;
    scheduleLightning(effects, ctx, schedule);
    limited.flashes = &schedule;
    return limited;
}

} // namespace avgen::world
