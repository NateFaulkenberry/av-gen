#include "music/harmony.hpp"

#include "analysis/fft.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace avgen::music {

namespace {

constexpr const char* kChromaCacheKind = "music-chroma";
constexpr std::uint32_t kChromaCacheVersion = 1;
constexpr std::uint64_t kMaxChromaFrames = 1u << 20; // 145 hours at half a second

constexpr std::array<const char*, 12> kNoteNames{"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

std::size_t windowSamples(double seconds, std::uint32_t rate) {
    std::size_t n = 1024;
    while (static_cast<double>(n) < seconds * rate) {
        n *= 2;
    }
    return n;
}

struct Peak {
    float pitchClass; // 0..12, fractional, before the tuning is removed
    float weight;
};

float medianOf(std::array<float, 16>& v, std::size_t n) {
    std::sort(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n));
    return n % 2 == 1 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

} // namespace

// ---- chroma ---------------------------------------------------------------------------------------------------------

ChromaTrack computeChroma(std::span<const float> mono, std::uint32_t sampleRate, const ChromaConfig& config) {
    ChromaTrack out;
    out.hopSeconds = config.hopSeconds;
    out.source = "mix";
    const std::size_t n = windowSamples(config.windowSeconds, sampleRate);
    if (sampleRate < 8000 || mono.size() < n / 2 || config.hopSeconds <= 0.0 || config.subHopSeconds <= 0.0) {
        return out;
    }
    const double duration = static_cast<double>(mono.size()) / sampleRate;
    const auto frameCount = static_cast<std::size_t>(std::ceil(duration / config.hopSeconds));
    const auto subCount = static_cast<std::size_t>(std::ceil(duration / config.subHopSeconds));
    const std::size_t perFrame = std::max<std::size_t>(
        1, static_cast<std::size_t>(std::lround(config.hopSeconds / config.subHopSeconds)));

    analysis::RealFFT fft(n);
    std::vector<float> window(n);
    for (std::size_t i = 0; i < n; ++i) {
        window[i] = 0.5f - 0.5f * static_cast<float>(std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / n));
    }
    std::vector<float> buffer(n), mag(fft.binCount());
    const double binHz = static_cast<double>(sampleRate) / static_cast<double>(n);
    const auto loBin = static_cast<std::size_t>(std::max(2.0, std::floor(config.minHz / binHz)));
    const auto hiBin = std::min(fft.binCount() - 2, static_cast<std::size_t>(std::ceil(config.maxHz / binHz)));

    // Pass 1: the spectral peaks of every window, as a position in pitch classes (C = 0, A4 = 9).
    std::vector<std::vector<Peak>> peaks(subCount);
    for (std::size_t j = 0; j < subCount; ++j) {
        const double centre = (static_cast<double>(j) + 0.5) * config.subHopSeconds * sampleRate;
        const auto first = static_cast<std::ptrdiff_t>(std::llround(centre)) - static_cast<std::ptrdiff_t>(n / 2);
        bool any = false;
        for (std::size_t i = 0; i < n; ++i) {
            const std::ptrdiff_t at = first + static_cast<std::ptrdiff_t>(i);
            const float v = at >= 0 && static_cast<std::size_t>(at) < mono.size() ? mono[static_cast<std::size_t>(at)] : 0.0f;
            buffer[i] = v * window[i];
            any = any || v != 0.0f;
        }
        if (!any) {
            continue;
        }
        fft.magnitude(buffer, mag);
        // `magnitude` reads a sine of amplitude A as A/2 under a Hann window (coherent gain 0.5): put it back.
        float strongest = 0.0f;
        for (std::size_t k = loBin; k <= hiBin; ++k) {
            mag[k] *= 2.0f;
            strongest = std::max(strongest, mag[k]);
        }
        const double floor = std::max(config.peakFloor, static_cast<double>(strongest) * std::pow(10.0, -config.peakRangeDb / 20.0));
        for (std::size_t k = loBin; k <= hiBin; ++k) {
            if (!(mag[k] > mag[k - 1] && mag[k] >= mag[k + 1]) || mag[k] < floor) {
                continue;
            }
            const double a = std::log(std::max(1e-12, static_cast<double>(mag[k - 1])));
            const double b = std::log(static_cast<double>(mag[k]));
            const double c = std::log(std::max(1e-12, static_cast<double>(mag[k + 1])));
            const double denom = a - 2.0 * b + c;
            const double delta = denom < 0.0 ? std::clamp(0.5 * (a - c) / denom, -0.5, 0.5) : 0.0;
            const double hz = (static_cast<double>(k) + delta) * binHz;
            const double semis = 12.0 * std::log2(hz / 440.0) + 9.0; // 0 at C
            double pc = std::fmod(semis, 12.0);
            if (pc < 0.0) {
                pc += 12.0;
            }
            // log compression: a quiet note is not drowned by a loud one's harmonics.
            peaks[j].push_back({static_cast<float>(pc), static_cast<float>(std::log1p(1000.0 * mag[k]))});
        }
    }

