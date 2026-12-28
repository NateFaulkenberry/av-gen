#include "control/midi_clock.hpp"

#include <algorithm>
#include <cmath>
#include <span>

namespace avgen::control {
namespace {

// A straight line through (tick number, time), and how well the ticks keep to it.
struct Line {
    double at = 0.0;     // the time of tick number `mean`
    double period = 0.0; // ns a tick
    double mean = 0.0;   // the mean tick number
    double spread = 0.0; // sum of squared distances from it
    double sigma = 0.0;  // the ticks' scatter about the line, ns
    std::size_t used = 0;
    [[nodiscard]] double timeOf(double number) const { return at + period * (number - mean); }
};

constexpr double kSigmaFloorNs = 0.3e6;
constexpr double kOutlierSlackNs = 1.0e6;

double median(std::vector<double>& v) {
    const std::size_t n = v.size();
    std::sort(v.begin(), v.end());
    return n % 2 == 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

template <class Ticks> Line leastSquares(const Ticks& ticks) {
    Line line;
    const double n = static_cast<double>(ticks.size());
    for (const auto& t : ticks) {
        line.mean += static_cast<double>(t.number) / n;
        line.at += (t.at - ticks[0].at) / n;
    }
    line.at += ticks[0].at;
    double cross = 0.0;
    for (const auto& t : ticks) {
        const double dx = static_cast<double>(t.number) - line.mean;
        line.spread += dx * dx;
        cross += dx * (t.at - line.at);
    }
    line.period = line.spread > 0.0 ? cross / line.spread : 0.0;
    line.used = ticks.size();
    return line;
}

// Least squares, then again without the ticks far from the first line (a late burst).
template <class Ticks> Line fit(const Ticks& ticks) {
    std::vector<typename Ticks::value_type> kept(ticks.begin(), ticks.end());
    Line line = leastSquares(kept);
    double sigma = kSigmaFloorNs;
    std::vector<double> off;
    std::vector<double> distance;
    for (int pass = 0; pass < 2; ++pass) {
        off.clear();
        for (const auto& t : ticks) {
            off.push_back(t.at - line.timeOf(static_cast<double>(t.number)));
        }
        distance = off;
        const double middle = median(distance);
        for (double& d : distance) {
            d = std::abs(d - middle);
        }
        sigma = std::max(kSigmaFloorNs, 1.4826 * median(distance));
        kept.clear();
        for (std::size_t i = 0; i < off.size(); ++i) {
            if (std::abs(off[i] - middle) <= 3.0 * sigma + kOutlierSlackNs) {
                kept.push_back(ticks[i]);
            }
        }
        if (kept.size() < std::max<std::size_t>(4, ticks.size() / 2)) {
            break;
        }
        line = leastSquares(kept);
    }
    line.sigma = sigma;
    return line;
}

// The newest stretches looked at for having left the older ticks' line, the shortest first, and the older ticks needed
// to say so.
constexpr std::size_t kRecent[] = {16, 24, 48};
constexpr std::size_t kOlderNeeded = 24;
constexpr std::size_t kFitNeeded = 12;
constexpr double kChangeDoubt = 4.5; // standard errors
constexpr double kChangeFloorNs = 1.5e6;
constexpr int kBetweenLostTicks = 96; // two "lost ticks" closer than this are a slower tempo, not lost ticks

} // namespace

void MidiClockTracker::reset() {
    running_ = false;
    started_ = false;
    pendingBeat_ = false;
    beatEvent_ = false;
    ticks_ = 0;
    haveTick_ = false;
    lastStampNs_ = 0;
    lastTickFrameNs_ = 0;
    haveLastTick_ = false;
    tickSeen_ = false;
    relocatePending_ = false;
    anyTickFrameNs_ = 0;
    nowNs_ = 0;
    window_.clear();
    sinceLostTick_ = kBetweenLostTicks;
    transportSinceTick_ = false;
    periodNs_ = 0.0;
    heldBpm_ = 0.0;
    shownBpm_ = 0.0;
    bpm_ = 0.0;
    phase_ = 0.0;
}

bool MidiClockTracker::feed(const MidiMessage& message, std::uint64_t frameNs) {
    const std::uint64_t stamp = message.timestampNs != 0 ? message.timestampNs : frameNs;
    if (message.kind == MidiKind::Start || message.kind == MidiKind::Continue || message.kind == MidiKind::Stop) {
        transportSinceTick_ = true;
    }
    switch (message.kind) {
    case MidiKind::Start:
        // Song position 0: the next Clock is the first tick of beat 0.
        running_ = true;
        started_ = true;
        ticks_ = 0;
        haveTick_ = false;
        phase_ = 0.0;
        pendingBeat_ = false;
        haveLastTick_ = false;
        relocatePending_ = true;
        return true;
    case MidiKind::Continue:
        running_ = true;
        started_ = true;
        haveLastTick_ = false; // the pause left a hole: do not measure across it
        relocatePending_ = true;
        return true;
    case MidiKind::SongPosition:
        // The next Clock is the one at this position (6 clocks to a sixteenth).
        ticks_ = static_cast<std::uint64_t>(message.value14) * 6u;
        haveTick_ = false;
        phase_ = static_cast<double>(ticks_ % static_cast<std::uint64_t>(kTicksPerBeat)) / kTicksPerBeat;
        pendingBeat_ = false;
        relocatePending_ = true;
        return true;
    case MidiKind::Stop:
        running_ = false;
        haveLastTick_ = false;
        return true;
    case MidiKind::Clock:
        if (!started_) {
            running_ = true; // a device that only sends clocks: free-running clock
        }
        onTick(stamp, frameNs);
        return true;
    default:
        return false;
    }
}

void MidiClockTracker::onTick(std::uint64_t stampNs, std::uint64_t frameNs) {
    if (tickSeen_ && stampNs >= lastStampNs_) {
        const auto gap = static_cast<double>(stampNs - lastStampNs_);
        // A real silence, or a pause the sender announced: the old ticks say nothing about where the new ones fall.
        if (gap > kPresenceSeconds * 1e9 || (transportSinceTick_ && periodNs_ > 0.0 && gap > 2.5 * periodNs_)) {
            forgetWindow();
        }
    }
    transportSinceTick_ = false;
    addToWindow(static_cast<double>(stampNs));
    estimate();
    lastStampNs_ = stampNs;
    lastTickFrameNs_ = frameNs;
    haveLastTick_ = true;
    tickSeen_ = true;
    anyTickFrameNs_ = frameNs;
    nowNs_ = frameNs;
    if (!running_) {
        return; // a stopped device still refines the tempo; the beat clock waits for Start
    }
    if (haveTick_) {
        ++ticks_;
    } else {
        haveTick_ = true; // tick 0: the downbeat
    }
    if (relocatePending_) {
        relocatePending_ = false;
        ++relocations_;
    }
    if (ticks_ % static_cast<std::uint64_t>(kTicksPerBeat) == 0) {
        pendingBeat_ = true;
    }
    phase_ = static_cast<double>(ticks_ % static_cast<std::uint64_t>(kTicksPerBeat)) / kTicksPerBeat;
}

void MidiClockTracker::addToWindow(double atNs) {
    window_.push_back({window_.empty() ? 0 : window_.back().number + 1, atNs});
    if (window_.size() > kWindowTicks) {
        window_.erase(window_.begin());
    }
    ++sinceLostTick_;
}

void MidiClockTracker::forgetWindow() {
    heldBpm_ = bpm_;
    window_.clear();
    sinceLostTick_ = kBetweenLostTicks;
}

// The tick from which the new tempo holds: the one that splits the newest ticks best into "still on the older line" and
// "on a line of their own". Cutting there leaves none of the old tempo in what is fitted next.
std::size_t MidiClockTracker::changedAt(std::size_t split, double at, double mean, double period, double sigma) const {
    const std::size_t n = window_.size();
    const double most = (3.0 * sigma + kOutlierSlackNs) * (3.0 * sigma + kOutlierSlackNs);
    double best = 0.0;
    std::size_t found = split;
    double before = 0.0;
    for (std::size_t from = split; from + 8 <= n; ++from) {
        const std::vector<Tick> after(window_.begin() + static_cast<std::ptrdiff_t>(from), window_.end());
        const Line line = leastSquares(after);
        double sum = before;
        for (const Tick& t : after) {
            const double d = t.at - line.timeOf(static_cast<double>(t.number));
            sum += std::min(d * d, most);
        }
        if (from == split || sum < best) {
            best = sum;
            found = from;
        }
        const double d = window_[from].at - (at + period * (static_cast<double>(window_[from].number) - mean));
        before += std::min(d * d, most);
    }
    return found;
}

void MidiClockTracker::estimate() {
    const std::size_t n = window_.size();
    if (n < 2) {
        return;
    }
    double period = 0.0;
    double sigma = 3.0e6;
    double spread = static_cast<double>(n) * (static_cast<double>(n) * static_cast<double>(n) - 1.0) / 12.0;
    if (n < kFitNeeded) {
        period = (window_.back().at - window_.front().at) /
                 static_cast<double>(window_.back().number - window_.front().number);
    } else {
        Line line = fit(window_);
        for (const std::size_t m : kRecent) {
            if (n < m + kOlderNeeded) {
                break;
            }
            const std::size_t split = n - m;
            const Line older = fit(std::vector<Tick>(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(split)));
            std::vector<double> off;
            double centre = 0.0;
            for (std::size_t i = split; i < n; ++i) {
                off.push_back(window_[i].at - older.timeOf(static_cast<double>(window_[i].number)));
                centre += static_cast<double>(window_[i].number) / static_cast<double>(m);
            }
            const std::vector<double> newest(off.end() - 7, off.end());
            const double out = median(off);
            const double reach = centre - older.mean;
            // The doubt of the newest ticks' median, and of the older line carried forward to them.
            const double doubt = older.sigma * std::sqrt(1.57 / static_cast<double>(m) +
                                                         1.0 / static_cast<double>(older.used) +
                                                         reach * reach / std::max(older.spread, 1.0));
            if (std::abs(out) <= std::max(kChangeDoubt * doubt, kChangeFloorNs) || older.period <= 0.0) {
                continue;
            }
            // One tick lost or doubled on the way: from some tick on, everything is one number out.
            std::vector<double> end = newest;
            const auto slip = static_cast<std::int64_t>(std::llround(median(end) / older.period));
            bool slipped = false;
            if (slip != 0 && slip >= -1 && slip <= 2 && sinceLostTick_ >= kBetweenLostTicks) {
                const std::size_t first = n > m + 8 ? n - m - 8 : 1;
                const double most = (3.0 * older.sigma + kOutlierSlackNs) * (3.0 * older.sigma + kOutlierSlackNs);
                double best = 0.0;
                std::size_t at = 0;
                for (std::size_t from = first; from + 4 < n; ++from) {
                    double sum = 0.0;
                    for (std::size_t i = first; i < n; ++i) {
                        const auto number = window_[i].number + (i >= from ? slip : 0);
                        const double d = window_[i].at - older.timeOf(static_cast<double>(number));
                        sum += std::min(d * d, most);
                    }
                    if (at == 0 || sum < best) {
                        best = sum;
                        at = from;
                    }
                }
                std::vector<double> after;
                for (std::size_t i = at; i < n; ++i) {
                    after.push_back(window_[i].at - older.timeOf(static_cast<double>(window_[i].number + slip)));
                }
                std::vector<double> size;
                for (const double d : after) {
                    size.push_back(std::abs(d));
                }
                const double allowed = 3.0 * older.sigma / std::sqrt(static_cast<double>(after.size())) + 0.5e6;
                if (std::abs(median(after)) < std::max(kChangeFloorNs, allowed) &&
                    median(size) <= 2.0 * older.sigma + kOutlierSlackNs) {
                    for (std::size_t i = at; i < n; ++i) {
                        window_[i].number += slip;
                    }
                    sinceLostTick_ = 0;
                    slipped = true;
                }
            }
            if (!slipped) { // the tempo changed: what went before is another song's
                const auto from = changedAt(split, older.timeOf(older.mean), older.mean, older.period, older.sigma);
                window_.erase(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(from));
                for (std::size_t i = 0; i < window_.size(); ++i) {
                    window_[i].number = window_.front().number + static_cast<std::int64_t>(i);
                }
                heldBpm_ = 0.0;
                if (sinceLostTick_ < 48) {
                    sinceLostTick_ = 0;
                }
            }
            line = fit(window_);
            break;
        }
        period = line.period;
        sigma = line.sigma;
        spread = line.spread;
    }
    if (period <= 0.0) {
        return;
    }
    periodNs_ = period;
    double bpm = 60.0e9 / (period * kTicksPerBeat);
    const double doubt = bpm * std::max(sigma, kSigmaFloorNs) / std::sqrt(std::max(spread, 1.0)) / period;
    if (heldBpm_ > 0.0) {
        if (window_.size() < kWindowTicks / 2 && std::abs(bpm - heldBpm_) < 4.0 * doubt) {
            bpm = heldBpm_; // a few ticks after a pause do not argue with the many before it
        } else {
            heldBpm_ = 0.0;
        }
    }
    bpm_ = bpm;
    const double whole = std::round(bpm);
    if (shownBpm_ <= 0.0 || std::abs(bpm - shownBpm_) > std::clamp(2.5 * doubt, 0.35, 3.0)) {
        shownBpm_ = std::round(bpm * 10.0) / 10.0;
    } else if (std::abs(bpm - whole) < 0.12 && std::abs(bpm - shownBpm_) > 0.15) {
        shownBpm_ = whole;
    }
}

void MidiClockTracker::advance(std::uint64_t frameNs) {
    nowNs_ = frameNs;
    beatEvent_ = pendingBeat_;
    pendingBeat_ = false;
    if (!running_) {
        return;
    }
    if (haveLastTick_ && frameNs > lastTickFrameNs_) {
        const std::uint64_t since = frameNs - lastTickFrameNs_;
        if (since > kTimeoutNs) {
            running_ = false; // clock went away
            haveLastTick_ = false;
            return;
        }
        if (periodNs_ > 0.0 && haveTick_) {
            // Extrapolate inside the current tick, never past the next one.
            const double fraction = std::min(0.999, static_cast<double>(since) / periodNs_);
            const double tickInBeat = static_cast<double>(ticks_ % static_cast<std::uint64_t>(kTicksPerBeat));
            phase_ = (tickInBeat + fraction) / kTicksPerBeat;
        }
    }
}

} // namespace avgen::control
