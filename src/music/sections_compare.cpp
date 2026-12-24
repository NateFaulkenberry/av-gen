#include "music/sections_compare.hpp"

#include "analysis/span_profile.hpp"
#include "music/series.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::music {

namespace {

using detail::MixSeries;

// What one measure says about one section: its mean, and how much it moves over short windows inside it.
struct Reading {
    double mean = 0.0;
    double spread = 0.0; // the standard deviation of the window values
    std::size_t windows = 0;
};

Reading readingOf(const std::vector<double>& values, const std::vector<bool>& use, std::size_t a, std::size_t b) {
    Reading r;
    double sum = 0.0;
    for (std::size_t i = a; i < b && i < values.size(); ++i) {
        if (use[i]) {
            sum += values[i];
            ++r.windows;
        }
    }
    if (r.windows == 0) {
        return r;
    }
    r.mean = sum / static_cast<double>(r.windows);
    double var = 0.0;
    for (std::size_t i = a; i < b && i < values.size(); ++i) {
        if (use[i]) {
            var += (values[i] - r.mean) * (values[i] - r.mean);
        }
    }
    r.spread = r.windows > 1 ? std::sqrt(var / static_cast<double>(r.windows - 1)) : 0.0;
    return r;
}

const SectionInput* find(const std::vector<SectionInput>& sections, const std::string& id) {
    const auto it = std::find_if(sections.begin(), sections.end(), [&](const SectionInput& s) { return s.id == id; });
    return it == sections.end() ? nullptr : &*it;
}

} // namespace