    // The tuning: the weighted circular mean of how far each peak sits from the nearest semitone.
    double sx = 0.0, sy = 0.0, total = 0.0;
    for (const auto& frame : peaks) {
        for (const Peak& p : frame) {
            const double dev = p.pitchClass - std::round(p.pitchClass); // -0.5..0.5 semitone
            sx += p.weight * std::cos(2.0 * std::numbers::pi * dev);
            sy += p.weight * std::sin(2.0 * std::numbers::pi * dev);
            total += p.weight;
        }
    }
    double tuning = 0.0; // in semitones
    if (total > 0.0 && std::hypot(sx, sy) / total > 0.2) {
        tuning = std::atan2(sy, sx) / (2.0 * std::numbers::pi);
    }
    out.tuningCents = std::clamp(tuning * 100.0, -50.0, 50.0);

    // Pass 2: each peak's weight goes to the two nearest pitch classes by a cos^2 window one semitone wide, and the
    // output frame is the per-class median over its windows.
    std::vector<std::array<float, 12>> sub(subCount);
    for (std::size_t j = 0; j < subCount; ++j) {
        std::array<float, 12>& c = sub[j];
        c.fill(0.0f);
        for (const Peak& p : peaks[j]) {
            double pc = static_cast<double>(p.pitchClass) - tuning;
            pc = std::fmod(pc + 12.0, 12.0);
            const int lower = static_cast<int>(std::floor(pc));
            const double frac = pc - lower;
            const double w1 = std::cos(0.5 * std::numbers::pi * frac);
            const double w2 = std::cos(0.5 * std::numbers::pi * (1.0 - frac));
            c[static_cast<std::size_t>(lower % 12)] += static_cast<float>(p.weight * w1 * w1);
            c[static_cast<std::size_t>((lower + 1) % 12)] += static_cast<float>(p.weight * w2 * w2);
        }
    }
    out.frames.assign(frameCount, {});
    for (std::size_t i = 0; i < frameCount; ++i) {
        const std::size_t from = i * perFrame;
        const std::size_t to = std::min(subCount, from + perFrame);
        if (from >= to) {
            continue;
        }
        for (std::size_t pc = 0; pc < 12; ++pc) {
            std::array<float, 16> v{};
            const std::size_t count = std::min<std::size_t>(to - from, v.size());
            for (std::size_t k = 0; k < count; ++k) {
                v[k] = sub[from + k][pc];
            }
            out.frames[i][pc] = medianOf(v, count);
        }
    }
    return out;
}

ChromaTrack computeChroma(const audio::AudioFile& file, const ChromaConfig& config) {
    return computeChroma(file.mono(), file.sampleRate(), config);
}

