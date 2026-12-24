#include "music/timeline.hpp"

#include "analysis/analyzer.hpp"
#include "analysis/meter.hpp"
#include "music/overview.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace avgen::music {

namespace {

// The order of `kFeatures` is the order of this enum.
enum Id : std::size_t {
    kRms,
    kPeak,
    kLevel,
    kEnergy,
    kOnsetRate,
    kBrightness,
    kBand0, // five bands, the mix's long-term dB
    kRel0 = kBand0 + 5, // five bands, a stem's auto-gained 0..1
    kWidth = kRel0 + 5,
    kActivity,
    kCount
};

constexpr std::array<FeatureInfo, kCount> kFeatures{{
    {"rms", "dB",
     "The window's average level in dB below full scale (power averaged over the window's hops, then converted), "
     "absent for silence.",
     true, true},
    {"peak", "dB",
     "The highest sample level in each hop in dB below full scale (the mean averages the hops' peak power; max is the "
     "loudest hop), absent for silence.",
     true, true},
    {"level", "0..1",
     "How loud the stem is against its own usual loudness, 0 quiet to 1 as loud as it gets, the same reading as the "
     "stem's level signal.",
     false, true},
    {"energy", "0..1",
     "How busy and bright the mix is, from brightness, high-band share, spectral flux, onset rate and width. It ignores "
     "loudness and trails a change by a few seconds.",
     true, false},
    {"onsetRate", "per second",
     "Attacks per second: the mix's broadband onsets, or a stem's own onsets, over windows of at least one hop.", true,
     true},
    {"brightness", "Hz",
     "Where the spectrum's centre of mass sits in Hz, averaged over the window's audible hops (a stem's weighted by "
     "its level).",
     true, true},
    {"bass", "dB",
     "The mix's 20-150 Hz band as a long-term level in dB (smoothed over about a second, not auto-gained), absent for "
     "silence.",
     true, false},
    {"lowMid", "dB",
     "The mix's 150-400 Hz band as a long-term level in dB (smoothed over about a second, not auto-gained), absent for "
     "silence.",
     true, false},
    {"mid", "dB",
     "The mix's 400-2000 Hz band as a long-term level in dB (smoothed over about a second, not auto-gained), absent "
     "for silence.",
     true, false},
    {"highMid", "dB",
     "The mix's 2-6 kHz band as a long-term level in dB (smoothed over about a second, not auto-gained), absent for "
     "silence.",
     true, false},
    {"treble", "dB",
     "The mix's 6-16 kHz band as a long-term level in dB (smoothed over about a second, not auto-gained), absent for "
     "silence.",
     true, false},
    {"bassRelative", "0..1",
     "A stem's 20-150 Hz band as a fraction of the loudest it has recently been (auto-gained, the maximum fading over "
     "about 4 s), so it shows shape and not loudness and cannot be compared between stems.",
     false, true},
    {"lowMidRelative", "0..1",
     "A stem's 150-400 Hz band as a fraction of the loudest it has recently been (auto-gained, the maximum fading over "
     "about 4 s), so it shows shape and not loudness and cannot be compared between stems.",
     false, true},
    {"midRelative", "0..1",
     "A stem's 400-2000 Hz band as a fraction of the loudest it has recently been (auto-gained, the maximum fading "
     "over about 4 s), so it shows shape and not loudness and cannot be compared between stems.",
     false, true},
    {"highMidRelative", "0..1",
     "A stem's 2-6 kHz band as a fraction of the loudest it has recently been (auto-gained, the maximum fading over "
     "about 4 s), so it shows shape and not loudness and cannot be compared between stems.",
     false, true},
    {"trebleRelative", "0..1",
     "A stem's 6-16 kHz band as a fraction of the loudest it has recently been (auto-gained, the maximum fading over "
     "about 4 s), so it shows shape and not loudness and cannot be compared between stems.",
     false, true},
    {"width", "ratio",
     "How far apart left and right are, as side over mid level (0 for the same in both, about 1 for unrelated "
     "channels), absent for a mono source.",
     true, true},
    {"activity", "0..1",
     "The share of the window the stem is playing in, by its activity spans (`activitySpans`'s rule).", false, true},
}};

constexpr double kCentroidLowHz = 20.0; // the analyzer's (analyzer.cpp), to read a stem's log-normalised centroid in Hz
constexpr double kSilentPower = 1e-12;  // -120 dB: under this a window is silent and its dB is absent

double centroidToHz(float normalised, std::uint32_t sampleRate) {
    const double nyquist = static_cast<double>(sampleRate) * 0.5;
    return kCentroidLowHz * std::exp(static_cast<double>(normalised) * std::log(nyquist / kCentroidLowHz));
}

bool isPowerDb(std::size_t id) { return id == kRms || id == kPeak || (id >= kBand0 && id < kBand0 + 5); }

// One source's frames in project time.
struct Source {
    std::string name;
    const analysis::AnalysisTrack* mix = nullptr;
    const analysis::StemTrack* stem = nullptr;
    double offset = 0.0;
    std::vector<double> times; // project seconds, ascending
    double hop = 0.0;
    std::vector<TimeSpan> spans; // a stem's activity
    bool anyStereo = false;
    std::uint32_t rate = 0;
};

// What one series accumulates over a window's frames; windows joined by the request merge by adding.
struct Acc {
    double sum = 0.0;
    double weight = 0.0;
    double max = -std::numeric_limits<double>::infinity();
};

void addFrame(std::size_t id, const Source& src, std::size_t i, Acc& acc) {
    auto put = [&](double value, double weight, double maxValue) {
        acc.sum += value;
        acc.weight += weight;
        acc.max = std::max(acc.max, maxValue);
    };
    if (src.mix != nullptr) {
        const analysis::AnalysisFrame& f = src.mix->frames()[i];
        switch (id) {
        case kRms: put(static_cast<double>(f.rms) * static_cast<double>(f.rms), 1.0, static_cast<double>(f.rms) * static_cast<double>(f.rms)); return;
        case kPeak: put(static_cast<double>(f.peak) * static_cast<double>(f.peak), 1.0, static_cast<double>(f.peak) * static_cast<double>(f.peak)); return;
        case kEnergy: put(static_cast<double>(f.energy), 1.0, static_cast<double>(f.energy)); return;
        case kBrightness:
            if (f.rms > 1e-7f && f.centroidHz > 0.0f) {
                put(static_cast<double>(f.centroidHz), 1.0, static_cast<double>(f.centroidHz));
            }
            return;
        case kWidth:
            if (f.stereo) {
                put(static_cast<double>(f.width), 1.0, static_cast<double>(f.width));
            }
            return;
        default: break;
        }
        if (id >= kBand0 && id < kBand0 + 5 && id - kBand0 < f.bandCount) {
            // The long-term level is on a 0 = -60 dB, 1 = 0 dB scale: back to power for the average. A level of 0 is
            // "at or under -60 dB" and adds no power.
            const double level = static_cast<double>(f.bandLevels[id - kBand0]);
            const double power = level > 0.0 ? std::pow(10.0, (level * 60.0 - 60.0) / 10.0) : 0.0;
            put(power, 1.0, power);
        }
        return;
    }
    const analysis::StemFrame& f = src.stem->frames()[i];
    switch (id) {
    case kRms: put(static_cast<double>(f.rms) * static_cast<double>(f.rms), 1.0, static_cast<double>(f.rms) * static_cast<double>(f.rms)); return;
    case kPeak: put(static_cast<double>(f.peak) * static_cast<double>(f.peak), 1.0, static_cast<double>(f.peak) * static_cast<double>(f.peak)); return;
    case kLevel: put(static_cast<double>(f.level), 1.0, static_cast<double>(f.level)); return;
    case kBrightness:
        if (f.centroid > 0.0f && f.rms > 0.0f && src.rate > 0) {
            const double hz = centroidToHz(f.centroid, src.rate);
            put(hz * static_cast<double>(f.rms), static_cast<double>(f.rms), hz);
        }
        return;
    case kWidth:
        if (f.stereo) {
            put(static_cast<double>(f.width), 1.0, static_cast<double>(f.width));
        }
        return;
    default: break;
    }
    if (id >= kRel0 && id < kRel0 + 5) {
        put(static_cast<double>(f.bands[id - kRel0]), 1.0, static_cast<double>(f.bands[id - kRel0]));
    }
}

bool isOnset(const Source& src, std::size_t i) {
    if (src.mix != nullptr) {
        const auto& f = src.mix->frames()[i];
        return f.causal.valid && f.causal.hit[static_cast<std::size_t>(analysis::HitClass::Onset)];
    }
    return src.stem->frames()[i].onset;
}

// Frames [first, last) whose project time is in [a, b); when there are none and the window's middle is inside the
// source's own span, the nearest single frame, so a window shorter than a hop is not empty between two frames.
std::pair<std::size_t, std::size_t> framesIn(const Source& src, double a, double b, bool nearestIfEmpty) {
    const auto lo = std::lower_bound(src.times.begin(), src.times.end(), a);
    const auto hi = std::lower_bound(src.times.begin(), src.times.end(), b);
    auto first = static_cast<std::size_t>(lo - src.times.begin());
    auto last = static_cast<std::size_t>(hi - src.times.begin());
    if (first < last || !nearestIfEmpty || src.times.empty()) {
        return {first, last};
    }
    const double mid = 0.5 * (a + b);
    if (mid < src.times.front() - 0.5 * src.hop || mid > src.times.back() + 0.5 * src.hop) {
        return {first, first};
    }
    const auto it = std::lower_bound(src.times.begin(), src.times.end(), mid);
    std::size_t k = static_cast<std::size_t>(it - src.times.begin());
    if (k == src.times.size() || (k > 0 && mid - src.times[k - 1] <= src.times[k] - mid)) {
        k = k == 0 ? 0 : k - 1;
    }
    return {k, k + 1};
}

double overlapOf(const std::vector<TimeSpan>& spans, double a, double b) {
    double total = 0.0;
    for (const auto& s : spans) {
        total += std::max(0.0, std::min(s.end, b) - std::max(s.start, a));
    }
    return total;
}

std::string listFeatures() {
    std::string out;
    for (const auto& f : kFeatures) {
        out += (out.empty() ? "" : ", ");
        out += f.name;
    }
    return out;
}

} // namespace

