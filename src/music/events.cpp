#include "music/events.hpp"

#include "music/series.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <optional>
#include <cmath>
#include <limits>

namespace avgen::music {

namespace {

using detail::MixSeries;

constexpr double kEpsilon = 1e-9;

// Slope of the straight line through the values in [i - half, i + half] that are `ok`, per second; absent when fewer
// than three of them are.
std::optional<double> slopeAt(const std::vector<double>& v, const std::vector<bool>& ok, std::size_t i, std::size_t half,
                              double windowSeconds) {
    const std::size_t lo = i >= half ? i - half : 0;
    const std::size_t hi = std::min(v.size() - 1, i + half);
    double n = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    for (std::size_t k = lo; k <= hi; ++k) {
        if (!ok[k]) {
            continue;
        }
        const double x = static_cast<double>(k);
        n += 1.0;
        sx += x;
        sy += v[k];
        sxx += x * x;
        sxy += x * v[k];
    }
    const double denom = n * sxx - sx * sx;
    if (n < 3.0 || denom < kEpsilon) {
        return std::nullopt;
    }
    return (n * sxy - sx * sy) / denom / windowSeconds;
}

std::vector<double> smooth3(const std::vector<double>& v, const std::vector<bool>& ok) {
    std::vector<double> out(v.size(), MixSeries::kFloorDb);
    for (std::size_t i = 0; i < v.size(); ++i) {
        double sum = 0.0, n = 0.0;
        for (std::size_t k = i > 0 ? i - 1 : 0; k <= std::min(v.size() - 1, i + 1); ++k) {
            if (ok[k]) {
                sum += v[k];
                n += 1.0;
            }
        }
        out[i] = n > 0.0 ? sum / n : MixSeries::kFloorDb;
    }
    return out;
}

double medianOver(const std::vector<double>& v, const std::vector<bool>& ok, std::size_t a, std::size_t b) {
    std::vector<double> in;
    for (std::size_t i = a; i < b && i < v.size(); ++i) {
        if (ok[i]) {
            in.push_back(v[i]);
        }
    }
    return in.empty() ? MixSeries::kFloorDb : detail::medianOf(std::move(in));
}

struct Run {
    std::size_t a = 0, b = 0; // windows, inclusive
};

std::vector<Run> runsOf(const std::vector<bool>& flag, std::size_t gapWindows) {
    std::vector<Run> runs;
    for (std::size_t i = 0; i < flag.size(); ++i) {
        if (!flag[i]) {
            continue;
        }
        if (!runs.empty() && i - runs.back().b - 1 <= gapWindows) {
            runs.back().b = i;
        } else {
            runs.push_back({i, i});
        }
    }
    return runs;
}

// A stem as windows of the same width as the mix's: its level, the log of its brightness, and its onsets.
struct StemWindows {
    std::vector<double> levelDb, lnHz, onsetRate;
    std::vector<bool> active, ok;
};

StemWindows stemWindows(const StemInput& stem, const std::vector<TimeSpan>& spans, double window, std::size_t count) {
    StemWindows w;
    w.levelDb.assign(count, MixSeries::kFloorDb);
    w.lnHz.assign(count, 0.0);
    w.onsetRate.assign(count, 0.0);
    w.active.assign(count, false);
    w.ok.assign(count, false);
    if (!stem.track) {
        return w;
    }
    struct Acc {
        double power = 0.0, ln = 0.0, weight = 0.0;
        std::size_t frames = 0, onsets = 0;
    };
    std::vector<Acc> acc(count);
    const double nyquist = static_cast<double>(stem.track->sampleRate()) * 0.5;
    for (const auto& f : stem.track->frames()) {
        const double t = f.timeSeconds + stem.offsetSeconds;
        if (t < 0.0) {
            continue;
        }
        const auto i = static_cast<std::size_t>(t / window);
        if (i >= count) {
            break;
        }
        const double rms = static_cast<double>(f.rms);
        ++acc[i].frames;
        acc[i].power += rms * rms;
        acc[i].onsets += f.onset ? 1u : 0u;
        if (rms > 1e-4 && f.centroid > 0.0f && nyquist > 20.0) {
            const double hz = 20.0 * std::exp(static_cast<double>(f.centroid) * std::log(nyquist / 20.0));
            acc[i].ln += std::log(hz) * rms;
            acc[i].weight += rms;
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (acc[i].frames == 0) {
            continue;
        }
        const double n = static_cast<double>(acc[i].frames);
        w.levelDb[i] = acc[i].power > 0.0 ? 10.0 * std::log10(acc[i].power / n) : MixSeries::kFloorDb;
        w.onsetRate[i] = static_cast<double>(acc[i].onsets) / window;
        if (acc[i].weight > 0.0) {
            w.lnHz[i] = acc[i].ln / acc[i].weight;
            w.ok[i] = true;
        }
        const double mid = (static_cast<double>(i) + 0.5) * window;
        w.active[i] = std::any_of(spans.begin(), spans.end(), [&](const TimeSpan& s) { return s.start <= mid && mid < s.end; });
    }
    return w;
}

std::string seconds(double t) { return fmt::format("{:.1f} s", t); }

std::string joinKeys(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        out += (i ? ", " : "") + v[i];
    }
    return out;
}

} // namespace

const char* eventTypeName(EventType type) {
    switch (type) {
    case EventType::Entrance: return "entrance";
    case EventType::Exit: return "exit";
    case EventType::Silence: return "silence";
    case EventType::Build: return "build";
    case EventType::Drop: return "drop";
    case EventType::Break: return "break";
    }
    return "silence";
}

std::vector<MusicEvent> findSilences(const SongInput& song, const EventsConfig& cfg) {
    std::vector<MusicEvent> found;
    const bool haveMix = song.mix && !song.mix->empty();
    double duration = song.durationSeconds;
    if (!(duration > 0.0) && haveMix) {
        duration = song.mix->frames().back().timeSeconds;
    }
    if (haveMix) {
        const auto& frames = song.mix->frames();
        const double hop = frames.size() > 1 ? frames[1].timeSeconds - frames[0].timeSeconds : 0.0;
        const double floorRms = std::pow(10.0, cfg.silenceFloorDb / 20.0);
        std::size_t i = 0;
        while (i < frames.size()) {
            if (!(static_cast<double>(frames[i].rms) < floorRms)) {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j + 1 < frames.size() && static_cast<double>(frames[j + 1].rms) < floorRms) {
                ++j;
            }
            const double a = frames[i].timeSeconds - 0.5 * hop;
            const double b = frames[j].timeSeconds + 0.5 * hop;
            // The song's own beginning and end are not silences inside it.
            if (b - a >= cfg.minSilenceSeconds && a > cfg.edgeGraceSeconds && b < duration - cfg.edgeGraceSeconds) {
                MusicEvent e;
                e.type = EventType::Silence;
                e.span = {a, b};
                e.provenance.kind = ValueKind::Measured;
                e.provenance.source = "engine: rules";
                e.provenance.confidence = 0.9f;
                e.provenance.basis = {fmt::format("the whole mix is under {:.0f} dBFS from {} to {}", cfg.silenceFloorDb, seconds(a), seconds(b))};
                found.push_back(std::move(e));
            }
            i = j + 1;
        }
    }
    return found;
}

EventsResult findEvents(const SongInput& song, const EventsConfig& cfg) {
    EventsResult out;
    out.barSeconds = detail::barSecondsOf(song, cfg.fallbackBarSeconds, cfg.minGridConfidence, out.barsFromBeatGrid);
    const double bar = out.barSeconds;

    const bool haveMix = song.mix && !song.mix->empty();
    double duration = song.durationSeconds;
    if (!(duration > 0.0) && haveMix) {
        duration = song.mix->frames().back().timeSeconds;
    }

    std::vector<std::vector<TimeSpan>> spans;
    for (const StemInput& s : song.stems) {
        spans.push_back(activitySpans(s, cfg.activity));
        if (!s.track) {
            out.unavailable.push_back({"stems." + s.key, "This stem could not be analysed, so it has no entrances or exits."});
        }
    }
    if (!haveMix) {
        out.unavailable.push_back({"silence, build, break, drop", "There is no analysis of the mix, so only stems' entrances and exits were looked for."});
    }
    if (song.stems.empty()) {
        out.unavailable.push_back({"entrance, exit", "There are no stems, so no part's entrances and exits were looked for; builds, breaks, drops and silences come from the mix alone."});
    }

    // ---- silence --------------------------------------------------------------------------------------------------
    for (MusicEvent& e : findSilences(song, cfg)) {
        out.events.push_back(std::move(e));
    }

    // ---- entrances and exits --------------------------------------------------------------------------------------
    // When every stem goes quiet together the event is the silence, not one exit and one entrance per stem.
    const auto inSilence = [&](double t, bool atEnd) {
        for (MusicEvent& e : out.events) {
            if (e.type != EventType::Silence) {
                continue;
            }
            if (std::abs(t - (atEnd ? e.span.end : e.span.start)) <= 0.75) {
                return &e;
            }
        }
        return static_cast<MusicEvent*>(nullptr);
    };
    for (std::size_t k = 0; k < song.stems.size(); ++k) {
        const StemInput& s = song.stems[k];
        const std::string who = s.label.empty() ? s.key : s.label;
        for (const TimeSpan& sp : spans[k]) {
            if (sp.start > cfg.edgeGraceSeconds) {
                if (MusicEvent* quiet = inSilence(sp.start, true)) {
                    quiet->stems.push_back(s.key);
                } else {
                    MusicEvent e;
                    e.type = EventType::Entrance;
                    e.span = {sp.start, sp.start};
                    e.stems = {s.key};
                    e.provenance.kind = ValueKind::Estimated;
                    e.provenance.source = "engine: rules";
                    e.provenance.confidence = 0.8f;
                    e.provenance.basis = {fmt::format("{} starts playing at {}: its level rises to within {:.0f} dB of its own loudest", who,
                                                      seconds(sp.start), cfg.activity.belowPeakDb)};
                    out.events.push_back(std::move(e));
                }
            }
            if (duration <= 0.0 || sp.end < duration - cfg.edgeGraceSeconds) {
                if (MusicEvent* quiet = inSilence(sp.end, false)) {
                    quiet->stems.push_back(s.key);
                } else {
                    MusicEvent e;
                    e.type = EventType::Exit;
                    e.span = {sp.end, sp.end};
                    e.stems = {s.key};
                    e.provenance.kind = ValueKind::Estimated;
                    e.provenance.source = "engine: rules";
                    e.provenance.confidence = 0.8f;
                    e.provenance.basis = {fmt::format("{} stops playing at {}: its level falls more than {:.0f} dB under its own loudest", who,
                                                      seconds(sp.end), cfg.activity.belowPeakDb)};
                    out.events.push_back(std::move(e));
                }
            }
        }
    }
    for (MusicEvent& e : out.events) {
        if (e.type == EventType::Silence) {
            std::sort(e.stems.begin(), e.stems.end());
            e.stems.erase(std::unique(e.stems.begin(), e.stems.end()), e.stems.end());
        }
    }

    // ---- builds, breaks and drops, from the mix --------------------------------------------------------------------
    if (haveMix) {
        const MixSeries mix = detail::buildMixSeries(*song.mix, cfg.windowSeconds, cfg.silenceFloorDb);
        const double W = mix.windowSeconds;
        const std::size_t n = mix.count;
        const auto windowsOf = [&](double s) { return static_cast<std::size_t>(std::max(1.0, std::ceil(s / W - 1e-9))); };

        // Where the mix is silent, or within two windows of it, nothing is read: a fade out of silence is not a rise.
        std::vector<bool> valid(n, true);
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t k = i >= 2 ? i - 2 : 0; k <= std::min(n - 1, i + 2); ++k) {
                if (mix.silent[k]) {
                    valid[i] = false;
                }
            }
        }
        std::vector<bool> hasSound(n);
        std::vector<double> lnHz(n, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            hasSound[i] = !mix.silent[i] && mix.brightnessHz[i] > 0.0;
            lnHz[i] = hasSound[i] ? std::log(mix.brightnessHz[i]) : 0.0;
        }

