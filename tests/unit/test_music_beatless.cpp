// ADR-3200 package G: structure for music with no beat, and the judgement of whether there is a steady beat.
//
// What these tests hold to: music with no beat is judged to have none, and still gets sections, on a time grid, marked
// as found without a beat; music with a steady beat at any ordinary tempo, with kick-only, hat-only, syncopated and
// swung patterns, is never called beatless, and gets exactly the sections it got before; a track too short or too quiet
// is still refused; the new fields survive the analysis cache. The last case runs on the Music Lab's generated songs
// when AVGEN_MUSIC_LAB_SONGS names their folder, and is skipped (with the reason) when not.

#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"
#include "analysis/structure.hpp"
#include "audio/audio_file.hpp"
#include "music/song_job.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::analysis;
using Catch::Matchers::WithinAbs;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;
using Mono = std::vector<float>;

void ensure(Mono& m, double seconds) {
    const auto n = static_cast<std::size_t>(seconds * kRate);
    if (m.size() < n) {
        m.resize(n, 0.0f);
    }
}

std::uint32_t lcg(std::uint32_t& x) {
    x = x * 1664525u + 1013904223u;
    return x;
}

double uniform(std::uint32_t& x) { return static_cast<double>(lcg(x) >> 8) / static_cast<double>(1u << 24); }

// One kind of music: a chord's partials, a brightness, a level.
struct Material {
    std::vector<double> partials;
    float level;
    float brightness;
};

const Material kA{{220.0, 277.2, 329.6, 1760.0}, 0.30f, 0.15f};
const Material kB{{293.7, 370.0, 440.0, 1760.0}, 0.50f, 0.85f};
const Material kC{{246.9, 311.1, 370.0, 1760.0}, 0.20f, 0.30f};

void pad(Mono& m, double t0, double seconds, const Material& mat) {
    ensure(m, t0 + seconds);
    const auto first = static_cast<std::size_t>(t0 * kRate);
    const auto count = static_cast<std::size_t>(seconds * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        const double fade = std::min({1.0, x / 1.5, (seconds - x) / 1.5});
        double v = 0.0;
        for (std::size_t p = 0; p < mat.partials.size(); ++p) {
            const double amp = p + 1 == mat.partials.size() ? mat.level * mat.brightness : mat.level;
            v += amp * std::sin(2.0 * std::numbers::pi * mat.partials[p] * x);
        }
        m[first + i] += 0.5f * static_cast<float>(fade * v);
    }
}

// A bell at an irregular moment: a decaying sine.
void bell(Mono& m, double t, double hz, float amp) {
    ensure(m, t + 1.0);
    const auto first = static_cast<std::size_t>(t * kRate);
    for (std::size_t i = 0; i < static_cast<std::size_t>(0.9 * kRate); ++i) {
        const double x = static_cast<double>(i) / kRate;
        m[first + i] += amp * static_cast<float>(std::exp(-x * 5.0) * std::sin(2.0 * std::numbers::pi * hz * x));
    }
}

// `order` materials of `each` seconds, with bells at gaps of 0.35 to 2.4 s that follow nothing.
struct Piece {
    Mono mono;
    std::vector<double> boundaries;
};
Piece beatless(const std::vector<const Material*>& order, double each, std::uint32_t seed = 5) {
    Piece p;
    std::uint32_t x = seed;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (i > 0) {
            p.boundaries.push_back(static_cast<double>(i) * each);
        }
        pad(p.mono, static_cast<double>(i) * each, each, *order[i]);
    }
    const double total = static_cast<double>(order.size()) * each;
    for (double t = 1.0; t < total - 1.0; t += 0.35 + 2.05 * uniform(x)) {
        bell(p.mono, t, 700.0 + 900.0 * uniform(x), 0.12f);
    }
    return p;
}

// A beat. `pattern` is which sixteenths of a 4/4 bar are hit; `swing` delays every second eighth by that share of one.
struct Groove {
    std::vector<int> sixteenths;
    double swing = 0.0;
    bool kick = true; // a low thump; else a high tick
};