Result<SectionsComparison> compareSections(const SongInput& song, const std::string& idA, const std::string& idB,
                                           const SectionsCompareConfig& cfg) {
    if (!song.mix || song.mix->empty()) {
        return fail("compare sections: there is no analysis of the mix to measure the sections with");
    }
    const SectionInput* a = find(song.sections, idA);
    const SectionInput* b = find(song.sections, idB);
    for (const auto& [id, s] : {std::pair{idA, a}, std::pair{idB, b}}) {
        if (s == nullptr) {
            std::string have;
            for (const SectionInput& x : song.sections) {
                have += (have.empty() ? "" : ", ") + x.id;
            }
            return fail("compare sections: there is no section '{}'; the sections are: {}", id, have.empty() ? "none" : have);
        }
        if (!(s->end > s->start)) {
            return fail("compare sections: section '{}' has no length", id);
        }
    }
    if (idA == idB) {
        return fail("compare sections: '{}' is given twice; name two different sections", idA);
    }

    SectionsComparison out;
    out.a = *a;
    out.b = *b;
    out.provenance.kind = ValueKind::Measured;
    out.provenance.source = "engine: the mix's analysis, and each stem's activity";
    out.provenance.basis = {fmt::format("a change counts when it is more than {:.1f} times the ordinary variation inside the two sections, over {:.0f} s windows",
                                        cfg.changeFactor, cfg.windowSeconds)};

    const MixSeries series = detail::buildMixSeries(*song.mix, cfg.windowSeconds, -60.0);
    const auto range = [&](const SectionInput& s) {
        return std::pair<std::size_t, std::size_t>{
            static_cast<std::size_t>(std::ceil(s.start / cfg.windowSeconds - 1e-9)),
            static_cast<std::size_t>(std::floor(s.end / cfg.windowSeconds + 1e-9))};
    };
    const auto [a0, a1] = range(*a);
    const auto [b0, b1] = range(*b);
    const bool windowsOk = a1 > a0 + 1 && b1 > b0 + 1; // at least two windows each: a spread needs them
    if (!windowsOk) {
        out.unavailable.push_back({"variation", fmt::format("a section shorter than {:.0f} s has too few windows to say how much it ordinarily varies; "
                                                            "changes are then measured against the floor alone", 2.0 * cfg.windowSeconds)});
    }

    std::vector<bool> sounding(series.count), withHz(series.count), all(series.count, true);
    for (std::size_t i = 0; i < series.count; ++i) {
        sounding[i] = !series.silent[i];
        withHz[i] = sounding[i] && series.brightnessHz[i] > 0.0;
    }

    const auto measure = [&](const char* what, const std::vector<double>& v, const std::vector<bool>& use, double floor,
                             const char* unit, bool relative) {
        const Reading ra = readingOf(v, use, a0, a1);
        const Reading rb = readingOf(v, use, b0, b1);
        if (ra.windows == 0 || rb.windows == 0) {
            out.unavailable.push_back({what, "one of the sections has no sound to measure this on"});
            return;
        }
        SectionChange c;
        c.what = what;
        c.unit = unit;
        c.from = ra.mean;
        c.to = rb.mean;
        const double scale = relative ? std::max(ra.mean, rb.mean) : 1.0;
        const double variation = std::max({ra.spread, rb.spread, floor * (relative ? scale : 1.0)});
        c.ordinaryVariation = variation;
        const double diff = rb.mean - ra.mean;
        const bool moved = std::abs(diff) > cfg.changeFactor * variation;
        c.change = !moved ? "same" : diff > 0.0 ? "up" : "down";
        if (moved) {
            c.text = fmt::format("{} goes {} from {:.1f} to {:.1f} {} ({:+.1f}; it ordinarily varies by {:.1f})", what, c.change, ra.mean, rb.mean,
                                 unit, diff, variation);
        } else {
            c.text = fmt::format("{} stays about the same: {:.1f} then {:.1f} {} (it ordinarily varies by {:.1f})", what, ra.mean, rb.mean, unit, variation);
        }
        (moved ? out.changed : out.unchanged).push_back(std::move(c));
    };
    measure("level", series.levelDb, sounding, cfg.minLevelDb, "dBFS", false);
    measure("brightness", series.brightnessHz, withHz, cfg.minBrightnessRatio, "Hz", true);
    measure("onset rate", series.onsetRate, sounding, cfg.minOnsetRate, "onsets/s", false);
    if (series.stereo) {
        measure("width", series.width, sounding, cfg.minWidth, "side/mid", false);
    } else {
        out.unavailable.push_back({"width", "the mix is mono"});
    }

    // Band balance: each band's share of the section, in dB against the whole mix's level, so a louder section
    // is not "more bass" for being louder.
    {
        const auto pa = analysis::profileSpan(*song.mix, a->start, a->end);
        const auto pb = analysis::profileSpan(*song.mix, b->start, b->end);
        if (pa.measured() && pb.measured() && pa.bandCount >= 5 && pb.bandCount >= 5) {
            const auto& names = analysis::defaultBandNames();
            // Spread of a band's level over the windows is not in the series; the band's variation is taken from the
            // section's profile over each 2 s window.
            const auto bandSpread = [&](const SectionInput& s, std::size_t first, std::size_t last, std::size_t lo, std::size_t hi) {
                std::vector<double> v;
                for (std::size_t w = first; w < last; ++w) {
                    const auto p = analysis::profileSpan(*song.mix, series.start(w), series.start(w) + cfg.windowSeconds);
                    if (!p.measured() || p.bandCount < 5) {
                        continue;
                    }
                    double power = 0.0, total = 0.0;
                    for (std::size_t k = 0; k < 5; ++k) {
                        const double pw = std::pow(10.0, static_cast<double>(p.bandDb[k]) / 10.0);
                        total += pw;
                        power += (k >= lo && k <= hi) ? pw : 0.0;
                    }
                    if (total > 0.0 && power > 0.0) {
                        v.push_back(10.0 * std::log10(power / total));
                    }
                }
                (void)s;
                Reading r;
                r.windows = v.size();
                if (v.size() > 1) {
                    double m = 0.0;
                    for (double x : v) {
                        m += x;
                    }
                    m /= static_cast<double>(v.size());
                    double var = 0.0;
                    for (double x : v) {
                        var += (x - m) * (x - m);
                    }
                    r.spread = std::sqrt(var / static_cast<double>(v.size() - 1));
                }
                return r.spread;
            };
            struct BandGroup {
                const char* name;
                std::size_t lo, hi; // indices into the analyzer's bands: bass, lowMid, mid, highMid, treble
            };
            for (const BandGroup& g : {BandGroup{"low band", 0, 1}, BandGroup{"mid band", 2, 2}, BandGroup{"high band", 3, 4}}) {
                const auto share = [&](const analysis::SpanProfile& p) {
                    double power = 0.0, total = 0.0;
                    for (std::size_t k = 0; k < 5; ++k) {
                        const double pw = std::pow(10.0, static_cast<double>(p.bandDb[k]) / 10.0);
                        total += pw;
                        power += (k >= g.lo && k <= g.hi) ? pw : 0.0;
                    }
                    return total > 0.0 && power > 0.0 ? 10.0 * std::log10(power / total) : -120.0;
                };
                const double fa = share(pa);
                const double fb = share(pb);
                SectionChange c;
                c.what = g.name;
                c.unit = "dB";
                c.from = fa;
                c.to = fb;
                const double sa = windowsOk ? bandSpread(*a, a0, a1, g.lo, g.hi) : 0.0;
                const double sb = windowsOk ? bandSpread(*b, b0, b1, g.lo, g.hi) : 0.0;
                const double variation = std::max({sa, sb, cfg.minBandDb});
                c.ordinaryVariation = variation;
                const double diff = fb - fa;
                const bool moved = std::abs(diff) > cfg.changeFactor * variation;
                c.change = !moved ? "same" : diff > 0.0 ? "up" : "down";
                c.text = fmt::format("{} share of the sound {} ({:.1f} to {:.1f} dB under the whole; it ordinarily varies by {:.1f})", g.name,
                                     moved ? (diff > 0.0 ? "grows" : "shrinks") : "stays about the same", fa, fb, variation);
                (moved ? out.changed : out.unchanged).push_back(std::move(c));
            }
            (void)names;
        } else {
            out.unavailable.push_back({"band balance", "the mix has no band levels in one of the sections"});
        }
    }

    // Length, in bars when there is a usable beat.
    {
        bool grid = false;
        const double bar = detail::barSecondsOf(song, cfg.fallbackBarSeconds, cfg.minGridConfidence, grid);
        const double la = a->end - a->start;
        const double lb = b->end - b->start;
        SectionChange c;
        c.what = "length";
        c.unit = grid ? "bars" : "s";
        const double unit = grid ? bar : 1.0;
        c.from = la / unit;
        c.to = lb / unit;
        const double floor = std::max(cfg.minLengthRatio * std::max(la, lb), grid ? bar : 1.0) / unit;
        c.ordinaryVariation = floor;
        const bool moved = std::abs(lb - la) / unit > cfg.changeFactor * floor;
        c.change = !moved ? "same" : lb > la ? "up" : "down";
        c.text = fmt::format("length {} : {:.1f} then {:.1f} {}", moved ? (lb > la ? "grows" : "shrinks") : "is about the same", la / unit, lb / unit, c.unit);
        (moved ? out.changed : out.unchanged).push_back(std::move(c));
        if (!grid) {
            out.unavailable.push_back({"length in bars", "there is no usable beat grid, so lengths are in seconds"});
        }
    }

    // Stems entering and leaving.
    for (const StemInput& stem : song.stems) {
        if (!stem.track) {
            out.unavailable.push_back({"stems." + stem.key, "This stem could not be analysed."});
            continue;
        }
        const auto spans = activitySpans(stem, cfg.activity);
        const auto share = [&](const SectionInput& s) {
            double t = 0.0;
            for (const TimeSpan& sp : spans) {
                t += std::max(0.0, std::min(sp.end, s.end) - std::max(sp.start, s.start));
            }
            return t / (s.end - s.start);
        };
        const bool inA = share(*a) >= cfg.stemShare;
        const bool inB = share(*b) >= cfg.stemShare;
        SectionChange c;
        c.what = "stem";
        c.subject = stem.key;
        const std::string who = stem.label.empty() ? stem.key : stem.label;
        if (inA != inB) {
            c.change = inB ? "enters" : "leaves";
            c.text = fmt::format("{} {} (it plays {:.0f}% of {} and {:.0f}% of {})", who, inB ? "enters" : "leaves", 100.0 * share(*a), a->id,
                                 100.0 * share(*b), b->id);
            out.changed.push_back(std::move(c));
        } else {
            c.change = "same";
            c.text = fmt::format("{} {} in both", who, inA ? "plays" : "is quiet");
            out.unchanged.push_back(std::move(c));
        }
    }
    return out;
}

} // namespace avgen::music
