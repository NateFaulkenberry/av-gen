#include "music/overview.hpp"

#include "analysis/analyzer.hpp"
#include "analysis/meter.hpp"
#include "analysis/span_profile.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::music {

namespace {

// `Analyzer` writes `StemFrame::centroid` as log(centroidHz / 20 Hz) / log(nyquist / 20 Hz), clamped to 0..1
// (analyzer.cpp: kCentroidLowHz, centroidLogRange). This is that mapping run backwards; the 20 Hz is the analyzer's.
constexpr double kCentroidLowHz = 20.0;

double centroidToHz(float normalised, std::uint32_t sampleRate) {
    const double nyquist = static_cast<double>(sampleRate) * 0.5;
    return kCentroidLowHz * std::exp(static_cast<double>(normalised) * std::log(nyquist / kCentroidLowHz));
}

double amplitudeDb(double amplitude) {
    return amplitude > 0.0 ? 20.0 * std::log10(amplitude) : -std::numeric_limits<double>::infinity();
}

double hopOf(const analysis::StemTrack& track) {
    if (track.hopSeconds() > 0.0) {
        return track.hopSeconds();
    }
    const auto& f = track.frames();
    return f.size() > 1 ? f[1].timeSeconds - f[0].timeSeconds : 0.0;
}

double overlapOf(const std::vector<TimeSpan>& spans, double a, double b) {
    double total = 0.0;
    for (const auto& s : spans) {
        total += std::max(0.0, std::min(s.end, b) - std::max(s.start, a));
    }
    return total;
}

} // namespace

std::vector<TimeSpan> activitySpans(const StemInput& stem, const ActivityConfig& config) {
    if (!stem.track || stem.track->frames().empty()) {
        return {};
    }
    const auto& frames = stem.track->frames();
    const double hop = hopOf(*stem.track);
    double peakDb = -std::numeric_limits<double>::infinity();
    for (const auto& f : frames) {
        peakDb = std::max(peakDb, amplitudeDb(static_cast<double>(f.rms)));
    }
    if (!(peakDb >= static_cast<double>(config.floorDb))) {
        return {}; // the loudest hop is under the floor: the stem is silent
    }
    const double onDb = std::max(peakDb - static_cast<double>(config.belowPeakDb), static_cast<double>(config.floorDb));
    const double offDb = onDb - static_cast<double>(config.hysteresisDb);

    // A frame stands for the hop around its centre.
    std::vector<TimeSpan> spans;
    bool active = false;
    for (const auto& f : frames) {
        const double db = amplitudeDb(static_cast<double>(f.rms));
        const double t = f.timeSeconds + stem.offsetSeconds;
        if (!active && db >= onDb) {
            active = true;
            spans.push_back({t - 0.5 * hop, t + 0.5 * hop});
        } else if (active && db >= offDb) {
            spans.back().end = t + 0.5 * hop;
        } else if (active) {
            active = false;
        }
    }
    std::vector<TimeSpan> joined;
    for (const auto& s : spans) {
        if (!joined.empty() && s.start - joined.back().end < config.joinGapSeconds) {
            joined.back().end = s.end;
        } else {
            joined.push_back(s);
        }
    }
    std::vector<TimeSpan> out;
    for (const auto& s : joined) {
        if (s.seconds() >= config.minSpanSeconds) {
            out.push_back(s);
        }
    }
    return out;
}

namespace {

StemSummary summariseStem(const StemInput& stem, const ActivityConfig& config, double duration,
                          std::vector<Unavailable>& unavailable) {
    StemSummary out;
    out.key = stem.key;
    out.label = stem.label;
    out.role = stem.role;
    if (!stem.track || stem.track->frames().empty()) {
        out.note = "This stem could not be analysed, so nothing about it was measured.";
        unavailable.push_back({"stems." + stem.key, out.note});
        return out;
    }
    out.active = activitySpans(stem, config);
    double total = 0.0;
    for (const auto& s : out.active) {
        total += s.seconds();
    }
    out.activeShare = duration > 0.0 ? static_cast<float>(std::min(1.0, total / duration)) : 0.0f;
    if (out.active.empty()) {
        std::size_t hits = 0;
        for (const auto& f : stem.track->frames()) {
            hits += f.onset ? 1u : 0u;
        }
        out.note = hits > 0 ? "This stem plays only short, separate hits (" + std::to_string(hits) +
                                  "), each too brief to count as a stretch of playing."
                            : "This stem is silent: no part of it is above the activity floor.";
        unavailable.push_back({"stems." + stem.key, out.note});
        return out;
    }
    out.firstEntry = out.active.front().start;
    out.lastExit = out.active.back().end;

    // Over the active frames only (project time inside an active span).
    const auto& frames = stem.track->frames();
    const std::uint32_t rate = stem.track->sampleRate();
    std::size_t span = 0;
    std::size_t onsets = 0;
    double power = 0.0;
    double peak = 0.0;
    std::size_t count = 0;
    double hzSum = 0.0;
    double weight = 0.0;
    for (const auto& f : frames) {
        const double t = f.timeSeconds + stem.offsetSeconds;
        while (span < out.active.size() && out.active[span].end <= t) {
            ++span;
        }
        if (span == out.active.size()) {
            break;
        }
        if (t < out.active[span].start) {
            continue;
        }
        ++count;
        onsets += f.onset ? 1u : 0u;
        const double rms = static_cast<double>(f.rms);
        power += rms * rms;
        peak = std::max(peak, rms);
        if (f.centroid > 0.0f && rms > 0.0 && rate > 0) {
            // Weighted by level (the hop's rms): a quiet tail does not pull a stem's brightness towards where it hisses.
            hzSum += centroidToHz(f.centroid, rate) * rms;
            weight += rms;
        }
    }
    if (total > 0.0) {
        out.onsetsPerSecond = static_cast<float>(static_cast<double>(onsets) / total);
    }
    if (count > 0 && power > 0.0) {
        out.meanRmsDb = static_cast<float>(10.0 * std::log10(power / static_cast<double>(count)));
        out.peakRmsDb = static_cast<float>(amplitudeDb(peak));
    }
    if (weight > 0.0) {
        out.brightnessHz = static_cast<float>(hzSum / weight);
    } else {
        unavailable.push_back({"stems." + stem.key + ".brightnessHz", "The stem has no spectrum while it plays."});
    }
    return out;
}

} // namespace