        // ---- readings of a rise ----
        enum Reading { kLevel, kBrightness, kOnsets, kBassLeaving, kRiser, kReadings };
        const char* readingName[kReadings] = {"the level rises", "the sound gets brighter", "the notes come faster", "the low end thins out",
                                              "a riser-like part swells"};
        std::vector<std::vector<bool>> reading(kReadings, std::vector<bool>(n, false));
        for (std::size_t i = 0; i < n; ++i) {
            if (!valid[i]) {
                continue;
            }
            const auto level = slopeAt(mix.levelDb, valid, i, 2, W);
            const auto bright = slopeAt(lnHz, hasSound, i, 2, W);
            const auto rate = slopeAt(mix.onsetRate, valid, i, 2, W);
            const auto bass = slopeAt(mix.bassDb, valid, i, 2, W);
            reading[kLevel][i] = level && *level >= cfg.levelRiseDbPerS;
            reading[kBrightness][i] = bright && *bright >= cfg.brightnessRisePerS;
            if (rate) {
                double around = 0.0, cnt = 0.0;
                for (std::size_t k = i >= 2 ? i - 2 : 0; k <= std::min(n - 1, i + 2); ++k) {
                    around += mix.onsetRate[k];
                    cnt += 1.0;
                }
                const double mean = around / cnt;
                reading[kOnsets][i] = *rate >= cfg.onsetRiseMinPerS && *rate >= cfg.onsetRiseRelative * std::max(mean, 2.0);
            }
            reading[kBassLeaving][i] = bass && *bass <= -cfg.bassFallDbPerS && level && *level >= -0.1;
        }
        // A riser-like stem: it plays, its level and its brightness both climb, and it has few onsets (a swell, not a
        // pattern). Which stems, so the build can name them.
        std::vector<std::vector<bool>> stemRising(song.stems.size(), std::vector<bool>(n, false));
        std::vector<StemWindows> stemSeries;
        std::vector<std::vector<bool>> stemUsable(song.stems.size());
        for (std::size_t k = 0; k < song.stems.size(); ++k) {
            stemSeries.push_back(stemWindows(song.stems[k], spans[k], W, n));
            const StemWindows& w = stemSeries.back();
            std::vector<bool>& usable = stemUsable[k];
            usable.assign(n, false);
            for (std::size_t i = 0; i < n; ++i) {
                usable[i] = w.active[i] && w.ok[i] && valid[i];
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (!usable[i]) {
                    continue;
                }
                // Over two seconds either side: a swell is steady, a hat pattern's level jitters up and down.
                const auto level = slopeAt(w.levelDb, usable, i, 4, W);
                const auto bright = slopeAt(w.lnHz, usable, i, 4, W);
                double onsets = 0.0, cnt = 0.0;
                for (std::size_t q = i >= 2 ? i - 2 : 0; q <= std::min(n - 1, i + 2); ++q) {
                    onsets += w.onsetRate[q];
                    cnt += 1.0;
                }
                if (level && bright && *level >= cfg.riserStemDbPerS && *bright >= 0.01 && onsets / cnt <= cfg.riserStemMaxOnsetsPerS) {
                    stemRising[k][i] = true;
                    reading[kRiser][i] = true;
                }
            }
        }

