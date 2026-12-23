// ADR-3200 package G: entrances, exits, silences, builds, drops and breaks.
//
// What these tests hold to: the answers on a hand-made song whose events are known by construction (a 120 BPM groove
// with an intro, a break, a build and a drop), from the mix alone and with its stems; a riser that ends in nothing is a
// build with no drop; a fade-out is not a break; one reading alone is not a build; a drop with nothing before it is not
// a drop; digital silence is one silence, not an exit and an entrance per stem; a song with no beat grid is read in
// seconds. The last cases run on the Music Lab's generated songs when AVGEN_MUSIC_LAB_SONGS names their folder, and are
// skipped (with the reason) when not.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "music/events.hpp"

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
using namespace avgen::music;
using Catch::Matchers::WithinAbs;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;
using Mono = std::vector<float>;
constexpr double kBeat = 0.5; // 120 BPM
constexpr double kBar = 2.0;

void ensure(Mono& m, double seconds) {
    const auto n = static_cast<std::size_t>(seconds * kRate);
    if (m.size() < n) {
        m.resize(n, 0.0f);
    }
}

std::uint32_t seedState = 1;
float noise() {
    seedState = seedState * 1664525u + 1013904223u;
    return static_cast<float>(seedState >> 8) / static_cast<float>(1u << 24) * 2.0f - 1.0f;
}

double fadeAt(double t, double a, double b, double edge = 0.03) { return std::min({1.0, (t - a) / edge, (b - t) / edge}); }

void kick(Mono& m, double a, double b) {
    ensure(m, b);
    for (double t = a; t < b - 0.2; t += kBeat) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.2 * kRate); ++i) {
            const double x = static_cast<double>(i) / kRate;
            m[first + i] += 0.6f * static_cast<float>(std::exp(-x * 22.0) * std::sin(2.0 * std::numbers::pi * 55.0 * x));
        }
    }
}

void bassLine(Mono& m, double a, double b) {
    ensure(m, b);
    for (auto i = static_cast<std::size_t>(a * kRate); i < static_cast<std::size_t>(b * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        m[i] += 0.3f * static_cast<float>(fadeAt(t, a, b) * (std::sin(2.0 * std::numbers::pi * 55.0 * t) + 0.3 * std::sin(2.0 * std::numbers::pi * 110.0 * t)));
    }
}

// A tick every `step` seconds, noisy and bright.
void hats(Mono& m, double a, double b, double step, float amp = 0.12f) {
    ensure(m, b);
    for (double t = a; t < b - 0.05; t += step) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.03 * kRate); ++i) {
            const double x = static_cast<double>(i) / kRate;
            m[first + i] += amp * static_cast<float>(std::exp(-x * 120.0)) * noise();
        }
    }
}

void chordsPad(Mono& m, double a, double b) {
    ensure(m, b);
    for (auto i = static_cast<std::size_t>(a * kRate); i < static_cast<std::size_t>(b * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        m[i] += 0.07f * static_cast<float>(fadeAt(t, a, b) * (std::sin(2.0 * std::numbers::pi * 220.0 * t) + std::sin(2.0 * std::numbers::pi * 277.2 * t) +
                                                              std::sin(2.0 * std::numbers::pi * 329.6 * t)));
    }
}

void lead(Mono& m, double a, double b) {
    ensure(m, b);
    for (double t = a; t < b - 0.3; t += kBeat) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.25 * kRate); ++i) {
            const double x = static_cast<double>(i) / kRate;
            m[first + i] += 0.15f * static_cast<float>(std::exp(-x * 9.0) * std::sin(2.0 * std::numbers::pi * 880.0 * x));
        }
    }
}

// A sine sweep that rises 300 Hz -> 6 kHz and swells, no onsets: the sound of a riser.
void riser(Mono& m, double a, double b) {
    ensure(m, b);
    double phase = 0.0;
    for (auto i = static_cast<std::size_t>(a * kRate); i < static_cast<std::size_t>(b * kRate); ++i) {
        const double u = (static_cast<double>(i) / kRate - a) / (b - a);
        const double hz = 300.0 * std::pow(20.0, u);
        phase += 2.0 * std::numbers::pi * hz / kRate;
        m[i] += 0.5f * static_cast<float>((0.04 + 0.96 * u * u) * std::sin(phase));
    }
}

