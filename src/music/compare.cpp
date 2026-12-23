#include "music/compare.hpp"

#include "analysis/analyzer.hpp"
#include "analysis/beat_tracker.hpp"
#include "analysis/span_profile.hpp"
#include "music/overview.hpp"
#include "spatial/audio_history.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <sstream>

namespace avgen::music {

namespace {

constexpr double kCentroidLowHz = 20.0; // the analyzer's, to read a stem's log-normalised centroid in Hz
constexpr int kGridShifts = 32;         // whole sixteenths, each way
constexpr int kPulseShifts = 16;        // whole pulses, each way, on the pair's own pulse
constexpr double kPulseLow = 0.08;      // seconds: a sixteenth at 187 BPM ..
constexpr double kPulseHigh = 0.22;     // .. down to one at 68 BPM. A whole beat stays outside it, so two parts that
                                        // both play every beat are not explained away as sharing a pulse of one beat
constexpr int kFixedShifts = 64;        // with no beat grid
constexpr double kFixedShiftLow = 0.4;
constexpr double kFixedShiftHigh = 8.0;
constexpr double kAlternatingOverlap = 0.15; // of the shorter stem's active time
constexpr std::size_t kHandoversEachWay = 2;
constexpr double kBandShare = 0.25;
constexpr double kMinOverlapForChance = 0.5; // seconds both stems must be active for a chance level to mean anything

double centroidToHz(float normalised, std::uint32_t sampleRate) {
    const double nyquist = static_cast<double>(sampleRate) * 0.5;
    return kCentroidLowHz * std::exp(static_cast<double>(normalised) * std::log(nyquist / kCentroidLowHz));
}

double clamp01(double v) { return std::max(0.0, std::min(1.0, v)); }

std::string fixed(double v, int digits) {
    std::ostringstream o;
    o.setf(std::ios::fixed);
    o.precision(digits);
    o << v;
    return o.str();
}

// A stem span clipped to the compared span. `startsHere` / `endsHere` are false when the clip made the edge, so a stem
// already playing at the span's start does not "enter" there.
struct Seg {
    double start = 0.0;
    double end = 0.0;
    bool startsHere = true;
    bool endsHere = true;
};

std::vector<Seg> clipSpans(const std::vector<TimeSpan>& spans, TimeSpan span) {
    std::vector<Seg> out;
    for (const auto& s : spans) {
        const double a = std::max(s.start, span.start);
        const double b = std::min(s.end, span.end);
        if (b > a) {
            out.push_back({a, b, s.start >= span.start, s.end <= span.end});
        }
    }
    return out;
}

std::vector<TimeSpan> intersect(const std::vector<Seg>& a, const std::vector<Seg>& b) {
    std::vector<TimeSpan> out;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < a.size() && j < b.size()) {
        const double lo = std::max(a[i].start, b[j].start);
        const double hi = std::min(a[i].end, b[j].end);
        if (hi > lo) {
            out.push_back({lo, hi});
        }
        if (a[i].end < b[j].end) {
            ++i;
        } else {
            ++j;
        }
    }
    return out;
}

double totalOf(const std::vector<TimeSpan>& v) {
    double t = 0.0;
    for (const auto& s : v) {
        t += s.seconds();
    }
    return t;
}

double totalOf(const std::vector<Seg>& v) {
    double t = 0.0;
    for (const auto& s : v) {
        t += s.end - s.start;
    }
    return t;
}

bool inSpans(const std::vector<TimeSpan>& spans, double t) {
    const auto it = std::upper_bound(spans.begin(), spans.end(), t, [](double v, const TimeSpan& s) { return v < s.start; });
    return it != spans.begin() && t < std::prev(it)->end;
}

// What the comparison reads of one stem, once.
struct StemData {
    const StemInput* input = nullptr;
    std::vector<TimeSpan> activity; // whole song
    std::vector<Seg> segs;          // inside the span
    std::vector<double> onsets;     // project seconds, inside the span, ascending
    std::vector<std::array<double, 6>> powers; // a frame's power in each band, then all of it
};

// ---- lag --------------------------------------------------------------------------------------------------------------

struct Lag {
    bool found = false;
    double seconds = 0.0; // L after S
};

// Over all differences (l - s) within +-maxLag: the one with the most differences within +-window/2 of it (ties: the
// smaller |lag|), refined to the median of the differences in that window.
Lag findLag(const std::vector<double>& s, const std::vector<double>& l, double maxLag, double window) {
    std::vector<double> diffs;
    for (const double t : s) {
        auto it = std::lower_bound(l.begin(), l.end(), t - maxLag);
        for (; it != l.end() && *it <= t + maxLag; ++it) {
            diffs.push_back(*it - t);
        }
    }
    if (diffs.empty()) {
        return {};
    }
    std::sort(diffs.begin(), diffs.end());
    const double half = 0.5 * window;
    auto countAround = [&](double c) {
        const auto lo = std::lower_bound(diffs.begin(), diffs.end(), c - half);
        const auto hi = std::upper_bound(diffs.begin(), diffs.end(), c + half);
        return static_cast<std::size_t>(hi - lo);
    };
    std::size_t bestCount = 0;
    double best = 0.0;
    for (const double c : diffs) {
        const std::size_t n = countAround(c);
        if (n > bestCount || (n == bestCount && std::abs(c) < std::abs(best))) {
            bestCount = n;
            best = c;
        }
    }
    const auto lo = std::lower_bound(diffs.begin(), diffs.end(), best - half);
    const auto hi = std::upper_bound(diffs.begin(), diffs.end(), best + half);
    std::vector<double> inside(lo, hi);
    const std::size_t m = inside.size();
    const double median = m % 2 == 1 ? inside[m / 2] : 0.5 * (inside[m / 2 - 1] + inside[m / 2]);
    return {true, median};
}

// One-to-one matching of `s` moved by `lag` against `l`, within `tolerance`: each s, in time order, takes the nearest
// unused l. Returns how many matched; `diffs` (when given) gets each matched pair's l - s (the lag removed is added
// back, so these are the raw differences the lag was found from).
std::size_t matchCount(std::vector<double> s, const std::vector<double>& l, double lag, double tolerance,
                       std::vector<double>* diffs) {
    for (auto& t : s) {
        t += lag;
    }
    std::sort(s.begin(), s.end());
    std::vector<char> used(l.size(), 0);
    std::size_t n = 0;
    for (const double t : s) {
        auto it = std::lower_bound(l.begin(), l.end(), t - tolerance);
        std::size_t best = l.size();
        double bestGap = std::numeric_limits<double>::infinity();
        for (std::size_t j = static_cast<std::size_t>(it - l.begin()); j < l.size() && l[j] <= t + tolerance; ++j) {
            const double gap = std::abs(l[j] - t);
            if (used[j] == 0 && gap < bestGap) {
                bestGap = gap;
                best = j;
            }
        }
        if (best < l.size()) {
            used[best] = 1;
            ++n;
            if (diffs != nullptr) {
                diffs->push_back(l[best] - t + lag);
            }
        }
    }
    return n;
}

double quantile(const std::vector<double>& sorted, double q) {
    const double pos = q * static_cast<double>(sorted.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = std::min(lo + 1, sorted.size() - 1);
    return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - static_cast<double>(lo));
}

// ---- the chance level --------------------------------------------------------------------------------------------------

// Onsets move by `shift(t)` seconds, wrapping round inside the time both stems are active (the intervals laid end to
// end). An onset outside that time is not moved: it has nowhere to wrap to, and the other stem is silent there anyway.
class Wrapper {
public:
    explicit Wrapper(const std::vector<TimeSpan>& both) : spans_(both) {
        double at = 0.0;
        for (const auto& s : both) {
            starts_.push_back(at);
            at += s.seconds();
        }
        total_ = at;
    }
    [[nodiscard]] double total() const { return total_; }
    [[nodiscard]] double moved(double t, double shift) const {
        const auto it = std::upper_bound(spans_.begin(), spans_.end(), t, [](double v, const TimeSpan& s) { return v < s.start; });
        if (it == spans_.begin() || t >= std::prev(it)->end) {
            return t;
        }
        const auto k = static_cast<std::size_t>(std::prev(it) - spans_.begin());
        double pos = starts_[k] + (t - spans_[k].start) + shift;
        pos = std::fmod(pos, total_);
        if (pos < 0.0) {
            pos += total_;
        }
        const auto jt = std::upper_bound(starts_.begin(), starts_.end(), pos);
        const auto j = static_cast<std::size_t>(jt - starts_.begin()) - 1;
        return spans_[j].start + (pos - starts_[j]);
    }

private:
    std::vector<TimeSpan> spans_;
    std::vector<double> starts_;
    double total_ = 0.0;
};

// The pulse the two stems share, read from their own onsets, because the tracked beat may be wrong or absent. Over the
// differences (l - s - lag), the spacing whose whole multiples collect the most of them. Zero when there is nothing to
// read. It always finds a best spacing; whether that spacing explains anything is for the chance level to show.
double sharedPulse(const std::vector<double>& s, const std::vector<double>& l, double lag, double tolerance) {
    constexpr double kBin = 0.001;
    const double reach = kPulseHigh * kPulseShifts + tolerance + kBin;
    const auto half = static_cast<std::ptrdiff_t>(std::ceil(reach / kBin));
    std::vector<double> sums(static_cast<std::size_t>(2 * half + 2), 0.0); // sums[i + 1]: differences in bins 0..i
    bool any = false;
    for (const double t : s) {
        const double at = t + lag;
        for (auto it = std::lower_bound(l.begin(), l.end(), at - reach); it != l.end() && *it <= at + reach; ++it) {
            const auto bin = static_cast<std::ptrdiff_t>(std::lround((*it - at) / kBin)) + half;
            if (bin >= 0 && bin <= 2 * half) {
                sums[static_cast<std::size_t>(bin) + 1] += 1.0;
                any = true;
            }
        }
    }
    if (!any) {
        return 0.0;
    }
    for (std::size_t i = 1; i < sums.size(); ++i) {
        sums[i] += sums[i - 1];
    }
    const auto window = static_cast<std::ptrdiff_t>(std::lround(tolerance / kBin));
    auto near = [&](double shift) {
        const auto c = static_cast<std::ptrdiff_t>(std::lround(shift / kBin)) + half;
        const auto a = std::clamp<std::ptrdiff_t>(c - window, 0, 2 * half + 1);
        const auto b = std::clamp<std::ptrdiff_t>(c + window + 1, 0, 2 * half + 1);
        return sums[static_cast<std::size_t>(b)] - sums[static_cast<std::size_t>(a)];
    };
    double best = 0.0;
    double bestScore = -1.0;
    for (double pulse = kPulseLow; pulse <= kPulseHigh + 1e-9; pulse += 0.0005) {
        double score = 0.0;
        for (int k = 1; k <= kPulseShifts; ++k) {
            score += near(pulse * k) + near(-pulse * k);
        }
        if (score > bestScore) {
            bestScore = score;
            best = pulse;
        }
    }
    return best;
}

// ---- bands ------------------------------------------------------------------------------------------------------------

// The five analyzer bands over the history's 64 log-spaced bins (32 Hz - 16 kHz). `StemFrame::spectrumRow` is the
// display spectrum, (dB + 60) / 60 per bin, so a bin's power is 10^((v - 1) * 6).
// Each frame's power in the five bands, and its whole power last. Worked out once a stem: every pair reads it.
std::vector<std::array<double, 6>> framePowers(const StemInput& stem) {
    const auto bands = analysis::AnalyzerConfig::defaultBands();
    const double ratio = static_cast<double>(spatial::kAudioMaxHz) / static_cast<double>(spatial::kAudioMinHz);
    std::array<int, spatial::kAudioBins> bandOf{};
    for (int b = 0; b < spatial::kAudioBins; ++b) {
        const double f0 = static_cast<double>(spatial::kAudioMinHz) * std::pow(ratio, static_cast<double>(b) / spatial::kAudioBins);
        const double f1 = static_cast<double>(spatial::kAudioMinHz) * std::pow(ratio, static_cast<double>(b + 1) / spatial::kAudioBins);
        const double centre = std::sqrt(f0 * f1);
        bandOf[static_cast<std::size_t>(b)] = -1;
        for (std::size_t k = 0; k < bands.size() && k < 5; ++k) {
            if (centre >= static_cast<double>(bands[k].lowHz) && centre < static_cast<double>(bands[k].highHz)) {
                bandOf[static_cast<std::size_t>(b)] = static_cast<int>(k);
                break;
            }
        }
    }
    std::vector<std::array<double, 6>> out;
    out.reserve(stem.track->frames().size());
    for (const auto& f : stem.track->frames()) {
        std::array<double, 6> power{};
        for (std::size_t b = 0; b < static_cast<std::size_t>(spatial::kAudioBins); ++b) {
            const double p = std::pow(10.0, (static_cast<double>(f.spectrumRow[b]) - 1.0) * 6.0);
            power[5] += p;
            if (bandOf[b] >= 0) {
                power[static_cast<std::size_t>(bandOf[b])] += p;
            }
        }
        out.push_back(power);
    }
    return out;
}

std::array<double, 5> bandShares(const StemData& stem, const std::vector<TimeSpan>& both) {
    std::array<double, 5> power{};
    double all = 0.0;
    const auto& frames = stem.input->track->frames();
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (!inSpans(both, frames[i].timeSeconds + stem.input->offsetSeconds)) {
            continue;
        }
        all += stem.powers[i][5];
        for (std::size_t k = 0; k < power.size(); ++k) {
            power[k] += stem.powers[i][k];
        }
    }
    if (all > 0.0) {
        for (auto& p : power) {
            p /= all;
        }
    }
    return power;
}

} // namespace

