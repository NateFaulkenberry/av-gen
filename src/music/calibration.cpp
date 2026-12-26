#include "music/calibration.hpp"

#include "music/song_answers.hpp"

#include <algorithm>
#include <cmath>
#include <span>

namespace avgen::music {

namespace {

struct Knot {
    double raw;
    double told;
};

// Shares right on the annotated songs (docs/music-intelligence/05-evaluation.md, "Confidence"). Each value is the mean
// of the groups' shares, so a large set does not speak for the others.
constexpr Knot kBeats[] = {{0.0, 0.10}, {0.1, 0.10}, {0.2, 0.30}, {0.3, 0.58}, {0.4, 0.60}, {1.0, 0.60}};
constexpr Knot kBarLines[] = {{0.0, 0.25}, {0.85, 0.25}, {0.95, 0.64}, {1.0, 0.64}};
constexpr Knot kSectionStart[] = {{0.0, 0.10}, {0.1, 0.20}, {0.2, 0.30}, {0.3, 0.45}, {0.4, 0.55}, {1.0, 0.55}};
constexpr Knot kKey[] = {{0.0, 0.15}, {0.15, 0.35}, {0.4, 0.50}, {0.65, 0.65}, {1.0, 0.65}};
// Nothing real tests these: they keep their order and stop short of "high".
constexpr Knot kSectionLabel[] = {{0.0, 0.0}, {0.5, 0.5}, {1.0, 0.5}};
constexpr Knot kGeneratedOnly[] = {{0.0, 0.0}, {0.7, 0.7}, {1.0, 0.7}};

constexpr double kAppleSectionStart = 0.65;

double along(std::span<const Knot> knots, double raw) {
    if (!std::isfinite(raw)) {
        return 0.0;
    }
    const double x = std::clamp(raw, 0.0, 1.0);
    for (std::size_t i = 1; i < knots.size(); ++i) {
        if (x <= knots[i].raw) {
            const Knot& a = knots[i - 1];
            const Knot& b = knots[i];
            return a.told + (b.told - a.told) * (x - a.raw) / (b.raw - a.raw);
        }
    }
    return knots.back().told;
}

bool measuredElsewhere(const analysis::TrackedGrid& grid) { return grid.manual || grid.stored == kSourceBeatThis; }

} // namespace

double toldConfidence(Claim claim, double raw) {
    switch (claim) {
    case Claim::Beats: return along(kBeats, raw);
    case Claim::BarLines: return along(kBarLines, raw);
    case Claim::SectionStart: return along(kSectionStart, raw);
    case Claim::SectionLabel: return along(kSectionLabel, raw);
    case Claim::Key: return along(kKey, raw);
    case Claim::StructuralEvent:
    case Claim::StemRelation: return along(kGeneratedOnly, raw);
    }
    return 0.0;
}

double toldAppleSectionStart() { return kAppleSectionStart; }

double toldBeats(const analysis::TrackedGrid& grid, double raw) {
    return measuredElsewhere(grid) ? raw : toldConfidence(Claim::Beats, raw);
}

double toldBarLines(const analysis::TrackedGrid& grid, double raw) {
    return measuredElsewhere(grid) ? raw : toldConfidence(Claim::BarLines, raw);
}

} // namespace avgen::music
