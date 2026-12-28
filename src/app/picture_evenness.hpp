#pragma once

// ADR-3364: whether the pictures of a show were on the display for equal times.
//
// "Dropped" counts frames the loop was late with. It says nothing about when a finished picture reached the display: a
// real 30 fps show on a 60 Hz display had 30 pictures a second and a third of them up for one refresh or three instead
// of two, which is judder, with almost nothing dropped. This is fed the times the display reports each picture went up
// (platform/present_times.hpp) and counts how many were held longer or shorter than their turn, and how many turns
// passed with no new picture. Pure and clockless, so the CPU suite checks it.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

namespace avgen::app {

struct PictureCounts {
    std::uint64_t pictures = 0; // pictures whose time on the display is known
    std::uint64_t tooLong = 0;
    std::uint64_t tooShort = 0;
    std::uint64_t missed = 0;   // turns that passed with no new picture
    double longestMs = 0.0;
    double seconds = 0.0;       // the time these pictures cover

    [[nodiscard]] double evenPercent() const {
        return pictures == 0 ? 0.0
                             : 100.0 * static_cast<double>(pictures - tooLong - tooShort) / static_cast<double>(pictures);
    }
};

// What the display has said about the pictures handed over to it. "No times" has causes that ask for different things.
enum class PictureTimes : std::uint8_t {
    Waiting,     // none handed over long enough ago
    Measured,
    Covered,     // the window is behind others, minimised or on a sleeping display: its pictures are never shown
    Silent,      // pictures were handed over and the system has said nothing about any
    Unsupported, // this window cannot be asked
};

struct PictureHandover {        // since the window became the one measured
    bool supported = true;
    bool covered = false;       // the system says the window is not visible now
    std::uint64_t given = 0;    // pictures handed out to be drawn into
    std::uint64_t reported = 0; // ... the system has reported on
    std::uint64_t neverShown = 0; // ... as never shown
};

struct PictureReport {
    bool measured = false;      // false: the display gave no times (yet), and the counts mean nothing
    std::string window;         // "projection" or "editor"
    double turnMs = 0.0;        // how long each picture should be up
    PictureCounts recent;       // the last `PictureEvenness::kRecentSeconds`
    PictureCounts total;        // since that window became the one measured
    PictureHandover handover;
    std::uint64_t neverShownInARow = 0; // the newest pictures, one after another

    static constexpr std::uint64_t kSilentAfter = 60;  // pictures handed over with no word about any
    static constexpr std::uint64_t kCoveredAfter = 15; // pictures in a row that were never shown

    [[nodiscard]] PictureTimes times() const {
        if (!handover.supported) {
            return PictureTimes::Unsupported;
        }
        if (handover.covered || neverShownInARow >= kCoveredAfter) {
            return PictureTimes::Covered;
        }
        if (measured) {
            return PictureTimes::Measured;
        }
        return handover.reported == 0 && handover.given >= kSilentAfter ? PictureTimes::Silent : PictureTimes::Waiting;
    }
    // Why there is nothing to say about evenness, in words for a person; empty when there is.
    [[nodiscard]] const char* whyNot() const {
        switch (times()) {
        case PictureTimes::Measured: return "";
        case PictureTimes::Covered: return "the window is covered or hidden, so its pictures are not shown";
        case PictureTimes::Silent: return "the system has not said when any picture was shown";
        case PictureTimes::Unsupported: return "this window's pictures cannot be timed";
        case PictureTimes::Waiting: break;
        }
        return "no picture has been timed yet";
    }
};

inline nlohmann::json pictureCountsJson(const PictureCounts& c) {
    return {{"pictures", c.pictures},   {"evenPercent", std::round(c.evenPercent() * 10.0) / 10.0},
            {"heldTooLong", c.tooLong}, {"heldTooShort", c.tooShort},
            {"missed", c.missed},       {"longestMs", std::round(c.longestMs * 10.0) / 10.0},
            {"seconds", std::round(c.seconds * 10.0) / 10.0}};
}

inline nlohmann::json pictureHandoverJson(const PictureHandover& h) {
    return {{"given", h.given}, {"reported", h.reported}, {"neverShown", h.neverShown}, {"covered", h.covered}};
}

class PictureEvenness {
public:
    static constexpr double kRecentSeconds = 10.0;
    static constexpr double kMissedAt = 1.75;  // a hold this many turns long passed over at least one picture
    static constexpr double kHiddenMs = 2000.0;