void drum(Mono& m, double t, bool kick, float amp) {
    ensure(m, t + 0.2);
    const auto first = static_cast<std::size_t>(t * kRate);
    for (std::size_t i = 0; i < static_cast<std::size_t>(0.15 * kRate); ++i) {
        const double x = static_cast<double>(i) / kRate;
        const double env = std::exp(-x * (kick ? 28.0 : 90.0));
        m[first + i] += amp * static_cast<float>(env * std::sin(2.0 * std::numbers::pi * (kick ? 60.0 : 5000.0) * x));
    }
}

Piece steadyPiece(const std::vector<const Material*>& order, double each, double bpm, const Groove& g) {
    Piece p;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (i > 0) {
            p.boundaries.push_back(static_cast<double>(i) * each);
        }
        pad(p.mono, static_cast<double>(i) * each, each, *order[i]);
    }
    const double total = static_cast<double>(order.size()) * each;
    const double sixteenth = 60.0 / bpm / 4.0;
    for (double bar = 0.0; bar * sixteenth * 16.0 < total - 1.0; bar += 1.0) {
        for (const int s : g.sixteenths) {
            double t = (bar * 16.0 + s) * sixteenth;
            if (s % 4 == 2) {
                t += g.swing * 2.0 * sixteenth; // the off-eighths
            }
            if (t < total - 0.3) {
                drum(p.mono, t, g.kick, g.kick ? 0.5f : 0.25f);
            }
        }
    }
    return p;
}

AnalysisTrack analyse(const Mono& m) {
    return AnalysisTrack::analyze(audio::AudioFile::fromInterleaved(m, 1, kRate), AnalyzerConfig{});
}

bool near(const std::vector<double>& truth, double t, double tol) {
    return std::any_of(truth.begin(), truth.end(), [&](double b) { return std::abs(b - t) <= tol; });
}

} // namespace

TEST_CASE("steady beat: music with no beat is judged to have none", "[music][music-g][beatless]") {
    const Piece p = beatless({&kA, &kB, &kA, &kB, &kC, &kA}, 20.0);
    const auto track = analyse(p.mono);
    const SteadyBeat s = judgeSteadyBeat(track);
    INFO(s.basis << " consistency " << s.consistency << " periodicity " << s.periodicity);
    CHECK_FALSE(s.steady);
    CHECK(s.windows > 10);
    CHECK(s.confidence > 0.3f);
    CHECK_FALSE(s.basis.empty());
    // The tracker draws a grid anyway, which is the fault this judgement exists to catch.
    CHECK(track.beats().beatTimes.size() >= 8);
}

TEST_CASE("steady beat: a beat at any ordinary tempo, in any ordinary pattern, is steady", "[music][music-g][beatless]") {
    struct Case {
        const char* name;
        double bpm;
        Groove groove;
    };
    const std::vector<Case> cases{
        {"four on the floor, 70", 70.0, {{0, 4, 8, 12}, 0.0, true}},
        {"four on the floor, 124", 124.0, {{0, 4, 8, 12}, 0.0, true}},
        {"four on the floor, 174", 174.0, {{0, 4, 8, 12}, 0.0, true}},
        {"kick on 1 and 3 only, 90", 90.0, {{0, 8}, 0.0, true}},
        {"hats only on the eighths, 110", 110.0, {{0, 2, 4, 6, 8, 10, 12, 14}, 0.0, false}},
        {"syncopated, 100", 100.0, {{0, 3, 6, 10, 12}, 0.0, true}},
        {"swung eighths, 130", 130.0, {{0, 2, 4, 6, 8, 10, 12, 14}, 0.33, false}},
    };
    for (const Case& c : cases) {
        INFO(c.name);
        const Piece p = steadyPiece({&kA, &kB, &kA, &kB}, 20.0, c.bpm, c.groove);
        const auto track = analyse(p.mono);
        const SteadyBeat s = judgeSteadyBeat(track);
        INFO(s.basis);
        CHECK(s.steady);
        const auto found = detectStructure(track);
        REQUIRE(found.has_value());
        CHECK_FALSE(found->foundWithoutBeat);
        CHECK(found->steadyBeat.steady);
    }
}