        // ---- builds ----
        std::vector<bool> rising(n, false);
        for (std::size_t i = 0; i < n; ++i) {
            int count = 0;
            for (int r = 0; r < kReadings; ++r) {
                count += reading[static_cast<std::size_t>(r)][i] ? 1 : 0;
            }
            rising[i] = valid[i] && count >= cfg.minReadings;
        }
        const std::vector<double>& levelS0 = mix.levelDb;
        struct BuildFound {
            std::size_t event;
            Run run;
        };
        std::vector<BuildFound> builds;
        // How far the level climbs over windows a..b, when it does so as a ramp: the level over the last two seconds
        // against the first two, and no one second holding most of the rise (a part coming in is an entrance, not a build).
        const auto rampOf = [&](const std::vector<double>& series, const std::vector<bool>& ok, std::size_t a, std::size_t b) -> std::optional<double> {
            const std::size_t two = windowsOf(2.0);
            const double first = medianOver(series, ok, a, std::min(b + 1, a + two));
            const double last = medianOver(series, ok, b + 1 >= two ? b + 1 - two : 0, b + 1);
            const double rise = last - first;
            if (rise < cfg.minBuildRiseDb) {
                return std::nullopt;
            }
            double jump = 0.0;
            for (std::size_t i = a; i + 2 <= b; ++i) {
                if (ok[i] && ok[i + 2]) {
                    jump = std::max(jump, series[i + 2] - series[i]);
                }
            }
            return jump > cfg.maxBuildStepShare * rise ? std::nullopt : std::optional<double>(rise);
        };
        // How far something climbs over windows a..b as a ramp: the mix's level, or the level of a part that swells
        // through most of it (a riser can hide in a loud mix whose level does not move).
        const auto rampRise = [&](std::size_t a, std::size_t b) -> std::optional<double> {
            std::optional<double> best = rampOf(levelS0, valid, a, b);
            for (std::size_t k = 0; k < song.stems.size(); ++k) {
                std::size_t present = 0;
                for (std::size_t i = a; i <= b; ++i) {
                    present += stemRising[k][i] ? 1u : 0u;
                }
                if (static_cast<double>(present) < 0.4 * static_cast<double>(b - a + 1)) {
                    continue;
                }
                const auto r = rampOf(stemSeries[k].levelDb, stemUsable[k], a, b);
                if (r && (!best || *r > *best)) {
                    best = r;
                }
            }
            return best;
        };
        for (const Run& whole : runsOf(rising, windowsOf(cfg.mergeGapSeconds))) {
            Run run = whole;
            const std::size_t minWin = windowsOf(cfg.minBuildBars * bar);
            const std::size_t maxWin = windowsOf(cfg.maxBuildBars * bar);
            if (run.b - run.a + 1 > maxWin) {
                // Too long to be one build (several rises merged, or an arrangement change next to one): the rise that is
                // a build is somewhere inside. Take the stretch of allowed length over which something climbs furthest as
                // a ramp, the shorter one when two climb within a decibel of each other.
                double bestRise = 0.0;
                bool found = false;
                for (std::size_t a = whole.a; a + minWin <= whole.b + 1; ++a) {
                    for (std::size_t b = a + minWin - 1; b <= whole.b && b - a + 1 <= maxWin; ++b) {
                        const auto rise = rampRise(a, b);
                        const bool shorter = found && b - a < run.b - run.a;
                        if (rise && (*rise > bestRise + 1.0 || (shorter && *rise > bestRise - 1.0))) {
                            bestRise = std::max(bestRise, *rise);
                            run = {a, b};
                            found = true;
                        }
                    }
                }
                if (!found) {
                    continue;
                }
            }
            const double length = static_cast<double>(run.b - run.a + 1) * W;
            if (length < cfg.minBuildBars * bar || length > cfg.maxBuildBars * bar || !rampRise(run.a, run.b)) {
                continue;
            }
            // A song that starts is not building; and one that fades in from silence is not building either.
            if (run.a == 0) {
                continue;
            }
            if (run.a * W <= 1.0 && mix.levelDb[run.a] < -40.0) {
                continue;
            }
            std::vector<std::string> names;
            int agreeing = 0;
            for (int r = 0; r < kReadings; ++r) {
                std::size_t present = 0;
                for (std::size_t i = run.a; i <= run.b; ++i) {
                    present += reading[static_cast<std::size_t>(r)][i] ? 1u : 0u;
                }
                if (static_cast<double>(present) >= 0.4 * static_cast<double>(run.b - run.a + 1)) {
                    ++agreeing;
                    names.push_back(readingName[r]);
                }
            }
            if (agreeing < cfg.minReadings) {
                continue;
            }
            // Brighter and busier alone is a part layering in, not a build: the level or a swelling part must be one of the
            // readings, so that something is actually getting bigger.
            const auto isPresent = [&](Reading r) {
                std::size_t present = 0;
                for (std::size_t i = run.a; i <= run.b; ++i) {
                    present += reading[static_cast<std::size_t>(r)][i] ? 1u : 0u;
                }
                return static_cast<double>(present) >= 0.4 * static_cast<double>(run.b - run.a + 1);
            };
            if (!isPresent(kLevel) && !isPresent(kRiser)) {
                continue;
            }
            MusicEvent e;
            e.type = EventType::Build;
            e.span = {mix.start(run.a), mix.start(run.b) + W};
            for (std::size_t k = 0; k < song.stems.size(); ++k) {
                std::size_t present = 0;
                for (std::size_t i = run.a; i <= run.b; ++i) {
                    present += stemRising[k][i] ? 1u : 0u;
                }
                if (static_cast<double>(present) >= 0.4 * static_cast<double>(run.b - run.a + 1)) {
                    e.stems.push_back(song.stems[k].key);
                }
            }
            e.provenance.source = "engine: rules";
            e.provenance.confidence = static_cast<float>(std::min(0.9, 0.3 + 0.15 * agreeing + (e.stems.empty() ? 0.0 : 0.05)));
            e.provenance.basis = {fmt::format("for {} ({:.1f} bars) {}", seconds(length), length / bar, joinKeys(names))};
            if (!e.stems.empty()) {
                e.provenance.basis.push_back("swelling part: " + joinKeys(e.stems));
            }
            builds.push_back({out.events.size(), run});
            out.events.push_back(std::move(e));
        }