Result<StemComparison> compareStems(const SongInput& song, const std::vector<std::string>& keys, TimeSpan span,
                                    const CompareConfig& config) {
    if (!(span.end > span.start)) {
        return fail("The span is empty or backwards: start " + fixed(span.start, 2) + " s, end " + fixed(span.end, 2) + " s.");
    }
    std::string have;
    for (const auto& s : song.stems) {
        have += (have.empty() ? "" : ", ") + s.key;
    }
    std::vector<const StemInput*> chosen;
    if (keys.empty()) {
        for (const auto& s : song.stems) {
            if (s.track && !s.track->frames().empty()) {
                chosen.push_back(&s);
            }
        }
    } else {
        for (const auto& key : keys) {
            const auto it = std::find_if(song.stems.begin(), song.stems.end(), [&](const StemInput& s) { return s.key == key; });
            if (it == song.stems.end()) {
                return fail("Unknown stem \"" + key + "\". The stems are: " + have + ".");
            }
            if (!it->track || it->track->frames().empty()) {
                return fail("The stem \"" + key + "\" has no analysis to compare.");
            }
            if (std::find(chosen.begin(), chosen.end(), &*it) == chosen.end()) {
                chosen.push_back(&*it);
            }
        }
    }
    if (chosen.size() < 2) {
        return fail("Comparing needs at least two analysed stems; the stems are: " + (have.empty() ? std::string("none") : have) + ".");
    }

    StemComparison out;
    out.span = span;

    // ---- per stem ----
    std::vector<StemData> data;
    for (const StemInput* in : chosen) {
        StemData d;
        d.input = in;
        d.activity = activitySpans(*in);
        d.segs = clipSpans(d.activity, span);
        d.powers = framePowers(*in);
        for (const auto& f : in->track->frames()) {
            const double t = f.timeSeconds + in->offsetSeconds;
            if (f.onset && t >= span.start && t < span.end) {
                d.onsets.push_back(t);
            }
        }
        data.push_back(std::move(d));
    }

    const bool haveGrid = !song.grid.empty() && song.grid.beats.beatTimes.size() >= 2 && song.grid.beatSeconds() > 0.0;
    const double barSeconds = haveGrid ? song.grid.beatSeconds() * static_cast<double>(song.meter.sanitized().beatsPerBar) : 0.0;
    const double handoverWithin = std::max(1.5, barSeconds);

    // ---- pairs ----
    for (std::size_t ia = 0; ia < data.size(); ++ia) {
        for (std::size_t ib = ia + 1; ib < data.size(); ++ib) {
            const StemData& A = data[ia];
            const StemData& B = data[ib];
            StemPair p;
            p.a = A.input->key;
            p.b = B.input->key;
            p.provenance.kind = ValueKind::Estimated;
            p.provenance.source = "onset coincidence";
            const auto both = intersect(A.segs, B.segs);
            p.overlapSeconds = totalOf(both);

            // -- alternation (from activity alone) --
            std::size_t handoverAB = 0; // a starts of B as A stops
            std::size_t handoverBA = 0;
            auto handovers = [&](const std::vector<Seg>& next, const std::vector<Seg>& prev) {
                std::size_t n = 0;
                for (const auto& s : next) {
                    if (!s.startsHere) {
                        continue;
                    }
                    for (const auto& e : prev) {
                        if (e.endsHere && std::abs(s.start - e.end) <= handoverWithin) {
                            ++n;
                            break;
                        }
                    }
                }
                return n;
            };
            handoverAB = handovers(B.segs, A.segs);
            handoverBA = handovers(A.segs, B.segs);
            std::size_t starts = 0;
            for (const auto& s : A.segs) {
                starts += s.startsHere ? 1u : 0u;
            }
            for (const auto& s : B.segs) {
                starts += s.startsHere ? 1u : 0u;
            }
            if (starts > 0) {
                p.alternation = static_cast<float>(static_cast<double>(handoverAB + handoverBA) / static_cast<double>(starts));
            }
            const double shorter = std::min(totalOf(A.segs), totalOf(B.segs));
            const bool alternating = shorter > 0.0 && p.overlapSeconds < kAlternatingOverlap * shorter &&
                                     handoverAB >= kHandoversEachWay && handoverBA >= kHandoversEachWay;

            // -- onsets: S has fewer --
            const bool aIsS = A.onsets.size() <= B.onsets.size();
            const StemData& S = aIsS ? A : B;
            const StemData& L = aIsS ? B : A;
            const std::size_t nS = S.onsets.size();
            const std::size_t nL = L.onsets.size();
            const bool tooLittle = nS < config.minOnsets;
            const std::string sName = S.input->key;
            const std::string lName = L.input->key;
            const std::string counts = sName + " has " + std::to_string(nS) + " onsets and " + lName + " has " +
                                       std::to_string(nL) + " in this span";

            double margin = 0.0; // how far the deciding number is from the nearest rule boundary
            if (!tooLittle) {
                // lag: (L onset - S onset); `b after a` flips the sign when a is L.
                const Lag lag = findLag(S.onsets, L.onsets, config.maxLagSeconds, config.matchWindowSeconds);
                const double lagLS = lag.found ? lag.seconds : 0.0;
                std::vector<double> matchedDiffs;
                const std::size_t matched = matchCount(S.onsets, L.onsets, lagLS, config.matchWindowSeconds, &matchedDiffs);
                const double together = static_cast<double>(matched) / static_cast<double>(nS);
                p.together = static_cast<float>(together);
                if (lag.found) {
                    p.lagMs = (aIsS ? lagLS : -lagLS) * 1000.0;
                    if (matchedDiffs.size() >= 2) {
                        std::sort(matchedDiffs.begin(), matchedDiffs.end());
                        p.lagSpreadMs = 0.5 * (quantile(matchedDiffs, 0.75) - quantile(matchedDiffs, 0.25)) * 1000.0;
                    }
                } else {
                    out.unavailable.push_back({"pair " + p.a + " / " + p.b + " lagMs",
                                               "No onset of one comes within " + fixed(config.maxLagSeconds * 1000.0, 0) +
                                                   " ms of an onset of the other."});
                }

                // -- the chance level: the same lag, S moved on the grid --
                const Wrapper wrap(both);
                std::optional<double> chance;
                int shiftsUsed = 0;
                double pulseSeconds = 0.0; // set when the stems' own pulse explains more than the tracked beat
                if (wrap.total() >= kMinOverlapForChance) {
                    double sum = 0.0;
                    auto share = [&](auto shiftOf) {
                        std::vector<double> moved;
                        moved.reserve(nS);
                        for (const double t : S.onsets) {
                            moved.push_back(wrap.moved(t, shiftOf(t)));
                        }
                        const std::size_t n = matchCount(std::move(moved), L.onsets, lagLS, config.matchWindowSeconds, nullptr);
                        return static_cast<double>(n) / static_cast<double>(nS);
                    };
                    if (haveGrid) {
                        const auto& beats = song.grid.beats.beatTimes;
                        for (int k = -kGridShifts; k <= kGridShifts; ++k) {
                            if (k == 0) {
                                continue;
                            }
                            sum += share([&](double t) {
                                const double bpm = analysis::localBpmAt(beats, t);
                                const double beat = bpm > 0.0 ? 60.0 / bpm : song.grid.beatSeconds();
                                return static_cast<double>(k) * beat / 4.0;
                            });
                            ++shiftsUsed;
                        }
                    } else {
                        // 0.4 .. 8 s, evenly spaced, none a whole multiple of another (the half-step offset keeps the
                        // ends off 0.4 and 8, which are 20x apart).
                        for (int k = 0; k < kFixedShifts; ++k) {
                            const double shift = kFixedShiftLow + (static_cast<double>(k) + 0.5) *
                                                                      (kFixedShiftHigh - kFixedShiftLow) / kFixedShifts;
                            sum += share([&](double) { return shift; });
                            ++shiftsUsed;
                        }
                    }
                    chance = sum / static_cast<double>(shiftsUsed);
                    // The tracked beat can be wrong, and shifts along a wrong beat miss the grid the stems really share,
                    // which makes chance look small. So the stems' own pulse is tried too, and the higher level counts.
                    if (const double pulse = sharedPulse(S.onsets, L.onsets, lagLS, config.matchWindowSeconds); pulse > 0.0) {
                        double pulseSum = 0.0;
                        for (int k = -kPulseShifts; k <= kPulseShifts; ++k) {
                            if (k != 0) {
                                pulseSum += share([&](double) { return static_cast<double>(k) * pulse; });
                            }
                        }
                        const double onPulse = pulseSum / (2.0 * kPulseShifts);
                        if (onPulse > *chance) {
                            chance = onPulse;
                            pulseSeconds = pulse;
                        }
                    }
                }
                if (chance) {
                    p.expectedByChance = static_cast<float>(*chance);
                } else {
                    out.unavailable.push_back({"pair " + p.a + " / " + p.b + " expectedByChance",
                                               "The two stems are active together for under half a second, so there is "
                                               "no time to move onsets about in."});
                }

                // -- the relation --
                if (chance) {
                    const double gap = together - *chance;
                    if (gap >= static_cast<double>(config.minAboveChance) && together >= 0.5) {
                        p.relation = "together";
                        margin = std::min(gap - static_cast<double>(config.minAboveChance), together - 0.5);
                    } else if (gap < static_cast<double>(config.minAboveChance) && together >= 0.4) {
                        p.relation = "same grid";
                        margin = std::min(static_cast<double>(config.minAboveChance) - gap, together - 0.4);
                    } else {
                        p.relation = "unrelated";
                        margin = together < 0.4 ? 0.4 - together : 0.5 - together;
                    }
                }
                p.provenance.basis.push_back(counts);
                p.provenance.basis.push_back(std::to_string(matched) + " of " + sName + "'s " + std::to_string(nS) +
                                             " onsets have a " + lName + " onset within " +
                                             fixed(config.matchWindowSeconds * 1000.0, 0) + " ms once a lag of " +
                                             fixed((aIsS ? lagLS : -lagLS) * 1000.0, 0) + " ms is removed (" +
                                             fixed(together, 2) + ")");
                if (chance) {
                    p.provenance.basis.push_back("moving " + sName + "'s onsets by " +
                                                 (pulseSeconds > 0.0
                                                      ? "whole steps of the " + fixed(pulseSeconds * 1000.0, 0) + " ms pulse the two share"
                                                      : std::to_string(shiftsUsed) + (haveGrid ? " whole sixteenths of the beat"
                                                                                               : " fixed shifts of 0.4 to 8 seconds")) +
                                                 " gives " + fixed(*chance, 2) + " on average");
                }
            } else {
                p.provenance.basis.push_back(counts + "; fewer than " + std::to_string(config.minOnsets) +
                                             " in one of them is too few to judge from");
            }

            // -- the verdict --
            // Confidence (one rule): the smaller of two scores, each 0..1. The margin score is how far the deciding
            // number sits from the nearest rule boundary, over 0.25 (a share is only believed when it is clearly
            // across the line). The count score is the onsets of the sparser stem over four times `minOnsets`.
            // Alternating is judged on activity, so its score is the handovers each way over 6, and how far the overlap
            // is under its 15% limit.
            if (alternating) {
                p.relation = "alternating";
                const double each = static_cast<double>(std::min(handoverAB, handoverBA));
                const double room = 1.0 - p.overlapSeconds / (kAlternatingOverlap * shorter);
                p.provenance.confidence = static_cast<float>(std::min(clamp01(each / 6.0), clamp01(room)));
                p.provenance.basis.push_back(std::to_string(handoverAB) + " times " + B.input->key + " starts as " +
                                             A.input->key + " stops and " + std::to_string(handoverBA) + " times the other way, with " +
                                             fixed(p.overlapSeconds, 1) + " seconds of overlap in " + fixed(shorter, 1) +
                                             " seconds of the shorter stem's playing");
            } else if (tooLittle) {
                p.relation = "too little to say";
            } else if (p.expectedByChance) {
                const double countScore = clamp01(static_cast<double>(nS) / (4.0 * static_cast<double>(config.minOnsets)));
                p.provenance.confidence = static_cast<float>(std::min(clamp01(margin / 0.25), countScore));
            } else {
                p.relation = "too little to say";
                p.together.reset();
                p.lagMs.reset();
                p.lagSpreadMs.reset();
            }
            if (!p.expectedByChance) {
                // A share without its chance level says nothing (two stems that never play together).
                p.together.reset();
                p.lagMs.reset();
                p.lagSpreadMs.reset();
            }
            if (p.relation != "alternating" && p.alternation && *p.alternation > 0.0f && starts > 0) {
                p.provenance.basis.push_back(fixed(static_cast<double>(*p.alternation) * 100.0, 0) + "% of the span's starts come as the other stops");
            }

            // -- shared bands --
            if (p.overlapSeconds > 0.0) {
                const auto sa = bandShares(A, both);
                const auto sb = bandShares(B, both);
                const auto& names = analysis::defaultBandNames();
                for (std::size_t k = 0; k < names.size(); ++k) {
                    if (sa[k] >= kBandShare && sb[k] >= kBandShare) {
                        p.sharedBands.emplace_back(names[k]);
                    }
                }
            }
            out.pairs.push_back(std::move(p));
        }
    }

    // ---- contrasts ----
    std::vector<SectionInput> sections;
    for (const auto& s : song.sections) {
        if (s.end > span.start && s.start < span.end) {
            sections.push_back(s);
        }
    }
    std::sort(sections.begin(), sections.end(), [](const SectionInput& a, const SectionInput& b) { return a.start < b.start; });
    if (sections.size() < 2) {
        out.unavailable.push_back({"contrasts between sections",
                                   "Fewer than two sections are known inside the span, so busier, sparser, brighter and "
                                   "darker changes were not looked for."});
    }
    for (const StemData& d : data) {
        const std::string& key = d.input->key;
        for (const auto& seg : d.segs) {
            if (seg.startsHere && seg.start >= span.start + 2.0) {
                out.contrasts.push_back({key, "enters", seg.start});
            }
            if (seg.endsHere && seg.end >= span.start + 2.0) {
                out.contrasts.push_back({key, "exits", seg.end});
            }
        }
        struct Stats {
            double seconds = 0.0;
            double onsetRate = 0.0;
            double hz = 0.0;
            bool hasHz = false;
        };
        auto statsOf = [&](const SectionInput& sec) {
            Stats st;
            st.seconds = 0.0;
            for (const auto& a : d.activity) {
                st.seconds += std::max(0.0, std::min(a.end, sec.end) - std::max(a.start, sec.start));
            }
            if (st.seconds < 1.0) {
                return st;
            }
            std::size_t onsets = 0;
            double hzSum = 0.0;
            double weight = 0.0;
            const std::uint32_t rate = d.input->track->sampleRate();
            for (const auto& f : d.input->track->frames()) {
                const double t = f.timeSeconds + d.input->offsetSeconds;
                if (t < sec.start || t >= sec.end || !inSpans(d.activity, t)) {
                    continue;
                }
                onsets += f.onset ? 1u : 0u;
                if (f.centroid > 0.0f && f.rms > 0.0f && rate > 0) {
                    hzSum += centroidToHz(f.centroid, rate) * static_cast<double>(f.rms);
                    weight += static_cast<double>(f.rms);
                }
            }
            st.onsetRate = static_cast<double>(onsets) / st.seconds;
            if (weight > 0.0) {
                st.hz = hzSum / weight;
                st.hasHz = true;
            }
            return st;
        };
        for (std::size_t i = 1; i < sections.size(); ++i) {
            const double at = sections[i].start;
            if (!(at > span.start && at < span.end)) {
                continue;
            }
            const Stats before = statsOf(sections[i - 1]);
            const Stats after = statsOf(sections[i]);
            if (before.seconds < 1.0 || after.seconds < 1.0) {
                continue; // the stem is not playing in both: that is an entrance or an exit, not a change
            }
            constexpr double kRateRatio = 1.5;
            constexpr double kBrightRatio = 1.3;
            constexpr double kMinRate = 0.5; // per second: under it a rate is not worth a ratio
            if (before.onsetRate >= kMinRate && after.onsetRate >= kMinRate) {
                if (after.onsetRate / before.onsetRate >= kRateRatio) {
                    out.contrasts.push_back({key, "gets busier", at});
                } else if (before.onsetRate / after.onsetRate >= kRateRatio) {
                    out.contrasts.push_back({key, "gets sparser", at});
                }
            } else if (before.onsetRate < kMinRate && after.onsetRate >= kMinRate * kRateRatio) {
                out.contrasts.push_back({key, "gets busier", at});
            } else if (after.onsetRate < kMinRate && before.onsetRate >= kMinRate * kRateRatio) {
                out.contrasts.push_back({key, "gets sparser", at});
            }
            if (before.hasHz && after.hasHz) {
                if (after.hz / before.hz >= kBrightRatio) {
                    out.contrasts.push_back({key, "gets brighter", at});
                } else if (before.hz / after.hz >= kBrightRatio) {
                    out.contrasts.push_back({key, "gets darker", at});
                }
            }
        }
    }
    std::stable_sort(out.contrasts.begin(), out.contrasts.end(), [](const StemContrast& x, const StemContrast& y) { return x.at < y.at; });
    return out;
}

} // namespace avgen::music
