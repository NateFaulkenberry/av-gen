#pragma once

// ADR-3378: how long before a refresh a picture has to be finished to be shown at it, learned from the pictures.
//
// The frame cap's phase puts a frame's GPU end just before a refresh (ADR-1609). How much before is the compositor's
// own deadline: a window on the desktop, a full-screen window and another display each have a different one, and nothing
// states it. Both ends of it are measured, though: when the GPU finished a frame, and when the display showed its
// picture (ADR-3364). A picture that was finished 7 ms before a refresh and went up at the next one proves that the
// limit is more than 7 ms; one that was shown 9 ms after it was finished proves that it is at most 9.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::app {

class PresentLimit {
public:
    static constexpr std::size_t kNeeded = 60;       // pictures before anything is said
    static constexpr std::size_t kNeededLate = 5;    // late ones before the limit rises: one may be the system's hiccup
    static constexpr std::size_t kWaits = 600;       // the evidence kept (20 s at 30 fps) ...
    static constexpr std::size_t kLate = 200;        // ... and of the late ones, which are rare once the limit is right
    static constexpr std::size_t kEvery = 15;        // pictures between two answers: the evidence is sorted for one
    static constexpr double kMostMs = 16.0;
    static constexpr double kMarginMs = 1.0;         // beside the lead's own (LiveLeadEstimate::kMarginMs)

    // This frame's picture, the window's `picture`-th one, and when its commands went to the GPU. Told once the frame has
    // been handed over.
    void drew(std::uint64_t frame, std::uint64_t picture, double submittedMs) {
        Pending& p = pending_[next_];
        next_ = (next_ + 1) % pending_.size();
        p = {.frame = frame, .picture = picture, .submittedMs = submittedMs, .used = true};
    }
    // What the GPU took over the frame. It is finished that long after it was handed over: the same sum the lead is made of
    // (LiveLeadEstimate), so whatever is not in it, an interface pass or a late start, is in the limit instead.
    void finished(std::uint64_t frame, double gpuMs) {
        if (!(gpuMs > 0.0)) {
            return;
        }
        for (Pending& p : pending_) {
            if (p.used && p.frame == frame) {
                p.endMs = p.submittedMs + gpuMs;
                settle(p);
                return;
            }
        }
    }
    // The display showed the picture (`shownMs` on the same clock; 0 = never shown). In the order they were shown.
    void shown(std::uint64_t picture, double shownMs, double refreshMs) {
        if (!(shownMs > 0.0) || !(refreshMs > 0.0)) {
            return;
        }
        // Up right after the one before it: it may have waited for that one and not for the deadline, so it says
        // nothing. At one picture every refresh that is all of them, and the lead stays what it was.
        const bool alone = lastShownMs_ > 0.0 && shownMs - lastShownMs_ > 1.5 * refreshMs;
        lastShownMs_ = shownMs;
        for (Pending& p : pending_) {
            if (p.used && p.picture == picture) {
                if (!alone) {
                    p.used = false;
                    return;
                }
                p.shownMs = shownMs;
                p.refreshMs = refreshMs;
                settle(p);
                return;
            }
        }
    }
    // Another window, display, refresh rate, or in and out of full screen: another deadline.
    void reset() { *this = PresentLimit(); }

    [[nodiscard]] bool ready() const { return waits_.count >= kNeeded; }
    // The limit the evidence contradicts least; 0 until enough late pictures prove one.
    [[nodiscard]] double limitMs() const { return limitMs_; }
    // What to add to the frame's lead. 0 without display times, so the lead is ADR-1609's.
    [[nodiscard]] double roomMs() const { return ready() ? limitMs_ + kMarginMs : 0.0; }

private:
    struct Pending {
        std::uint64_t frame = 0, picture = 0;
        double submittedMs = 0.0, endMs = 0.0, shownMs = 0.0, refreshMs = 0.0;
        bool used = false;
    };
    template <std::size_t N> struct Ring {
        std::array<double, N> values{};
        std::size_t count = 0, next = 0;
        void add(double v) {
            values[next] = v;
            next = (next + 1) % N;
            count = std::min(count + 1, N);
        }
        [[nodiscard]] std::vector<double> sorted() const {
            std::vector<double> out(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(count));
            std::sort(out.begin(), out.end());
            return out;
        }
    };

    void settle(Pending& p) {
        if (!(p.endMs > 0.0) || !(p.shownMs > 0.0)) {
            return;
        }
        p.used = false;
        const double wait = p.shownMs - p.endMs;
        if (!(wait > 0.0) || wait > 3.0 * p.refreshMs) {
            return; // not this frame's picture, or a stall: neither is the deadline's doing
        }
        waits_.add(wait);
        if (wait > p.refreshMs) {
            late_.add(wait - p.refreshMs); // it was finished this long before a refresh that it missed
        }
        if (++sinceAnswer_ >= kEvery && ready()) {
            sinceAnswer_ = 0;
            limitMs_ = answer();
        }
    }
    [[nodiscard]] double answer() const;

    std::array<Pending, 16> pending_{}; // the ends come two or three frames late, the times one to three pictures
    std::size_t next_ = 0;
    double lastShownMs_ = 0.0;
    Ring<kWaits> waits_;
    Ring<kLate> late_;
    std::size_t sinceAnswer_ = 0;
    double limitMs_ = 0.0;
};

// A limit is contradicted by each picture that was finished further ahead of a refresh than it and missed it all the
// same, and by each that was shown sooner after it was finished. The least contradicted one, so a few pictures the
// system held up for its own reasons are outvoted; of equals the smallest, so no delay is added that nothing asked for.
inline double PresentLimit::answer() const {
    if (late_.count < kNeededLate) {
        return 0.0;
    }
    const std::vector<double> late = late_.sorted(), waits = waits_.sorted();
    double best = 0.0;
    std::size_t least = late.size(); // at 0 every late picture speaks against it, and no other does
    for (const double limit : late) {
        const auto missed = late.end() - std::upper_bound(late.begin(), late.end(), limit);
        const auto made = std::lower_bound(waits.begin(), waits.end(), limit) - waits.begin();
        if (const auto against = static_cast<std::size_t>(missed + made); against < least) {
            least = against;
            best = limit;
        }
    }
    return std::min(best, kMostMs);
}

} // namespace avgen::app