StemInput stemOf(const std::string& key, const Mono& m, audio::SourceRole role = audio::SourceRole::Other) {
    StemInput s;
    s.key = key;
    s.label = key;
    s.role = role;
    s.track = std::make_shared<const analysis::StemTrack>(
        analysis::StemTrack::analyze(audio::AudioFile::fromInterleaved(m, 1, kRate), {}));
    return s;
}

struct Built {
    SongInput song;
    Mono mix;
};

struct Options {
    bool dropFollows = true;  // the groove returns at 80 s
    bool stems = true;
    bool grid = true;
    bool fadeOut = false;     // the last 20 s fade to nothing, no break before
    bool silenceInside = false;
};

// 0-8 chords; 8-16 +hats; 16-48 groove (kick, bass, hats, chords); 48-64 break (chords only); 64-80 build (riser,
// hats getting faster, chords); 80-100 drop (the groove, plus the lead).
Built house(const Options& o = {}) {
    Mono kickM, bassM, hatsM, chordsM, leadM, riserM;
    chordsPad(chordsM, 0.0, 100.0);
    hats(hatsM, 8.0, 48.0, kBeat / 2.0);
    kick(kickM, 16.0, 48.0);
    bassLine(bassM, 16.0, 48.0);
    riser(riserM, 64.0, 80.0);
    // Faster and faster: eighths, sixteenths, thirty-seconds.
    hats(hatsM, 64.0, 70.0, kBeat / 2.0);
    hats(hatsM, 70.0, 76.0, kBeat / 4.0);
    hats(hatsM, 76.0, 80.0, kBeat / 8.0);
    if (o.dropFollows) {
        kick(kickM, 80.0, 100.0);
        bassLine(bassM, 80.0, 100.0);
        hats(hatsM, 80.0, 100.0, kBeat / 2.0);
        lead(leadM, 80.0, 100.0);
    } else {
        // The groove under the riser stays out: the song goes on exactly as in the build, with the chords.
        hats(hatsM, 80.0, 100.0, kBeat / 2.0);
    }
    if (o.fadeOut) {
        // No break and no build: a plain groove from 16 s to the end that fades over the last 20 s.
        std::fill(kickM.begin(), kickM.end(), 0.0f);
        std::fill(bassM.begin(), bassM.end(), 0.0f);
        std::fill(hatsM.begin(), hatsM.end(), 0.0f);
        std::fill(riserM.begin(), riserM.end(), 0.0f);
        kick(kickM, 16.0, 100.0);
        bassLine(bassM, 16.0, 100.0);
        hats(hatsM, 8.0, 100.0, kBeat / 2.0);
    }
    Built b;
    Mono* all[] = {&kickM, &bassM, &hatsM, &chordsM, &leadM, &riserM};
    for (Mono* m : all) {
        ensure(*m, 100.0);
    }
    if (o.fadeOut) {
        for (Mono* m : all) {
            for (std::size_t i = static_cast<std::size_t>(80.0 * kRate); i < m->size(); ++i) {
                (*m)[i] *= static_cast<float>(1.0 - (static_cast<double>(i) / kRate - 80.0) / 20.0);
            }
        }
    }
    if (o.silenceInside) {
        for (Mono* m : all) {
            std::fill(m->begin() + static_cast<std::ptrdiff_t>(30.0 * kRate), m->begin() + static_cast<std::ptrdiff_t>(34.0 * kRate), 0.0f);
        }
    }
    b.mix.assign(static_cast<std::size_t>(100.0 * kRate), 0.0f);
    for (Mono* m : all) {
        for (std::size_t i = 0; i < b.mix.size() && i < m->size(); ++i) {
            b.mix[i] += (*m)[i];
        }
    }
    const auto file = audio::AudioFile::fromInterleaved(b.mix, 1, kRate);
    b.song.mix = std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{}));
    b.song.durationSeconds = 100.0;
    if (o.grid) {
        b.song.grid.beats.tempoBpm = 120.0f;
        b.song.grid.beats.confidence = 0.9f;
        for (double t = 0.0; t < 100.0; t += kBeat) {
            b.song.grid.beats.beatTimes.push_back(t);
        }
    }
    if (o.stems) {
        b.song.stems = {stemOf("kick", kickM, audio::SourceRole::Drums), stemOf("bass", bassM, audio::SourceRole::Bass),
                        stemOf("hats", hatsM, audio::SourceRole::Drums), stemOf("chords", chordsM, audio::SourceRole::Synth),
                        stemOf("lead", leadM, audio::SourceRole::Synth), stemOf("riser", riserM, audio::SourceRole::Other)};
    }
    return b;
}