        // ---- breaks ----
        const std::vector<double> bassS = smooth3(mix.bassDb, valid);
        const std::vector<double> levelS = smooth3(mix.levelDb, valid);
        std::vector<double> bassValid;
        for (std::size_t i = 0; i < n; ++i) {
            if (valid[i] && !mix.silent[i]) {
                bassValid.push_back(bassS[i]);
            }
        }
        struct Arrival {
            double at;       // where the build or the break ended
            bool afterBuild; // else after a break
            std::size_t before; // the event it came after
        };
        std::vector<Arrival> candidates;
        if (bassValid.size() >= 8) {
            const double usualBass = detail::percentileOf(bassValid, 0.75);
            std::vector<bool> low(n, false);
            for (std::size_t i = 0; i < n; ++i) {
                low[i] = valid[i] && bassS[i] <= usualBass - cfg.breakBassDb;
            }
            const std::size_t lookWindows = windowsOf(4.0);
            for (const Run& run : runsOf(low, 2)) {
                // It must have been up before, and come back after: a fall into the end of the song, or from the start,
                // is a fade-out or an intro.
                if (run.a < lookWindows || run.b + 1 + lookWindows > n) {
                    continue;
                }
                const double before = medianOver(bassS, valid, run.a - lookWindows, run.a);
                const double after = medianOver(bassS, valid, run.b + 1, run.b + 1 + lookWindows);
                if (before < usualBass - cfg.returnWithinDb || after < usualBass - cfg.returnWithinDb) {
                    continue;
                }
                // The low end leaving is a break only when the music as a whole gets quieter as it goes: a riser may
                // make the level rise again later in the stretch, so this looks at the first four seconds of it.
                const double levelBefore = medianOver(levelS, valid, run.a - lookWindows, run.a);
                const double levelDuring = medianOver(levelS, valid, run.a, std::min(run.b + 1, run.a + lookWindows));
                if (levelBefore - levelDuring < cfg.breakLevelDb) {
                    continue;
                }
                double endAt = mix.start(run.b) + W;
                const double startAt = mix.start(run.a);
                // A build inside the low stretch is where the break stops; what follows is the build, and its end is
                // where the music arrives.
                const BuildFound* inside = nullptr;
                for (const BuildFound& b : builds) {
                    const double bs = out.events[b.event].span.start;
                    if (bs > startAt && bs < endAt && (inside == nullptr || bs < out.events[inside->event].span.start)) {
                        inside = &b;
                    }
                }
                const double breakEnd = inside ? out.events[inside->event].span.start : endAt;
                if (breakEnd - startAt < cfg.minBreakBars * bar) {
                    if (inside) {
                        candidates.push_back({out.events[inside->event].span.end, true, inside->event});
                    }
                    continue;
                }
                MusicEvent e;
                e.type = EventType::Break;
                e.span = {startAt, breakEnd};
                for (std::size_t k = 0; k < song.stems.size(); ++k) {
                    const double lenBefore = std::min(4.0, startAt);
                    const double wasOn = [&] {
                        double t = 0.0;
                        for (const TimeSpan& s : spans[k]) {
                            t += std::max(0.0, std::min(s.end, startAt) - std::max(s.start, startAt - lenBefore));
                        }
                        return t;
                    }();
                    const double isOn = [&] {
                        double t = 0.0;
                        for (const TimeSpan& s : spans[k]) {
                            t += std::max(0.0, std::min(s.end, breakEnd) - std::max(s.start, startAt));
                        }
                        return t;
                    }();
                    if (lenBefore > 0.0 && wasOn >= 0.5 * lenBefore && isOn < 0.5 * (breakEnd - startAt)) {
                        e.stems.push_back(song.stems[k].key);
                    }
                }
                e.provenance.source = "engine: rules";
                const double depth = before - medianOver(bassS, valid, run.a, std::min(run.b + 1, run.a + windowsOf(4.0)));
                e.provenance.confidence = static_cast<float>(std::min(0.9, 0.6 + (e.stems.empty() ? 0.0 : 0.1) + (depth >= 15.0 ? 0.1 : 0.0)));
                e.provenance.basis = {fmt::format("for {} ({:.1f} bars) the low end is {:.0f} dB under where it usually sits and the level {:.0f} dB under, and both come back",
                                                  seconds(breakEnd - startAt), (breakEnd - startAt) / bar, cfg.breakBassDb, cfg.breakLevelDb)};
                if (!e.stems.empty()) {
                    e.provenance.basis.push_back("parts that left: " + joinKeys(e.stems));
                }
                const std::size_t index = out.events.size();
                out.events.push_back(std::move(e));
                candidates.push_back({inside ? out.events[inside->event].span.end : endAt, inside != nullptr, inside ? inside->event : index});
            }
        }
        for (const BuildFound& b : builds) {
            const bool known = std::any_of(candidates.begin(), candidates.end(), [&](const Arrival& c) { return c.afterBuild && c.before == b.event; });
            if (!known) {
                candidates.push_back({out.events[b.event].span.end, true, b.event});
            }
        }

