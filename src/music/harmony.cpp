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
constexpr std::uint32_t kChromaCacheVersion = 2;
constexpr std::uint64_t kMaxChromaFrames = 1u << 20; // 145 hours at half a second

constexpr std::array<const char*, 12> kNoteNames{"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

// The spectrum is read on a log-frequency axis of five bins to a semitone from C2 (65.4 Hz) up five octaves.
constexpr std::size_t kBinsPerSemitone = 5;
constexpr std::size_t kSemitones = 60;
constexpr std::size_t kLogBins = kSemitones * kBinsPerSemitone;
constexpr double kC2Hz = 65.40639;

std::size_t windowSamples(std::uint32_t rate) { return rate >= 32000 ? 16384 : 8192; }

// The smallest index at which `bins * rate / n` reaches `hz`.
std::size_t firstBinAtOrAbove(double hz, double binHz) { return static_cast<std::size_t>(std::max(0.0, std::ceil(hz / binHz - 1e-9))); }

float median21(const std::array<float, kLogBins>& x, std::size_t at, std::size_t width) {
    std::array<float, 64> v{};
    const auto half = static_cast<std::ptrdiff_t>(width / 2);
    for (std::size_t k = 0; k < width; ++k) {
        const std::ptrdiff_t j = std::clamp<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(at) - half + static_cast<std::ptrdiff_t>(k), 0,
                                                            static_cast<std::ptrdiff_t>(kLogBins) - 1); // the edge repeats
        v[k] = x[static_cast<std::size_t>(j)];
    }
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(width / 2), v.begin() + static_cast<std::ptrdiff_t>(width));
    return v[width / 2];
}

} // namespace

// ---- chroma ---------------------------------------------------------------------------------------------------------