std::span<const FeatureInfo> timelineFeatures() { return {kFeatures.data(), kFeatures.size()}; }

Result<Timeline> songTimeline(const SongInput& song, const TimelineRequest& request) {
    // ---- the request ----
    if (request.sources.empty()) {
        return fail("Name at least one source: \"mix\" or \"stem.<key>\".");
    }
    if (request.features.empty()) {
        return fail("Name at least one feature. They are: " + listFeatures() + ".");
    }
    std::vector<std::size_t> featureIds;
    for (const auto& name : request.features) {
        const auto it = std::find_if(kFeatures.begin(), kFeatures.end(), [&](const FeatureInfo& f) { return f.name == name; });
        if (it == kFeatures.end()) {
            return fail("Unknown feature \"" + name + "\". They are: " + listFeatures() + ".");
        }
        featureIds.push_back(static_cast<std::size_t>(it - kFeatures.begin()));
    }

    std::vector<Source> sources;
    for (const auto& name : request.sources) {
        Source src;
        src.name = name;
        if (name == "mix") {
            if (!song.mix || song.mix->empty()) {
                return fail("There is no analysis of the mix to read.");
            }
            src.mix = song.mix.get();
            const auto& frames = song.mix->frames();
            src.times.reserve(frames.size());
            for (const auto& f : frames) {
                src.times.push_back(f.timeSeconds);
                src.anyStereo = src.anyStereo || f.stereo;
            }
            src.hop = static_cast<double>(song.mix->config().hopSize) / static_cast<double>(song.mix->config().sampleRate);
        } else if (name.rfind("stem.", 0) == 0) {
            const std::string key = name.substr(5);
            const auto it = std::find_if(song.stems.begin(), song.stems.end(), [&](const StemInput& s) { return s.key == key; });
            if (it == song.stems.end()) {
                std::string have = "mix";
                for (const auto& s : song.stems) {
                    have += ", stem." + s.key;
                }
                return fail("Unknown source \"" + name + "\". The sources are: " + have + ".");
            }
            if (!it->track || it->track->frames().empty()) {
                return fail("The stem \"" + key + "\" has no analysis to read.");
            }
            src.stem = it->track.get();
            src.offset = it->offsetSeconds;
            src.rate = it->track->sampleRate();
            src.times.reserve(it->track->frames().size());
            for (const auto& f : it->track->frames()) {
                src.times.push_back(f.timeSeconds + it->offsetSeconds);
                src.anyStereo = src.anyStereo || f.stereo;
            }
            src.hop = it->track->hopSeconds() > 0.0 ? it->track->hopSeconds() : 0.0;
            src.spans = activitySpans(*it);
        } else {
            std::string have = "mix";
            for (const auto& s : song.stems) {
                have += ", stem." + s.key;
            }
            return fail("Unknown source \"" + name + "\". The sources are: " + have + ".");
        }
        sources.push_back(std::move(src));
    }

    double duration = song.durationSeconds;
    if (!(duration > 0.0)) {
        for (const auto& s : sources) {
            if (!s.times.empty()) {
                duration = std::max(duration, s.times.back());
            }
        }
    }
    double start = request.start;
    double end = request.end;
    if (start == 0.0 && end == 0.0) {
        end = duration;
    }
    if (!(end > start)) {
        return fail("The span is empty or backwards: start " + std::to_string(start) + " s, end " + std::to_string(end) +
                    " s.");
    }

    // ---- windows ----
    Timeline out;
    out.resolution = request.resolution;
    std::vector<TimeSpan> base;
    switch (request.resolution) {
    case Resolution::Seconds: {
        if (!(request.stepSeconds > 0.0)) {
            return fail("The step must be more than 0 seconds.");
        }
        const double count = std::ceil((end - start) / request.stepSeconds - 1e-9);
        if (count > 2.0e6) {
            return fail("That is more than two million windows; use a longer step.");
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
            const double a = start + static_cast<double>(i) * request.stepSeconds;
            base.push_back({a, std::min(end, a + request.stepSeconds)});
        }
        break;
    }
    case Resolution::Beat:
    case Resolution::Bar: {
        const auto& beats = song.grid.beats.beatTimes;
        if (beats.empty()) {
            return fail("The song has no beat grid, so there are no beats or bars to use.");
        }
        std::vector<double> edges;
        double lastLength = song.grid.beatSeconds();
        if (request.resolution == Resolution::Beat) {
            edges = beats;
        } else {
            const analysis::Meter meter = song.meter.sanitized();
            edges = meter.barTimes(beats);
            lastLength *= static_cast<double>(meter.beatsPerBar);
        }
        if (edges.empty()) {
            return fail("The song has no beats or bars to use.");
        }
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const double a = edges[i];
            const double b = i + 1 < edges.size() ? edges[i + 1] : a + lastLength;
            const double lo = std::max(a, start);
            const double hi = std::min(b, end);
            if (hi > lo) {
                base.push_back({lo, hi});
            }
        }
        if (base.empty()) {
            return fail("There are no beats or bars inside that span.");
        }
        break;
    }
    case Resolution::Section: {
        std::vector<SectionInput> sections = song.sections;
        std::sort(sections.begin(), sections.end(), [](const SectionInput& a, const SectionInput& b) { return a.start < b.start; });
        for (const auto& s : sections) {
            const double lo = std::max(s.start, start);
            const double hi = std::min(s.end, end);
            if (hi > lo) {
                base.push_back({lo, hi});
            }
        }
        if (base.empty()) {
            return fail("The song has no sections inside that span.");
        }
        break;
    }
    }

    // ---- which series exist ----
    struct Wanted {
        const Source* source;
        std::size_t feature;
    };
    std::vector<Wanted> wanted;
    for (const auto& src : sources) {
        for (const std::size_t id : featureIds) {
            const FeatureInfo& info = kFeatures[id];
            const bool isMix = src.mix != nullptr;
            if ((isMix && !info.mix) || (!isMix && !info.stem)) {
                std::string reason = std::string(info.name) + " is ";
                if (id == kEnergy) {
                    reason += "the mix's composite and is not measured for a stem.";
                } else if (id == kLevel || id == kActivity) {
                    reason += "a stem's own reading and is not measured for the mix.";
                } else if (id >= kBand0 && id < kBand0 + 5) {
                    reason += "the mix's long-term band level; a stem has the auto-gained " + std::string(info.name) + "Relative.";
                } else {
                    reason += "a stem's auto-gained band; the mix has the long-term " +
                              std::string(kFeatures[id - kRel0 + kBand0].name) + " in dB.";
                }
                out.unavailable.push_back({src.name + " " + std::string(info.name), reason});
                continue;
            }
            if (id == kWidth && !src.anyStereo) {
                out.unavailable.push_back({src.name + " width", "The source is mono, so it has no width."});
                continue;
            }
            wanted.push_back({&src, id});
        }
    }

    // ---- join so that windows x series fits ----
    const std::size_t seriesCount = wanted.size();
    std::size_t joined = 1;
    if (seriesCount > 0) {
        if (request.maxPoints < seriesCount) {
            return fail("maxPoints (" + std::to_string(request.maxPoints) + ") is less than the number of series (" +
                        std::to_string(seriesCount) + ").");
        }
        const std::size_t perSeries = request.maxPoints / seriesCount;
        joined = std::max<std::size_t>(1, (base.size() + perSeries - 1) / perSeries);
    }
    out.joined = joined;
    for (std::size_t i = 0; i < base.size(); i += joined) {
        out.windows.push_back({base[i].start, base[std::min(i + joined, base.size()) - 1].end});
    }

    // ---- the series ----
    for (const auto& w : wanted) {
        const Source& src = *w.source;
        const std::size_t id = w.feature;
        TimelineSeries s;
        s.source = src.name;
        s.feature = std::string(kFeatures[id].name);
        s.unit = std::string(kFeatures[id].unit);
        for (std::size_t g = 0; g < out.windows.size(); ++g) {
            Acc acc;
            const std::size_t from = g * joined;
            const std::size_t to = std::min(from + joined, base.size());
            for (std::size_t k = from; k < to; ++k) {
                const double a = base[k].start;
                const double b = base[k].end;
                if (id == kActivity) {
                    const double ov = overlapOf(src.spans, a, b);
                    acc.sum += ov;
                    acc.weight += b - a;
                    acc.max = std::max(acc.max, ov > 0.0 ? 1.0 : 0.0);
                } else if (id == kOnsetRate) {
                    const auto [first, last] = framesIn(src, a, b, false);
                    const double mid = 0.5 * (a + b);
                    const bool inside = !src.times.empty() && mid >= src.times.front() - 0.5 * src.hop &&
                                        mid <= src.times.back() + 0.5 * src.hop;
                    if (!inside) {
                        continue;
                    }
                    std::size_t count = 0;
                    for (std::size_t i = first; i < last; ++i) {
                        count += isOnset(src, i) ? 1u : 0u;
                    }
                    const double seconds = std::max(b - a, src.hop); // a window under one hop is rated over one hop
                    acc.sum += static_cast<double>(count);
                    acc.weight += seconds;
                    acc.max = std::max(acc.max, static_cast<double>(count) / seconds);
                } else {
                    const auto [first, last] = framesIn(src, a, b, true);
                    for (std::size_t i = first; i < last; ++i) {
                        addFrame(id, src, i, acc);
                    }
                }
            }
            std::optional<float> mean;
            std::optional<float> max;
            if (acc.weight > 0.0) {
                if (isPowerDb(id)) {
                    const double power = acc.sum / acc.weight;
                    if (power > kSilentPower) {
                        mean = static_cast<float>(10.0 * std::log10(power));
                    }
                    if (acc.max > kSilentPower) {
                        max = static_cast<float>(10.0 * std::log10(acc.max));
                    }
                } else {
                    mean = static_cast<float>(acc.sum / acc.weight);
                    if (std::isfinite(acc.max)) {
                        max = static_cast<float>(acc.max);
                    }
                }
            }
            s.mean.push_back(mean);
            s.max.push_back(max);
        }
        out.series.push_back(std::move(s));
    }
    return out;
}

} // namespace avgen::music