ChromaTrack mergeChroma(const std::vector<ChromaTrack>& tracks, std::string source) {
    ChromaTrack out;
    out.source = std::move(source);
    if (tracks.empty()) {
        return out;
    }
    out.hopSeconds = tracks.front().hopSeconds;
    double tuningSum = 0.0, weight = 0.0;
    for (const ChromaTrack& t : tracks) {
        if (std::abs(t.hopSeconds - out.hopSeconds) > 1e-9) {
            continue; // not on the same time axis: cannot be added
        }
        if (t.frames.size() > out.frames.size()) {
            out.frames.resize(t.frames.size(), {});
        }
        double sum = 0.0;
        for (std::size_t i = 0; i < t.frames.size(); ++i) {
            for (std::size_t pc = 0; pc < 12; ++pc) {
                out.frames[i][pc] += t.frames[i][pc];
                sum += t.frames[i][pc];
            }
        }
        tuningSum += t.tuningCents * sum;
        weight += sum;
    }
    out.tuningCents = weight > 0.0 ? tuningSum / weight : 0.0;
    return out;
}

std::vector<std::string> harmonicStemKeys(const SongInput& song) {
    bool rolesKnown = false;
    for (const StemInput& s : song.stems) {
        rolesKnown = rolesKnown || s.role != audio::SourceRole::Other;
    }
    std::vector<std::string> keys;
    if (!rolesKnown) {
        return keys;
    }
    for (const StemInput& s : song.stems) {
        if (s.role != audio::SourceRole::Drums && s.track) {
            keys.push_back(s.key);
        }
    }
    return keys;
}

// ---- the cache ------------------------------------------------------------------------------------------------------

std::string serialiseChroma(const ChromaTrack& track) {
    analysis::ByteWriter w;
    w.pod(kChromaCacheVersion);
    w.pod(track.hopSeconds);
    w.pod(track.tuningCents);
    w.str(track.source);
    w.pod(static_cast<std::uint64_t>(track.frames.size()));
    for (const auto& f : track.frames) {
        for (const float v : f) {
            w.pod(v);
        }
    }
    return w.take();
}

std::optional<ChromaTrack> deserialiseChroma(std::string_view bytes) {
    analysis::ByteReader r(bytes);
    std::uint32_t version = 0;
    std::uint64_t count = 0;
    ChromaTrack out;
    if (!r.pod(version) || version != kChromaCacheVersion || !r.pod(out.hopSeconds) || !r.pod(out.tuningCents) ||
        !r.str(out.source) || out.source.size() > 4096 || !r.pod(count) || count > kMaxChromaFrames ||
        count * 12 * sizeof(float) > bytes.size() || !(out.hopSeconds > 0.0)) {
        return std::nullopt;
    }
    out.frames.resize(static_cast<std::size_t>(count));
    for (auto& f : out.frames) {
        for (float& v : f) {
            if (!r.pod(v) || !std::isfinite(v)) {
                return std::nullopt;
            }
        }
    }
    if (!r.done()) {
        return std::nullopt;
    }
    return out;
}

Hash128 chromaCacheKey(const Hash128& trackKey, std::string_view sourceKey, const ChromaConfig& c) {
    analysis::ByteWriter key;
    key.str(kChromaCacheKind);
    key.pod(kChromaCacheVersion);
    key.pod(trackKey.lo);
    key.pod(trackKey.hi);
    key.str(sourceKey);
    // Every field of ChromaConfig.
    key.pod(c.hopSeconds);
    key.pod(c.windowSeconds);
    key.pod(c.subHopSeconds);
    key.pod(c.minHz);
    key.pod(c.maxHz);
    key.pod(c.peakFloor);
    key.pod(c.peakRangeDb);
    return key.hash();
}

std::optional<ChromaTrack> cachedChroma(const Hash128& trackKey, std::string_view sourceKey,
                                        analysis::AnalysisCache& cache, const ChromaConfig& config) {
    if (trackKey == Hash128{}) {
        return std::nullopt;
    }
    const auto stored = cache.read(kChromaCacheKind, chromaCacheKey(trackKey, sourceKey, config));
    return stored ? deserialiseChroma(*stored) : std::nullopt;
}

void storeChroma(const Hash128& trackKey, std::string_view sourceKey, analysis::AnalysisCache& cache,
                 const ChromaTrack& track, const ChromaConfig& config) {
    if (trackKey == Hash128{}) {
        return;
    }
    cache.write(kChromaCacheKind, chromaCacheKey(trackKey, sourceKey, config), serialiseChroma(track));
}