ChromaTrack computeChroma(std::span<const float> mono, std::uint32_t sampleRate, const ChromaConfig& config,
                          const ChromaProgress& progress) {
    ChromaTrack out;
    out.hopSeconds = config.hopSeconds;
    out.source = "mix";
    const std::size_t n = windowSamples(sampleRate);
    if (sampleRate < 8000 || mono.size() < n || config.hopSeconds <= 0.0) {
        return out;
    }
    const std::size_t hop = n / 2;
    const std::size_t windows = (mono.size() - n) / hop + 1;
    const std::size_t width = std::min<std::size_t>(config.whiteningBins | 1u, 63);

    analysis::RealFFT fft(n);
    std::vector<float> window(n);
    for (std::size_t i = 0; i < n; ++i) {
        window[i] = 0.5f - 0.5f * static_cast<float>(std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(n)));
    }
    const double binHz = static_cast<double>(sampleRate) / static_cast<double>(n);
    // Each log bin covers the FFT bins from a twentieth of a semitone under its centre to the same over.
    std::vector<std::size_t> lo(kLogBins), hi(kLogBins);
    for (std::size_t k = 0; k < kLogBins; ++k) {
        const double c = kC2Hz * std::pow(2.0, static_cast<double>(k) / 60.0);
        lo[k] = std::min(firstBinAtOrAbove(c * std::pow(2.0, -1.0 / 120.0), binHz), fft.binCount() - 1);
        hi[k] = std::min(std::max(firstBinAtOrAbove(c * std::pow(2.0, 1.0 / 120.0), binHz), lo[k] + 1), fft.binCount());
    }

    // Pass 1: each window's spectrum on the log axis, with what stands out of the local median kept: a drum hit or noise
    // is wide and lifts its surroundings with it, a note is a narrow peak above them.
    std::vector<std::array<float, kLogBins>> white(windows);
    std::vector<float> buffer(n), mag(fft.binCount());
    std::array<float, kLogBins> logSpec{};
    std::array<double, kLogBins> total{};
    for (std::size_t w = 0; w < windows; ++w) {
        if (progress && w % 16 == 0 && !progress(static_cast<double>(w) / static_cast<double>(windows))) {
            out.frames.clear();
            return out; // stopped: nothing half-made is returned
        }
        for (std::size_t i = 0; i < n; ++i) {
            buffer[i] = mono[w * hop + i] * window[i];
        }
        fft.magnitude(buffer, mag);
        for (std::size_t k = 0; k < kLogBins; ++k) {
            float m = 0.0f;
            for (std::size_t b = lo[k]; b < hi[k]; ++b) {
                m = std::max(m, mag[b]);
            }
            // `magnitude` reads a sine of amplitude A as A/2 under a Hann window (coherent gain 0.5): put it back.
            logSpec[k] = std::log1p(1000.0f * 2.0f * m);
        }
        for (std::size_t k = 0; k < kLogBins; ++k) {
            const float v = std::max(0.0f, logSpec[k] - median21(logSpec, k, width));
            white[w][k] = v;
            total[k] += v;
        }
    }

    // The tuning: of the five offsets inside a semitone, the one the music's energy sits on.
    std::array<double, kBinsPerSemitone> perOffset{};
    for (std::size_t k = 0; k < kLogBins; ++k) {
        perOffset[k % kBinsPerSemitone] += total[k];
    }
    const auto offset = static_cast<std::size_t>(std::max_element(perOffset.begin(), perOffset.end()) - perOffset.begin());
    out.tuningCents = 20.0 * (offset > 2 ? static_cast<double>(offset) - 5.0 : static_cast<double>(offset));

    // Pass 2: pitch classes. Each semitone takes its centre bin at the found offset and half of each neighbour; an
    // offset past the middle of the semitone belongs to the next one up. The first `octaves` octaves (C2 to C6) are
    // folded into one.
    std::vector<std::array<float, 12>> perWindow(windows);
    std::vector<float> peak(windows, 0.0f);
    std::vector<float> energy(windows, 0.0f);
    for (std::size_t w = 0; w < windows; ++w) {
        std::array<float, kSemitones> y{};
        for (std::size_t j = 0; j < kSemitones; ++j) {
            for (int d = -1; d <= 1; ++d) {
                const auto idx = static_cast<std::ptrdiff_t>(j * kBinsPerSemitone + offset) + d;
                if (idx >= 0 && idx < static_cast<std::ptrdiff_t>(kLogBins)) {
                    y[j] += white[w][static_cast<std::size_t>(idx)] * (d == 0 ? 1.0f : 0.5f);
                }
            }
        }
        if (offset > 2) {
            for (std::size_t j = kSemitones - 1; j > 0; --j) {
                y[j] = y[j - 1];
            }
            y[0] = 0.0f;
        }
        auto& c = perWindow[w];
        c.fill(0.0f);
        for (std::size_t j = 0; j < static_cast<std::size_t>(config.octaves) * 12 && j < kSemitones; ++j) {
            c[j % 12] += y[j];
        }
        for (const float v : c) {
            energy[w] += v;
        }
        peak[w] = *std::max_element(white[w].begin(), white[w].end());
    }
    const float loudest = *std::max_element(energy.begin(), energy.end());

    // Output frames of `hopSeconds`: the sum of the windows' profiles, each counting the same whatever its level (a
    // loud window does not decide the key of a quiet one), and only windows with at least `validShare` of the loudest.
    const double duration = static_cast<double>(mono.size()) / sampleRate;
    const auto frameCount = static_cast<std::size_t>(std::ceil(duration / config.hopSeconds));
    out.frames.assign(frameCount, {});
    out.pitched.assign(frameCount, 0.0f);
    for (std::size_t w = 0; w < windows; ++w) {
        const double mid = (static_cast<double>(w * hop) + 0.5 * static_cast<double>(n)) / sampleRate;
        const auto f = std::min(frameCount - 1, static_cast<std::size_t>(mid / config.hopSeconds));
        out.pitched[f] = std::max(out.pitched[f], peak[w]);
        if (!(energy[w] > config.validShare * loudest) || !(energy[w] > 0.0f)) {
            continue;
        }
        for (std::size_t pc = 0; pc < 12; ++pc) {
            out.frames[f][pc] += perWindow[w][pc] / energy[w];
        }
    }
    return out;
}