TEST_CASE("structure: on a forced time grid the sections are found without the beat and say so", "[music][music-g][beatless]") {
    const Piece p = beatless({&kA, &kB, &kA, &kB, &kC, &kA}, 20.0);
    const auto track = analyse(p.mono);
    StructureConfig grid;
    grid.forceTimeGrid = true;
    const auto found = detectStructure(track, grid);
    REQUIRE(found.has_value());
    CHECK(found->foundWithoutBeat);
    CHECK(found->tempoBpm == 0.0f);
    CHECK(found->beatTimes.empty());
    CHECK_FALSE(found->steadyBeat.steady);
    CHECK(found->sections.size() >= 3);
    CHECK(found->validate().has_value());
    CHECK_THAT(found->sections.front().startSeconds, WithinAbs(0.0, 1e-9));
    // Most placed boundaries are found, to within three seconds, and most found ones are placed.
    std::size_t hit = 0;
    for (const double b : p.boundaries) {
        const auto& s = found->sections;
        hit += std::any_of(s.begin() + 1, s.end(), [&](const SongSection& x) { return std::abs(x.startSeconds - b) <= 3.0; }) ? 1u : 0u;
    }
    INFO(hit << " of " << p.boundaries.size() << " boundaries found, " << found->sections.size() << " sections");
    CHECK(hit >= 4);
    std::size_t real = 0;
    for (std::size_t i = 1; i < found->sections.size(); ++i) {
        real += near(p.boundaries, found->sections[i].startSeconds, 3.0) ? 1u : 0u;
    }
    CHECK(real + 1 >= found->sections.size() - 1);
    // The repeated material is grouped: the first and third sections are the same music.
    bool grouped = false;
    for (const SongSection& a : found->sections) {
        for (const SongSection& b : found->sections) {
            grouped = grouped || (&a != &b && a.repetitionGroup >= 0 && a.repetitionGroup == b.repetitionGroup);
        }
    }
    CHECK(grouped);
}

namespace {
void expectSameStructure(const SongStructure& a, const SongStructure& b) {
    REQUIRE(a.sections.size() == b.sections.size());
    for (std::size_t i = 0; i < a.sections.size(); ++i) {
        CHECK(a.sections[i].startSeconds == b.sections[i].startSeconds);
        CHECK(a.sections[i].endSeconds == b.sections[i].endSeconds);
        CHECK(a.sections[i].function == b.sections[i].function);
        CHECK(a.sections[i].repetitionGroup == b.sections[i].repetitionGroup);
        CHECK(a.sections[i].startConfidence == b.sections[i].startConfidence);
        CHECK(a.sections[i].labelConfidence == b.sections[i].labelConfidence);
        CHECK(a.sections[i].energy == b.sections[i].energy);
    }
    CHECK(a.beatTimes == b.beatTimes);
    CHECK(a.novelty == b.novelty);
    CHECK(a.tempoBpm == b.tempoBpm);
}
} // namespace

TEST_CASE("structure: the steady-beat judgement never changes the sections of a track the tracker gave beats",
          "[music][music-g][beatless]") {
    // One piece the judgement calls steady and one it does not. In both the tracker's beats are used and the result
    // is what it was before the judgement existed: the grid length setting, which only a time grid reads, changes nothing.
    const Piece beaty = steadyPiece({&kA, &kB, &kA, &kB, &kC, &kA}, 16.0, 120.0, {{0, 4, 8, 12}, 0.0, true});
    const Piece loose = beatless({&kA, &kB, &kA, &kB, &kC, &kA}, 20.0);
    for (const Piece* p : {&beaty, &loose}) {
        const auto track = analyse(p->mono);
        StructureConfig other;
        other.beatlessGridSeconds = 0.25;
        const auto a = detectStructure(track);
        const auto b = detectStructure(track, other);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        CHECK_FALSE(a->foundWithoutBeat);
        CHECK(a->beatTimes == track.beats().beatTimes);
        CHECK(a->tempoBpm == track.beats().tempoBpm);
        expectSameStructure(*a, *b);
    }
    CHECK(judgeSteadyBeat(analyse(beaty.mono)).steady);
    CHECK_FALSE(judgeSteadyBeat(analyse(loose.mono)).steady);
}