    // Forgets everything: another window is measured from here on.
    void begin() { *this = {}; }

    // The times pictures went up since the last call, in host seconds, oldest first; 0 = a picture never shown (its
    // window is covered, or a newer one replaced it). `turnMs`: the frame cap's period, or 0 when the loop is not
    // capped; then a turn is the usual time between the last pictures. `refreshMs`: the display's, 0 = unknown.
    void shown(std::span<const double> times, double turnMs, double refreshMs) {
        for (const double t : times) {
            if (!(t > 0.0)) {
                notShown_ = true;
                ++neverShownInARow_;
                continue;
            }
            if (last_ > 0.0 && t > last_) {
                const double heldMs = (t - last_) * 1000.0;
                // A window that was covered for a while is not a picture held that long.
                if (!(notShown_ && heldMs > kHiddenMs)) {
                    note(t, heldMs, turnMs > 0.0 ? turnMs : usualMs(heldMs, refreshMs), refreshMs);
                }
            }
            last_ = std::max(last_, t);
            notShown_ = false;
            neverShownInARow_ = 0;
        }
    }

    [[nodiscard]] const PictureCounts& total() const { return total_; }
    [[nodiscard]] PictureCounts recent() const {
        PictureCounts c;
        for (const Held& h : recent_) {
            add(c, h);
        }
        return c;
    }
    [[nodiscard]] double turnMs() const { return turnMs_; }
    [[nodiscard]] std::uint64_t neverShownInARow() const { return neverShownInARow_; }

private:
    struct Held {
        double at = 0.0;
        double ms = 0.0;
        bool tooLong = false, tooShort = false;
        std::uint64_t missed = 0;
    };

    static void add(PictureCounts& c, const Held& h) {
        ++c.pictures;
        c.tooLong += h.tooLong ? 1 : 0;
        c.tooShort += h.tooShort ? 1 : 0;
        c.missed += h.missed;
        c.longestMs = std::max(c.longestMs, h.ms);
        c.seconds += h.ms / 1000.0;
    }

    void note(double at, double ms, double turnMs, double refreshMs) {
        turnMs_ = turnMs;
        const double slack = refreshMs > 0.0 ? 0.5 * refreshMs : 0.25 * turnMs;
        Held h{at, ms, ms > turnMs + slack, ms < turnMs - slack, 0};
        if (ms >= turnMs * kMissedAt) {
            h.missed = static_cast<std::uint64_t>(std::max(1.0, std::round(ms / turnMs) - 1.0));
        }
        add(total_, h);
        recent_.push_back(h);
        while (recent_.front().at < at - kRecentSeconds) {
            recent_.pop_front();
        }
    }

    // The median of the last pictures, as a whole number of refreshes.
    [[nodiscard]] double usualMs(double heldMs, double refreshMs) const {
        std::vector<double> ms{heldMs};
        for (auto it = recent_.rbegin(); it != recent_.rend() && ms.size() < 61; ++it) {
            ms.push_back(it->ms);
        }
        std::nth_element(ms.begin(), ms.begin() + static_cast<std::ptrdiff_t>(ms.size() / 2), ms.end());
        const double median = ms[ms.size() / 2];
        return refreshMs > 0.0 ? std::max(1.0, std::round(median / refreshMs)) * refreshMs : median;
    }

    double last_ = 0.0;
    double turnMs_ = 0.0;
    bool notShown_ = false;
    std::uint64_t neverShownInARow_ = 0;
    PictureCounts total_;
    std::deque<Held> recent_;
};

} // namespace avgen::app
