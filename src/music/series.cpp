#include "music/series.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::music::detail {

std::size_t MixSeries::indexAt(double seconds) const {
    if (count == 0 || !(seconds > 0.0)) {
        return 0;
    }
    return std::min(count - 1, static_cast<std::size_t>(seconds / windowSeconds));
}

MixSeries buildMixSeries(const analysis::AnalysisTrack& mix, double windowSeconds, double silenceFloorDb) {
    MixSeries s;
    s.windowSeconds = windowSeconds;
    const auto& frames = mix.frames();
    if (frames.empty() || !(windowSeconds > 0.0)) {
        return s;
    }
    s.count = static_cast<std::size_t>(frames.back().timeSeconds / windowSeconds) + 1;
    s.levelDb.assign(s.count, MixSeries::kFloorDb);
    s.bassDb.assign(s.count, MixSeries::kFloorDb);
    s.brightnessHz.assign(s.count, 0.0);
    s.onsetRate.assign(s.count, 0.0);
    s.width.assign(s.count, 0.0);
    s.silent.assign(s.count, true);

    struct Acc {
        double power = 0.0, bass = 0.0, hz = 0.0, hzWeight = 0.0, width = 0.0;
        std::size_t frames = 0, onsets = 0, stereo = 0;
        double loudestDb = MixSeries::kFloorDb;
    };
    std::vector<Acc> acc(s.count);
    for (const auto& f : frames) {
        auto& a = acc[std::min(s.count - 1, static_cast<std::size_t>(std::max(0.0, f.timeSeconds) / windowSeconds))];
        const double rms = static_cast<double>(f.rms);
        ++a.frames;
        a.power += rms * rms;
        a.loudestDb = std::max(a.loudestDb, rms > 0.0 ? 20.0 * std::log10(rms) : MixSeries::kFloorDb);
        const double bassDb = f.causal.valid ? static_cast<double>(f.causal.bassDb)
                                             : static_cast<double>(f.bandLevels[0]) * 60.0 - 60.0; // the smoothed band
        a.bass += std::pow(10.0, bassDb / 10.0);
        if (rms > 1e-4 && f.centroidHz > 0.0f) {
            a.hz += static_cast<double>(f.centroidHz) * rms;
            a.hzWeight += rms;
        }
        a.onsets += (f.causal.valid ? f.causal.hit[static_cast<std::size_t>(analysis::HitClass::Onset)] : f.onset) ? 1u : 0u;
        if (f.stereo) {
            a.width += static_cast<double>(f.width);
            ++a.stereo;
        }
    }
    for (std::size_t i = 0; i < s.count; ++i) {
        const Acc& a = acc[i];
        if (a.frames == 0) {
            continue;
        }
        const double n = static_cast<double>(a.frames);
        s.silent[i] = a.loudestDb < silenceFloorDb;
        s.levelDb[i] = a.power > 0.0 ? std::max(MixSeries::kFloorDb, 10.0 * std::log10(a.power / n)) : MixSeries::kFloorDb;
        s.bassDb[i] = a.bass > 0.0 ? std::max(MixSeries::kFloorDb, 10.0 * std::log10(a.bass / n)) : MixSeries::kFloorDb;
        s.brightnessHz[i] = a.hzWeight > 0.0 ? a.hz / a.hzWeight : 0.0;
        s.onsetRate[i] = static_cast<double>(a.onsets) / windowSeconds;
        if (a.stereo > 0) {
            s.width[i] = a.width / static_cast<double>(a.stereo);
            s.stereo = true;
        }
    }
    return s;
}

double barSecondsOf(const SongInput& song, double fallback, double minConfidence, bool& grid) {
    const auto& b = song.grid.beats;
    const double bpm = static_cast<double>(b.tempoBpm);
    grid = b.beatTimes.size() >= 16 && bpm >= 40.0 && bpm <= 240.0 &&
           (song.grid.manual || static_cast<double>(b.confidence) >= minConfidence);
    if (!grid) {
        return fallback;
    }
    return 60.0 / bpm * static_cast<double>(song.meter.sanitized().beatsPerBar);
}

double medianOf(std::vector<double> v) {
    return percentileOf(std::move(v), 0.5);
}

double percentileOf(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    const double pos = std::clamp(p, 0.0, 1.0) * static_cast<double>(v.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = std::min(v.size() - 1, lo + 1);
    return v[lo] + (v[hi] - v[lo]) * (pos - static_cast<double>(lo));
}

} // namespace avgen::music::detail