// ---- keys -----------------------------------------------------------------------------------------------------------

namespace {

using Profile = std::array<double, 12>;

// Krumhansl and Kessler (1982), tonic first.
constexpr Profile kKkMajor{6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
constexpr Profile kKkMinor{6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17};
// Temperley (2001), the Kostka-Payne based profiles.
constexpr Profile kTmMajor{5.0, 2.0, 3.5, 2.0, 4.5, 4.0, 2.0, 4.5, 2.0, 3.5, 1.5, 4.0};
constexpr Profile kTmMinor{5.0, 2.0, 3.5, 4.5, 2.0, 4.0, 2.0, 4.5, 3.5, 2.0, 1.5, 4.0};
// The scale's seven notes at 1, the tonic at 2 and the dominant at 1.5; the rest 0.
constexpr Profile kDiMajor{2.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.5, 0.0, 1.0, 0.0, 1.0};
constexpr Profile kDiMinor{2.0, 0.0, 1.0, 1.0, 0.0, 1.0, 0.0, 1.5, 1.0, 0.0, 1.0, 0.0}; // natural minor

const Profile& profileOf(KeyProfile p, bool minor) {
    switch (p) {
    case KeyProfile::Temperley: return minor ? kTmMinor : kTmMajor;
    case KeyProfile::Diatonic: return minor ? kDiMinor : kDiMajor;
    case KeyProfile::Krumhansl: break;
    }
    return minor ? kKkMinor : kKkMajor;
}

double pearson(const std::array<double, 12>& x, const Profile& profile, int tonic) {
    double mx = 0.0, my = 0.0;
    for (std::size_t i = 0; i < 12; ++i) {
        mx += x[i];
        my += profile[i];
    }
    mx /= 12.0;
    my /= 12.0;
    double sxy = 0.0, sxx = 0.0, syy = 0.0;
    for (std::size_t i = 0; i < 12; ++i) {
        const double a = x[(i + static_cast<std::size_t>(tonic)) % 12] - mx;
        const double b = profile[i] - my;
        sxy += a * b;
        sxx += a * a;
        syy += b * b;
    }
    return sxx > 1e-12 && syy > 1e-12 ? sxy / std::sqrt(sxx * syy) : 0.0;
}

} // namespace

const char* keyProfileName(KeyProfile p) {
    switch (p) {
    case KeyProfile::Krumhansl: return "Krumhansl-Kessler";
    case KeyProfile::Temperley: return "Temperley";
    case KeyProfile::Diatonic: return "diatonic template";
    }
    return "Krumhansl-Kessler";
}

std::string KeyReading::name() const {
    return std::string(kNoteNames[static_cast<std::size_t>(tonic) % 12]) + (minor ? " minor" : " major");
}

KeyEstimate estimateKey(const ChromaTrack& chroma, TimeSpan span, const KeyConfig& config) {
    KeyEstimate out;
    out.span = span;
    out.verdict = "no clear key";
    out.provenance.kind = ValueKind::Estimated;
    out.provenance.source = std::string("engine: chroma, ") + keyProfileName(config.profile);

    // The profile: each frame counts as the same amount of music whatever its level, so a loud section does not decide
    // the key of a quiet one; a frame with no pitched sound counts for nothing.
    std::array<double, 12> profile{};
    std::size_t used = 0;
    const double hop = chroma.hopSeconds;
    const auto first = static_cast<std::size_t>(std::max(0.0, std::floor(span.start / hop)));
    const auto last = std::min(chroma.frames.size(), static_cast<std::size_t>(std::max(0.0, std::ceil(span.end / hop))));
    for (std::size_t i = first; i < last; ++i) {
        double sum = 0.0;
        for (const float v : chroma.frames[i]) {
            sum += v;
        }
        if (sum < 1e-3) {
            continue;
        }
        for (std::size_t pc = 0; pc < 12; ++pc) {
            profile[pc] += chroma.frames[i][pc] / sum;
        }
        ++used;
    }
    if (used < 2) {
        out.provenance.basis = {"there is no pitched sound in this span"};
        return out;
    }
    double total = 0.0;
    for (const double v : profile) {
        total += v;
    }
    double entropy = 0.0;
    for (const double v : profile) {
        const double p = v / total;
        entropy -= p > 0.0 ? p * std::log(p) : 0.0;
    }
    entropy /= std::log(12.0);

    struct Scored {
        KeyReading key;
        double r;
    };
    std::vector<Scored> all;
    for (int tonic = 0; tonic < 12; ++tonic) {
        for (const bool minor : {false, true}) {
            KeyReading k;
            k.tonic = tonic;
            k.minor = minor;
            const double r = pearson(profile, profileOf(config.profile, minor), tonic);
            k.correlation = static_cast<float>(r);
            all.push_back({k, r});
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Scored& a, const Scored& b) { return a.r > b.r; });
    const Scored& best = all.front();
    const auto find = [&](int tonic, bool minor) -> const Scored& {
        return *std::find_if(all.begin(), all.end(), [&](const Scored& s) { return s.key.tonic == tonic && s.key.minor == minor; });
    };
    // The answer a second reading would give: the best key that is not the relative or the parallel of the first.
    const int relativeTonic = best.key.minor ? (best.key.tonic + 3) % 12 : (best.key.tonic + 9) % 12;
    const Scored& relative = find(relativeTonic, !best.key.minor);
    const Scored& parallel = find(best.key.tonic, !best.key.minor);
    const Scored* next = nullptr;
    for (const Scored& s : all) {
        if (&s != &best && &s != &relative && &s != &parallel) {
            next = &s;
            break;
        }
    }

    const bool flat = entropy > static_cast<double>(config.maxEntropy);
    if (best.r < static_cast<double>(config.minCorrelation) || flat) {
        out.provenance.confidence = 0.0f;
        out.provenance.basis = {flat ? "every pitch class is about equally present, so no key stands out"
                                     : "no key fits the notes better than a weak match"};
        return out;
    }

    out.key = best.key;
    out.verdict = best.key.name();
    // The margin: how far the best key stands above the best key that is not its relative or parallel (those are named,
    // not counted against it), and how well it fits at all.
    const double clear = next ? std::clamp((best.r - next->r) / 0.15, 0.0, 1.0) : 1.0;
    const double fit = std::clamp((best.r - static_cast<double>(config.minCorrelation)) / 0.35, 0.0, 1.0);
    out.provenance.confidence = static_cast<float>(0.5 * clear + 0.5 * fit);
    out.provenance.basis = {fmt::format("the notes played over {:.0f} s fit {} (correlation {:.2f})",
                                        static_cast<double>(used) * hop, best.key.name(), best.r)};
    out.alternatives.push_back({relative.key, "relative"});
    out.alternatives.push_back({parallel.key, "parallel"});
    if (next) {
        out.alternatives.push_back({next->key, "next best"});
    }
    return out;
}

SongKeys findKeys(const SongInput& song, const ChromaTrack& chroma, const KeyConfig& config) {
    SongKeys out;
    const double length = song.durationSeconds > 0.0 ? song.durationSeconds : chroma.durationSeconds();
    out.whole = estimateKey(chroma, {0.0, length}, config);
    out.whole.provenance.basis.push_back("heard: " + (chroma.source.empty() ? std::string("mix") : chroma.source));
    if (chroma.tuningCents != 0.0) {
        out.whole.provenance.basis.push_back(
            fmt::format("tuning {:.0f} cents from A = 440 Hz, removed", chroma.tuningCents));
    }
    for (const SectionInput& s : song.sections) {
        if (s.end - s.start < config.minSectionSeconds) {
            out.unavailable.push_back({"sections." + s.id + ".key",
                                   fmt::format("the section is shorter than {:.0f} seconds, too short to hold a key of its own",
                                               config.minSectionSeconds)});
            continue;
        }
        out.sections.push_back({s.id, estimateKey(chroma, {s.start, s.end}, config)});
    }
    return out;
}

} // namespace avgen::music