ChromaTrack computeChroma(const audio::AudioFile& file, const ChromaConfig& config, const ChromaProgress& progress) {
    return computeChroma(file.mono(), file.sampleRate(), config, progress);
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
        if (out.pitched.size() < out.frames.size()) {
            out.pitched.resize(out.frames.size(), 0.0f);
        }
        for (std::size_t i = 0; i < t.frames.size(); ++i) {
            if (i < t.pitched.size()) {
                out.pitched[i] = std::max(out.pitched[i], t.pitched[i]);
            }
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
    for (std::size_t i = 0; i < track.frames.size(); ++i) {
        for (const float v : track.frames[i]) {
            w.pod(v);
        }
        w.pod(i < track.pitched.size() ? track.pitched[i] : 0.0f);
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
        count * 13 * sizeof(float) > bytes.size() || !(out.hopSeconds > 0.0)) {
        return std::nullopt;
    }
    out.frames.resize(static_cast<std::size_t>(count));
    out.pitched.resize(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < out.frames.size(); ++i) {
        for (float& v : out.frames[i]) {
            if (!r.pod(v) || !std::isfinite(v)) {
                return std::nullopt;
            }
        }
        if (!r.pod(out.pitched[i]) || !std::isfinite(out.pitched[i])) {
            return std::nullopt;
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
    key.pod(c.whiteningBins);
    key.pod(c.octaves);
    key.pod(c.validShare);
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

// The scale's seven notes at 1, the tonic at 2 and the dominant at 1.5; the rest 0. No corpus behind it (ADR-3201).
constexpr Profile kMajor{2.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.5, 0.0, 1.0, 0.0, 1.0};
constexpr Profile kMinor{2.0, 0.0, 1.0, 1.0, 0.0, 1.0, 0.0, 1.5, 1.0, 0.0, 1.0, 0.0}; // natural minor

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

std::string KeyReading::name() const {
    return std::string(kNoteNames[static_cast<std::size_t>(tonic) % 12]) + (minor ? " minor" : " major");
}

KeyEstimate estimateKey(const ChromaTrack& chroma, TimeSpan span, const KeyConfig& config) {
    KeyEstimate out;
    out.span = span;
    out.verdict = "no clear key";
    out.provenance.kind = ValueKind::Estimated;
    out.provenance.source = "engine: chroma, diatonic template";

    std::array<double, 12> profile{};
    std::size_t used = 0, frames = 0, pitchedFrames = 0;
    const double hop = chroma.hopSeconds;
    const auto first = static_cast<std::size_t>(std::max(0.0, std::floor(span.start / hop)));
    const auto last = std::min(chroma.frames.size(), static_cast<std::size_t>(std::max(0.0, std::ceil(span.end / hop))));
    for (std::size_t i = first; i < last; ++i) {
        ++frames;
        if (i < chroma.pitched.size() && chroma.pitched[i] >= config.minPitchedPeak) {
            ++pitchedFrames;
        }
        double sum = 0.0;
        for (const float v : chroma.frames[i]) {
            sum += v;
        }
        if (sum < 1e-3) {
            continue;
        }
        for (std::size_t pc = 0; pc < 12; ++pc) {
            profile[pc] += chroma.frames[i][pc];
        }
        ++used;
    }
    // "No clear key" is for music with no pitched sound at all: drums alone, noise, silence. Anything with notes in it
    // gets its best key, whatever its confidence.
    if (used < 2 || frames == 0 || static_cast<double>(pitchedFrames) < config.minPitchedShare * static_cast<double>(frames)) {
        out.provenance.confidence = 0.0f;
        out.provenance.basis = {"no pitched sound stands out in this span"};
        return out;
    }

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
            const double r = pearson(profile, minor ? kMinor : kMajor, tonic);
            k.correlation = static_cast<float>(r);
            all.push_back({k, r});
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Scored& a, const Scored& b) { return a.r > b.r; });
    const Scored& best = all.front();
    const auto find = [&](int tonic, bool minor) -> const Scored& {
        return *std::find_if(all.begin(), all.end(), [&](const Scored& s) { return s.key.tonic == tonic && s.key.minor == minor; });
    };
    const int relativeTonic = best.key.minor ? (best.key.tonic + 3) % 12 : (best.key.tonic + 9) % 12;
    const Scored& relative = find(relativeTonic, !best.key.minor);
    const Scored& parallel = find(best.key.tonic, !best.key.minor);
    const Scored* next = nullptr; // the best key that is neither the relative nor the parallel
    for (const Scored& s : all) {
        if (&s != &best && &s != &relative && &s != &parallel) {
            next = &s;
            break;
        }
    }

    out.key = best.key;
    out.verdict = best.key.name();
    // Confidence from how well the key fits and how far it stands over the runner-up that is not its relative or
    // parallel (those are named, not counted against it). The weights were fitted on the tune songs (ADR-3201).
    const double margin = next ? best.r - next->r : best.r;
    const double fit = std::clamp((best.r - config.fitFloor) / config.fitSpan, 0.0, 1.0);
    const double clear = std::clamp(margin / config.marginSpan, 0.0, 1.0);
    out.provenance.confidence = static_cast<float>(config.fitWeight * fit + (1.0 - config.fitWeight) * clear);
    out.provenance.basis = {fmt::format("the notes played over {:.0f} s fit {} (correlation {:.2f}, {:.2f} over the next key)",
                                        static_cast<double>(used) * hop, best.key.name(), best.r, margin)};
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