TEST_CASE("structure: too short or too quiet is refused; with fewer than eight beats the time grid is the fallback",
          "[music][music-g][beatless]") {
    const auto quiet = analyse(Mono(kRate * 40, 0.0f));
    const auto refused = detectStructure(quiet);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("beat grid") != std::string::npos);
    StructureConfig grid;
    grid.forceTimeGrid = true;
    CHECK_FALSE(detectStructure(quiet, grid).has_value());
}

TEST_CASE("sections job: sections on a forced time grid are kept with the judgement",
          "[music][music-g][beatless]") {
    const Piece p = beatless({&kA, &kB, &kA, &kB, &kC, &kA}, 20.0);
    const auto track = std::make_shared<const AnalysisTrack>(analyse(p.mono));
    const fs::path dir = fs::temp_directory_path() / "avgen-music-g-beatless-cache";
    fs::remove_all(dir);
    AnalysisCache cache(dir);
    Hash128 key;
    key.lo = 5;
    key.hi = 9;
    StructureConfig grid;
    grid.forceTimeGrid = true;
    const auto first = music::detectSections(track, key, cache, {}, grid);
    REQUIRE(first.structure.has_value());
    CHECK(first.structure->foundWithoutBeat);
    CHECK_FALSE(first.fromCache);
    const auto second = music::detectSections(track, key, cache, {}, grid);
    REQUIRE(second.structure.has_value());
    CHECK(second.fromCache);
    CHECK(second.structure->foundWithoutBeat);
    CHECK(second.structure->steadyBeat.steady == first.structure->steadyBeat.steady);
    CHECK(second.structure->steadyBeat.basis == first.structure->steadyBeat.basis);
    CHECK(second.structure->steadyBeat.windows == first.structure->steadyBeat.windows);
    CHECK(second.structure->sections.size() == first.structure->sections.size());
    // The switch is part of the key.
    CHECK_FALSE(music::cachedSections(key, cache).has_value());
    fs::remove_all(dir);
}

// ---- the lab's generated songs -------------------------------------------------------------------------------------

TEST_CASE("lab: only the ambient song has no steady beat, and it still gets sections", "[music][music-g][beatless][lab]") {
    const char* root = std::getenv("AVGEN_MUSIC_LAB_SONGS");
    if (root == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set: the Music Lab's generated songs are not on this machine");
    }
    for (const char* id : {"g1-house", "g2-ambient", "g3-seven-eight", "g4-polyrhythm", "g5-ramp", "g6-relations",
                           "g7-two-choruses", "g8-traps"}) {
        INFO(id);
        const fs::path dir = fs::path(root) / id;
        std::ifstream in(dir / "truth.json");
        REQUIRE(in.good());
        const auto truth = nlohmann::json::parse(in);
        auto file = audio::AudioFile::load(dir / truth["audio"]["mix"].get<std::string>());
        REQUIRE(file.has_value());
        const auto track = AnalysisTrack::analyze(*file, AnalyzerConfig{});
        const auto found = detectStructure(track);
        REQUIRE(found.has_value());
        const bool ambient = std::string(id) == "g2-ambient";
        INFO(found->steadyBeat.basis);
        CHECK(found->steadyBeat.steady == !ambient);
        CHECK_FALSE(found->foundWithoutBeat);
        if (ambient) {
            CHECK(found->sections.size() >= 3);
        }
    }
}