SongOverview songOverview(const SongInput& song, const ActivityConfig& activity) {
    SongOverview o;
    o.durationSeconds = song.durationSeconds;
    if (!(o.durationSeconds > 0.0) && song.mix && !song.mix->empty()) {
        o.durationSeconds = song.mix->frames().back().timeSeconds;
    }

    // ---- tempo and meter ----
    const auto& beats = song.grid.beats;
    if (song.grid.empty() || !(beats.tempoBpm > 0.0f)) {
        o.unavailable.push_back(
            {"tempoBpm", "There is no beat grid: the beat tracker found too few beats, or none has been run."});
        o.tempo.source = "none";
        o.tempo.basis = {"no beat grid"};
    } else {
        const double bpm = static_cast<double>(beats.tempoBpm);
        o.tempoBpm = bpm;
        if (song.grid.manual) {
            o.tempo.kind = ValueKind::Stated;
            o.tempo.source = "the project's manual beat clock";
        } else {
            o.tempo.kind = ValueKind::Estimated;
            o.tempo.source = !song.grid.stored.empty()   ? "stored beats (" + song.grid.stored + ")"
                             : song.grid.sourceKey.empty() ? "beat tracker on the mix"
                                                           : "beat tracker on stem." + song.grid.sourceKey;
            o.tempo.confidence = beats.confidence;
        }
        o.tempo.basis = {std::to_string(beats.beatTimes.size()) + " beats tracked"};
        for (const double alt : {bpm * 0.5, bpm * 2.0}) {
            if (alt >= 40.0 && alt <= 240.0) {
                o.tempo.alternatives.push_back(alt);
            }
        }
    }
    const analysis::Meter meter = song.meter.sanitized();
    o.beatsPerBar = meter.beatsPerBar;
    if (song.beatsPerBarStated) {
        o.meter.kind = ValueKind::Stated;
        o.meter.source = "set by a person";
        o.meter.basis = {"beats per bar stated in the project"};
    } else if (song.grid.beatsPerBar > 0) {
        // ADR-3204: counted by the model between its own bar lines and kept in the project.
        o.meter.kind = ValueKind::Model;
        o.meter.source = "stored beats (" + song.grid.stored + ")";
        o.meter.basis = {"beats per bar counted between the model's bar lines (four bars in five agree)"};
    } else {
        o.meter.kind = ValueKind::Default;
        o.meter.source = "engine default";
        o.meter.basis = {"the engine does not detect beats per bar; it assumes " + std::to_string(meter.beatsPerBar)};
    }

    // ---- stems ----
    std::vector<std::vector<TimeSpan>> spans;
    for (const auto& stem : song.stems) {
        o.stems.push_back(summariseStem(stem, activity, o.durationSeconds, o.unavailable));
        spans.push_back(o.stems.back().active);
    }

    // ---- sections ----
    bool barsMissing = false;
    std::vector<std::vector<bool>> activeIn(song.stems.size());
    for (std::size_t i = 0; i < song.sections.size(); ++i) {
        const SectionInput& sec = song.sections[i];
        SectionSummary s;
        s.section = sec;
        if (song.mix && !song.mix->empty()) {
            const auto p = analysis::profileSpan(*song.mix, sec.start, sec.end);
            if (p.measured()) {
                s.energy = p.energy;
                s.onsetsPerSecond = p.onsetRate;
                s.brightnessHz = p.brightnessHz;
            } else {
                o.unavailable.push_back({"sections." + sec.id, "The mix has no analysis frames inside this section."});
            }
        } else {
            o.unavailable.push_back(
                {"sections." + sec.id,
                 "There is no analysis of the mix, so energy, onset rate and brightness were not measured."});
        }
        if (!song.grid.empty() && sec.end > sec.start) {
            const double period = song.grid.beatSeconds();
            const double a = analysis::clockBeatsAt(beats.beatTimes, period, sec.start);
            const double b = analysis::clockBeatsAt(beats.beatTimes, period, sec.end);
            s.bars = (b - a) / static_cast<double>(meter.beatsPerBar);
        } else {
            barsMissing = true;
        }
        const double length = sec.end - sec.start;
        for (std::size_t k = 0; k < song.stems.size(); ++k) {
            const bool on = length > 0.0 && overlapOf(spans[k], sec.start, sec.end) >= 0.5 * length;
            activeIn[k].push_back(on);
            if (on) {
                s.activeStems.push_back(song.stems[k].key);
                // The first section has nothing before it to enter from.
                if (i > 0 && !activeIn[k][i - 1]) {
                    s.entering.push_back(song.stems[k].key);
                }
            } else if (i > 0 && activeIn[k][i - 1]) {
                s.leaving.push_back(song.stems[k].key);
            }
        }
        o.sections.push_back(std::move(s));
    }
    if (barsMissing) {
        o.unavailable.push_back({"sections.bars", "There is no beat grid, so bars cannot be counted."});
    }
    return o;
}

} // namespace avgen::music