        // ---- drops: an arrival after a build or a break ----
        std::vector<double> dropTimes;
        std::stable_sort(candidates.begin(), candidates.end(), [](const Arrival& a, const Arrival& b) {
            return a.afterBuild != b.afterBuild ? a.afterBuild : a.at < b.at; // builds first
        });
        const std::size_t before = windowsOf(2.0);
        const std::size_t sustain = windowsOf(std::max(4.0, cfg.dropSustainBars * bar));
        for (const Arrival& c : candidates) {
            const auto centre = static_cast<std::ptrdiff_t>(std::llround(c.at / W));
            const auto reach = static_cast<std::ptrdiff_t>(windowsOf(std::max(1.5, cfg.dropSearchBars * bar)));
            double bestStep = -std::numeric_limits<double>::infinity();
            std::size_t bestAt = 0;
            double bestLevelStep = 0.0;
            // The music arrives where the build or the break ends, or after it: a step a few seconds before that is not it.
            for (std::ptrdiff_t d = -static_cast<std::ptrdiff_t>(windowsOf(1.0)); d <= reach; ++d) {
                const std::ptrdiff_t j = centre + d;
                if (j < static_cast<std::ptrdiff_t>(before) || static_cast<std::size_t>(j) + std::min<std::size_t>(sustain, 8) > n) {
                    continue;
                }
                const auto ju = static_cast<std::size_t>(j);
                const std::size_t endAfter = std::min(n, ju + sustain);
                const double bassStep = medianOver(bassS, valid, ju, endAfter) - medianOver(bassS, valid, ju - before, ju);
                if (bassStep > bestStep) {
                    bestStep = bassStep;
                    bestAt = ju;
                    bestLevelStep = medianOver(levelS, valid, ju, endAfter) - medianOver(levelS, valid, ju - before, ju);
                }
            }
            // A riser is loudest just before the drop, so the level may not step up on it; then the low end must come in
            // very hard (three times the usual step) and the level must at least hold, not fall away.
            const bool levelUp = bestLevelStep >= cfg.dropLevelStepDb || (c.afterBuild && bestLevelStep >= -3.0 && bestStep >= 3.0 * cfg.dropBassStepDb);
            if (bestStep < cfg.dropBassStepDb || !levelUp) {
                continue;
            }
            // Held, not a spike: the quietest quarter of the bars after it is still clearly up on what came before.
            std::vector<double> held;
            const std::size_t endAfter = std::min(n, bestAt + sustain);
            for (std::size_t i = bestAt; i < endAfter; ++i) {
                if (valid[i]) {
                    held.push_back(bassS[i]);
                }
            }
            const double baseline = medianOver(bassS, valid, bestAt - before, bestAt);
            if (held.empty() || detail::percentileOf(held, 0.25) < baseline + 0.5 * cfg.dropBassStepDb) {
                continue;
            }
            // After a break (with no build between), the music coming back is the end of the break, not a drop, unless it
            // comes back bigger than it was before the break.
            if (!c.afterBuild) {
                const double breakStart = out.events[c.before].span.start;
                const auto sw = static_cast<std::size_t>(std::max(0.0, breakStart / W));
                const std::size_t lookBack = windowsOf(4.0);
                const double was = medianOver(levelS, valid, sw >= lookBack ? sw - lookBack : 0, sw);
                const double now = medianOver(levelS, valid, bestAt, endAfter);
                if (now < was + cfg.dropLevelStepDb) {
                    continue;
                }
            }
            const double at = mix.start(bestAt);
            if (std::any_of(dropTimes.begin(), dropTimes.end(), [&](double t) { return std::abs(t - at) < 2.0 * bar; })) {
                continue;
            }
            dropTimes.push_back(at);
            MusicEvent e;
            e.type = EventType::Drop;
            e.span = {at, at};
            e.provenance.source = "engine: rules";
            e.provenance.confidence = static_cast<float>(c.afterBuild ? 0.75 : 0.5);
            e.provenance.basis = {fmt::format("after a {} the low end steps up {:.0f} dB and the level {:.0f} dB, and both stay up for {:.1f} bars",
                                              c.afterBuild ? "build" : "break", bestStep, bestLevelStep, static_cast<double>(endAfter - bestAt) * W / bar)};
            for (std::size_t k = 0; k < song.stems.size(); ++k) {
                if (std::any_of(spans[k].begin(), spans[k].end(), [&](const TimeSpan& s) { return std::abs(s.start - at) <= 1.0; })) {
                    e.stems.push_back(song.stems[k].key);
                }
            }
            if (!e.stems.empty()) {
                e.provenance.confidence = std::min(0.95f, *e.provenance.confidence + 0.1f);
                e.provenance.basis.push_back("parts that arrive: " + joinKeys(e.stems));
            }
            out.events.push_back(std::move(e));
        }
        // A build that ends in nothing stays a build; it never gets a drop by being near one.
    }

    std::stable_sort(out.events.begin(), out.events.end(), [](const MusicEvent& a, const MusicEvent& b) {
        return a.span.start != b.span.start ? a.span.start < b.span.start : a.type < b.type;
    });
    return out;
}

} // namespace avgen::music