std::vector<const MusicEvent*> ofType(const EventsResult& r, EventType t) {
    std::vector<const MusicEvent*> out;
    for (const auto& e : r.events) {
        if (e.type == t) {
            out.push_back(&e);
        }
    }
    return out;
}

const MusicEvent* stemEvent(const EventsResult& r, EventType t, const std::string& stem) {
    for (const auto& e : r.events) {
        if (e.type == t && std::find(e.stems.begin(), e.stems.end(), stem) != e.stems.end()) {
            return &e;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("events: from the mix alone, the break, the build and the drop are found, in the right places",
          "[music][music-g][events]") {
    Options o;
    o.stems = false;
    const Built song = house(o);
    const auto r = findEvents(song.song);
    REQUIRE(r.barsFromBeatGrid);
    CHECK_THAT(r.barSeconds, WithinAbs(2.0, 1e-9));
    const auto builds = ofType(r, EventType::Build);
    const auto breaks = ofType(r, EventType::Break);
    const auto drops = ofType(r, EventType::Drop);
    REQUIRE(builds.size() == 1);
    REQUIRE(breaks.size() == 1);
    REQUIRE(drops.size() == 1);
    // Within a bar of where they were put.
    // A riser is nearly inaudible at its start, so its start is read to within three bars.
    CHECK_THAT(builds[0]->span.start, WithinAbs(64.0, 3.0 * kBar));
    CHECK_THAT(builds[0]->span.end, WithinAbs(80.0, kBar));
    CHECK_THAT(breaks[0]->span.start, WithinAbs(48.0, kBar));
    CHECK_THAT(breaks[0]->span.end, WithinAbs(64.0, 3.0 * kBar));
    CHECK_THAT(drops[0]->span.start, WithinAbs(80.0, kBar));
    CHECK(drops[0]->span.start == drops[0]->span.end);
    // The mix alone has no entrances and exits to give, and says so.
    CHECK(ofType(r, EventType::Entrance).empty());
    CHECK(ofType(r, EventType::Exit).empty());
    CHECK_FALSE(r.unavailable.empty());
    // Every event says what it was found from and how sure the rule is.
    for (const auto& e : r.events) {
        INFO(eventTypeName(e.type));
        CHECK_FALSE(e.provenance.basis.empty());
        REQUIRE(e.provenance.confidence.has_value());
        CHECK(*e.provenance.confidence > 0.0f);
        CHECK(*e.provenance.confidence <= 1.0f);
    }
    // Events are in time order.
    CHECK(std::is_sorted(r.events.begin(), r.events.end(), [](const MusicEvent& a, const MusicEvent& b) { return a.span.start < b.span.start; }));
}

TEST_CASE("events: with the stems, each part's entrances and exits are named, and the build, break and drop name theirs",
          "[music][music-g][events][stems]") {
    const Built song = house();
    const auto r = findEvents(song.song);
    for (const auto& [stem, t] : std::vector<std::pair<std::string, double>>{{"hats", 8.0}, {"kick", 16.0}, {"bass", 16.0}, {"riser", 64.0}, {"lead", 80.0}}) {
        INFO(stem);
        const auto* e = stemEvent(r, EventType::Entrance, stem);
        REQUIRE(e != nullptr);
        CHECK_THAT(e->span.start, WithinAbs(t, 0.5));
        CHECK(e->span.start == e->span.end);
    }
    for (const auto& [stem, t] : std::vector<std::pair<std::string, double>>{{"kick", 48.0}, {"bass", 48.0}, {"riser", 80.0}}) {
        INFO(stem);
        const auto* e = stemEvent(r, EventType::Exit, stem);
        REQUIRE(e != nullptr);
        CHECK_THAT(e->span.start, WithinAbs(t, 0.5));
    }
    // The chords play from the first second to the last: they neither enter nor leave.
    CHECK(stemEvent(r, EventType::Entrance, "chords") == nullptr);
    CHECK(stemEvent(r, EventType::Exit, "chords") == nullptr);
    // The parts that left in the break, and the swelling part in the build.
    const auto* brk = ofType(r, EventType::Break).empty() ? nullptr : ofType(r, EventType::Break).front();
    REQUIRE(brk != nullptr);
    CHECK(std::find(brk->stems.begin(), brk->stems.end(), "kick") != brk->stems.end());
    CHECK(std::find(brk->stems.begin(), brk->stems.end(), "bass") != brk->stems.end());
    const auto* build = ofType(r, EventType::Build).empty() ? nullptr : ofType(r, EventType::Build).front();
    REQUIRE(build != nullptr);
    CHECK(std::find(build->stems.begin(), build->stems.end(), "riser") != build->stems.end());
    // Stems raise confidence: the same rule with the stems is at least as sure.
    Options o;
    o.stems = false;
    const auto mixOnly = findEvents(house(o).song);
    REQUIRE(ofType(mixOnly, EventType::Build).size() == 1);
    CHECK(*build->provenance.confidence >= *ofType(mixOnly, EventType::Build).front()->provenance.confidence);
}

TEST_CASE("events: a riser that ends in nothing is a build with no drop", "[music][music-g][events][drop]") {
    Options o;
    o.dropFollows = false;
    const auto r = findEvents(house(o).song);
    const auto builds = ofType(r, EventType::Build);
    REQUIRE(builds.size() == 1);
    CHECK_THAT(builds[0]->span.end, WithinAbs(80.0, kBar));
    CHECK(ofType(r, EventType::Drop).empty());
    // Without stems as well.
    o.stems = false;
    const auto mixOnly = findEvents(house(o).song);
    CHECK(ofType(mixOnly, EventType::Build).size() == 1);
    CHECK(ofType(mixOnly, EventType::Drop).empty());
}

TEST_CASE("events: a fade-out is not a break, and an arrival with nothing before it is not a drop",
          "[music][music-g][events][break]") {
    Options o;
    o.fadeOut = true;
    const auto r = findEvents(house(o).song);
    INFO(r.events.size() << " events");
    CHECK(ofType(r, EventType::Break).empty());
    CHECK(ofType(r, EventType::Build).empty());
    // The groove arrives at 16 s after an intro: an intro is not a build or a break, so it is no drop.
    CHECK(ofType(r, EventType::Drop).empty());
}

TEST_CASE("events: one rising reading alone is not a build", "[music][music-g][events][build]") {
    // A steady sine that swells 12 dB over 16 s under an unchanging groove of kicks: the level rises and nothing else does.
    Mono m;
    kick(m, 0.0, 60.0);
    ensure(m, 60.0);
    for (auto i = static_cast<std::size_t>(20.0 * kRate); i < static_cast<std::size_t>(36.0 * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double db = -30.0 + 12.0 * (t - 20.0) / 16.0;
        m[i] += static_cast<float>(std::pow(10.0, db / 20.0) * std::sin(2.0 * std::numbers::pi * 110.0 * t));
    }
    SongInput song;
    song.mix = std::make_shared<const analysis::AnalysisTrack>(
        analysis::AnalysisTrack::analyze(audio::AudioFile::fromInterleaved(m, 1, kRate), analysis::AnalyzerConfig{}));
    song.durationSeconds = 60.0;
    const auto r = findEvents(song);
    CHECK(ofType(r, EventType::Build).empty());
}

TEST_CASE("events: digital silence is one silence, not an exit and an entrance per part", "[music][music-g][events][silence]") {
    Options o;
    o.silenceInside = true;
    const auto r = findEvents(house(o).song);
    const auto silences = ofType(r, EventType::Silence);
    REQUIRE(silences.size() == 1);
    CHECK_THAT(silences[0]->span.start, WithinAbs(30.0, 0.15));
    CHECK_THAT(silences[0]->span.end, WithinAbs(34.0, 0.15));
    CHECK(silences[0]->provenance.kind == ValueKind::Measured);
    for (const std::string& stem : {"kick", "bass", "hats", "chords"}) {
        INFO(stem);
        CHECK(std::find(silences[0]->stems.begin(), silences[0]->stems.end(), stem) != silences[0]->stems.end());
        // The one exit and one entrance each of these has around 30 s are the silence's.
        for (const auto& e : r.events) {
            if ((e.type == EventType::Exit || e.type == EventType::Entrance) && std::find(e.stems.begin(), e.stems.end(), stem) != e.stems.end()) {
                CHECK(std::abs(e.span.start - 30.0) > 1.0);
                CHECK(std::abs(e.span.start - 34.0) > 1.0);
            }
        }
    }
    // The ends of the song are not silences inside it.
    Options plain;
    CHECK(ofType(findEvents(house(plain).song), EventType::Silence).empty());
}

TEST_CASE("events: with no beat grid a bar is two seconds and the answers are the same", "[music][music-g][events]") {
    Options o;
    o.grid = false;
    o.stems = false;
    const auto r = findEvents(house(o).song);
    CHECK_FALSE(r.barsFromBeatGrid);
    CHECK_THAT(r.barSeconds, WithinAbs(2.0, 1e-9));
    REQUIRE(ofType(r, EventType::Build).size() == 1);
    REQUIRE(ofType(r, EventType::Break).size() == 1);
    REQUIRE(ofType(r, EventType::Drop).size() == 1);
    CHECK_THAT(ofType(r, EventType::Drop).front()->span.start, WithinAbs(80.0, kBar));
    // A grid the tracker is not sure of is not used either.
    Options weak;
    weak.stems = false;
    Built b = house(weak);
    b.song.grid.beats.confidence = 0.17f;
    const auto r2 = findEvents(b.song);
    CHECK_FALSE(r2.barsFromBeatGrid);
}

TEST_CASE("events: nothing to analyse gives nothing, and says why", "[music][music-g][events]") {
    SongInput empty;
    const auto r = findEvents(empty);
    CHECK(r.events.empty());
    CHECK_FALSE(r.unavailable.empty());
}

// ---- the lab's generated songs -------------------------------------------------------------------------------------

namespace {

SongInput labSong(const fs::path& dir, bool withStems) {
    std::ifstream in(dir / "truth.json");
    const auto truth = nlohmann::json::parse(in);
    auto file = audio::AudioFile::load(dir / truth["audio"]["mix"].get<std::string>());
    REQUIRE(file.has_value());
    SongInput song;
    song.durationSeconds = file->durationSeconds();
    song.mix = std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(*file, analysis::AnalyzerConfig{}));
    song.grid.beats = song.mix->beats();
    if (withStems) {
        for (const auto& [key, info] : truth["audio"]["stems"].items()) {
            audio::StemFileFacts facts;
            auto stem = analysis::StemTrack::analyzeFile(dir / info["file"].get<std::string>(), analysis::StemAnalysisConfig{}, facts);
            REQUIRE(stem.has_value());
            StemInput s;
            s.key = key;
            s.label = info.value("label", key);
            s.role = audio::sourceRoleFromName(info.value("role", "other")).value_or(audio::SourceRole::Other);
            s.track = std::make_shared<const analysis::StemTrack>(std::move(*stem));
            song.stems.push_back(std::move(s));
        }
    }
    return song;
}

} // namespace

TEST_CASE("lab: g1's break, build and drop; g8's riser with no drop; g2's two silences", "[music][music-g][events][lab]") {
    const char* root = std::getenv("AVGEN_MUSIC_LAB_SONGS");
    if (root == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set: the Music Lab's generated songs are not on this machine");
    }
    SECTION("g1-house, 124 BPM: bar 1.94 s") {
        const auto r = findEvents(labSong(fs::path(root) / "g1-house", true));
        const double bar = 60.0 / 124.0 * 4.0;
        const auto brk = ofType(r, EventType::Break);
        const auto build = ofType(r, EventType::Build);
        const auto drop = ofType(r, EventType::Drop);
        REQUIRE(brk.size() == 1);
        REQUIRE(build.size() == 1);
        REQUIRE(drop.size() == 1);
        CHECK_THAT(brk[0]->span.start, WithinAbs(46.45, bar));
        CHECK_THAT(build[0]->span.start, WithinAbs(61.94, bar));
        CHECK_THAT(build[0]->span.end, WithinAbs(77.42, bar));
        CHECK_THAT(drop[0]->span.start, WithinAbs(77.42, bar));
    }
    SECTION("g3-seven-eight: a break whose music comes back as it was is not a drop") {
        const auto r = findEvents(labSong(fs::path(root) / "g3-seven-eight", true));
        CHECK(ofType(r, EventType::Drop).empty());
        const auto brk = ofType(r, EventType::Break);
        REQUIRE(brk.size() == 1);
        CHECK_THAT(brk[0]->span.start, WithinAbs(40.0, 2.3));
        CHECK_THAT(brk[0]->span.end, WithinAbs(56.0, 2.3));
    }
    SECTION("g8-traps: the riser is a build and nothing is dropped after it") {
        const auto r = findEvents(labSong(fs::path(root) / "g8-traps", true));
        CHECK(ofType(r, EventType::Drop).empty());
        // The riser hides in a loud mix whose level does not move; it is found from the swelling part, inside a rise
        // that is too long to be one build.
        const auto builds = ofType(r, EventType::Build);
        const bool found = std::any_of(builds.begin(), builds.end(), [](const MusicEvent* b) {
            return std::abs(b->span.start - 66.7) <= 3.4 && std::abs(b->span.end - 80.0) <= 3.4;
        });
        CHECK(found);
    }
    SECTION("g2-ambient: two silences, no beat to count bars by") {
        const auto r = findEvents(labSong(fs::path(root) / "g2-ambient", true));
        const auto silences = ofType(r, EventType::Silence);
        REQUIRE(silences.size() == 2);
        CHECK_THAT(silences[0]->span.start, WithinAbs(56.0, 0.3));
        CHECK_THAT(silences[0]->span.end, WithinAbs(60.5, 0.3));
        CHECK_THAT(silences[1]->span.start, WithinAbs(66.0, 0.3));
        CHECK_THAT(silences[1]->span.end, WithinAbs(69.5, 0.3));
        CHECK(ofType(r, EventType::Drop).empty());
        CHECK(ofType(r, EventType::Break).empty());
    }
}

TEST_CASE("events: findSilences is the same silences findEvents folds the stems into, from the mix alone",
          "[music][music-g][events][silence]") {
    Options o;
    o.silenceInside = true;
    const auto song = house(o).song;
    const auto found = findEvents(song);
    const auto all = ofType(found, EventType::Silence);
    const auto only = findSilences(song);
    REQUIRE(only.size() == all.size());
    REQUIRE(only.size() == 1);
    CHECK(only[0].span == all[0]->span);
    CHECK(only[0].provenance.basis == all[0]->provenance.basis);
    CHECK(only[0].stems.empty()); // the stems at its edges are folded in by findEvents, not here
    SongInput noMix = song;
    noMix.mix.reset();
    CHECK(findSilences(noMix).empty());
}
