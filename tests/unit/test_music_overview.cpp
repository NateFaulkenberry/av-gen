// ADR-3200 package D: the song overview.
//
// What these tests hold to: a stem's spans move with its offset; hysteresis keeps a wobbling stem in one span; brightness
// comes out in Hz (not the analyzer's 0..1) and follows the loud part; rates are over the active spans only; a number
// that cannot be given is absent with a reason, never 0. Every case generates audio and runs the real analyzers.
// A case that checks the numbers against `profileSpan` compares to the float, so a re-derivation cannot drift.

#include "analysis/analysis_track.hpp"
#include "analysis/span_profile.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "music/overview.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::music;

namespace {

constexpr std::uint32_t kRate = 48000;
using Mono = std::vector<float>;

void ensure(Mono& m, double seconds) {
    const auto n = static_cast<std::size_t>(seconds * kRate);
    if (m.size() < n) {
        m.resize(n, 0.0f);
    }
}

// A steady tone with 5 ms fades, added into `m`.
void tone(Mono& m, double start, double dur, double hz, float amp) {
    ensure(m, start + dur);
    const auto first = static_cast<std::size_t>(start * kRate);
    const auto count = static_cast<std::size_t>(dur * kRate);
    const double fade = 0.005 * kRate;
    for (std::size_t i = 0; i < count; ++i) {
        const double edge = std::min({1.0, static_cast<double>(i) / fade, static_cast<double>(count - i) / fade});
        m[first + i] += amp * static_cast<float>(edge * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / kRate));
    }
}

// A tone whose level wobbles by +-`depth` (linear) at `wobbleHz`.
void wobble(Mono& m, double start, double dur, double hz, float amp, float depth, double wobbleHz) {
    ensure(m, start + dur);
    const auto first = static_cast<std::size_t>(start * kRate);
    const auto count = static_cast<std::size_t>(dur * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double g = 1.0 + static_cast<double>(depth) * std::sin(2.0 * std::numbers::pi * wobbleHz * t);
        m[first + i] += amp * static_cast<float>(g * std::sin(2.0 * std::numbers::pi * hz * t));
    }
}

// A 60 ms decaying burst: one onset.
void click(Mono& m, double t, double hz, float amp) {
    ensure(m, t + 0.07);
    const auto first = static_cast<std::size_t>(t * kRate);
    const auto count = static_cast<std::size_t>(0.06 * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        m[first + i] += amp * static_cast<float>(std::exp(-x * 90.0) * std::sin(2.0 * std::numbers::pi * hz * x));
    }
}

StemInput makeStem(const std::string& key, Mono mono, double offset = 0.0, double seconds = 0.0) {
    ensure(mono, seconds);
    StemInput s;
    s.key = key;
    s.label = key;
    s.offsetSeconds = offset;
    const auto file = audio::AudioFile::fromInterleaved(std::move(mono), 1, kRate);
    s.track = std::make_shared<const analysis::StemTrack>(analysis::StemTrack::analyze(file, {}));
    return s;
}

analysis::TrackedGrid gridAt(double bpm, double seconds, float confidence = 0.8f) {
    analysis::TrackedGrid g;
    g.beats.tempoBpm = static_cast<float>(bpm);
    g.beats.confidence = confidence;
    for (double t = 0.0; t < seconds; t += 60.0 / bpm) {
        g.beats.beatTimes.push_back(t);
    }
    return g;
}

bool hasUnavailable(const std::vector<Unavailable>& list, const std::string& what) {
    return std::any_of(list.begin(), list.end(), [&](const Unavailable& u) {
        return u.what.find(what) != std::string::npos && !u.reason.empty();
    });
}

const StemSummary* stemOf(const SongOverview& o, const std::string& key) {
    for (const auto& s : o.stems) {
        if (s.key == key) {
            return &s;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("activity spans: a short rest joins, a long one splits, a blip is dropped, and the offset moves them",
          "[music][music-d][overview][activity]") {
    Mono m;
    tone(m, 0.5, 2.5, 440.0, 0.3f);  // 0.5 .. 3.0
    tone(m, 3.5, 1.5, 440.0, 0.3f);  // a 0.5 s rest: one phrase with the above, 0.5 .. 5.0
    tone(m, 7.0, 1.0, 440.0, 0.3f);  // after a 2 s rest: its own span
    tone(m, 10.0, 0.1, 440.0, 0.3f); // a 0.1 s burst: under the 0.25 s minimum
    const auto stem = makeStem("lead", m, 0.0, 12.0);

    const auto spans = activitySpans(stem);
    REQUIRE(spans.size() == 2);
    CHECK_THAT(spans[0].start, Catch::Matchers::WithinAbs(0.5, 0.1));
    CHECK_THAT(spans[0].end, Catch::Matchers::WithinAbs(5.0, 0.1));
    CHECK_THAT(spans[1].start, Catch::Matchers::WithinAbs(7.0, 0.1));
    CHECK_THAT(spans[1].end, Catch::Matchers::WithinAbs(8.0, 0.1));
    for (const auto& s : spans) {
        CHECK(s.end > s.start); // half-open and non-empty
    }
    CHECK(spans[0].end < spans[1].start); // ordered, not overlapping

    // The same audio at a 10 s offset: every edge moves by exactly 10 s (project time = stem time + offset).
    auto moved = stem;
    moved.offsetSeconds = 10.0;
    const auto later = activitySpans(moved);
    REQUIRE(later.size() == spans.size());
    for (std::size_t i = 0; i < spans.size(); ++i) {
        CHECK_THAT(later[i].start, Catch::Matchers::WithinAbs(spans[i].start + 10.0, 1e-9));
        CHECK_THAT(later[i].end, Catch::Matchers::WithinAbs(spans[i].end + 10.0, 1e-9));
    }
}

TEST_CASE("activity spans: the config's rules decide the join and the minimum", "[music][music-d][overview][activity]") {
    Mono m;
    tone(m, 0.5, 1.0, 440.0, 0.3f);
    tone(m, 2.0, 1.0, 440.0, 0.3f); // a 0.5 s rest
    const auto stem = makeStem("lead", m, 0.0, 4.0);
    CHECK(activitySpans(stem).size() == 1);
    ActivityConfig strict;
    strict.joinGapSeconds = 0.2;
    CHECK(activitySpans(stem, strict).size() == 2);
    ActivityConfig longMin;
    longMin.joinGapSeconds = 0.2;
    longMin.minSpanSeconds = 1.5;
    CHECK(activitySpans(stem, longMin).empty());
}

TEST_CASE("activity spans: hysteresis keeps a stem at the threshold in one span", "[music][music-d][overview][activity]") {
    // A loud second sets the peak; then a tone sits 40 dB under it and wobbles +-1.6 dB, so it crosses the threshold
    // again and again. Joining and the minimum are switched off so only hysteresis can hold the span together.
    Mono m;
    tone(m, 0.2, 1.0, 440.0, 0.8f);
    wobble(m, 1.2, 4.0, 440.0, 0.008f, 0.2f, 3.0);
    const auto stem = makeStem("pad", m, 0.0, 6.0);
    ActivityConfig raw;
    raw.joinGapSeconds = 0.0;
    raw.minSpanSeconds = 0.0;
    raw.hysteresisDb = 6.0f;
    CHECK(activitySpans(stem, raw).size() == 1);
    raw.hysteresisDb = 0.0f;
    CHECK(activitySpans(stem, raw).size() > 1);
}

TEST_CASE("activity spans: nothing is invented for a silent stem or one that could not be analysed",
          "[music][music-d][overview][activity]") {
    CHECK(activitySpans(makeStem("quiet", Mono{}, 0.0, 3.0)).empty());
    StemInput none;
    none.key = "gone";
    CHECK(activitySpans(none).empty());
}

TEST_CASE("overview: a stem's brightness is in Hz, and follows the loud part", "[music][music-d][overview][stems]") {
    Mono low, high, mixed;
    tone(low, 0.0, 4.0, 440.0, 0.3f);
    tone(high, 0.0, 4.0, 3000.0, 0.3f);
    // 4 s of a loud 440 Hz, then 4 s of a quiet 6 kHz (-28 dB): both are active. An unweighted mean of the frames'
    // centroids would be ~3 kHz; weighted by level it stays near the loud tone.
    tone(mixed, 0.0, 4.0, 440.0, 0.5f);
    tone(mixed, 4.0, 4.0, 6000.0, 0.02f);

    SongInput song;
    song.durationSeconds = 8.0;
    song.stems = {makeStem("low", low, 0.0, 8.0), makeStem("high", high, 0.0, 8.0), makeStem("mixed", mixed, 0.0, 8.0)};
    const auto o = songOverview(song);
    const auto* lo = stemOf(o, "low");
    const auto* hi = stemOf(o, "high");
    const auto* mx = stemOf(o, "mixed");
    REQUIRE((lo && hi && mx));
    REQUIRE(lo->brightnessHz.has_value());
    REQUIRE(hi->brightnessHz.has_value());
    REQUIRE(mx->brightnessHz.has_value());
    CHECK_THAT(*lo->brightnessHz, Catch::Matchers::WithinRel(440.0, 0.15));
    CHECK_THAT(*hi->brightnessHz, Catch::Matchers::WithinRel(3000.0, 0.15));
    CHECK(*mx->brightnessHz > 440.0f);
    CHECK(*mx->brightnessHz < 1200.0f);
}

TEST_CASE("overview: onset rate and levels are over the active spans only", "[music][music-d][overview][stems]") {
    Mono m;
    for (int i = 0; i < 8; ++i) {
        click(m, 1.0 + 0.25 * i, 2000.0, 0.5f); // 4 per second for 2 s, then 8 s of nothing
    }
    Mono steady;
    tone(steady, 1.0, 3.0, 440.0, 0.1f); // rms 0.0707 = -23 dB

    SongInput song;
    song.durationSeconds = 12.0;
    song.stems = {makeStem("hits", m, 0.0, 12.0), makeStem("steady", steady, 0.0, 12.0)};
    const auto o = songOverview(song);
    const auto* hits = stemOf(o, "hits");
    REQUIRE(hits != nullptr);
    REQUIRE(hits->onsetsPerSecond.has_value());
    CHECK(*hits->onsetsPerSecond > 2.5f); // over the whole 12 s it would be 0.67
    CHECK(*hits->onsetsPerSecond < 5.5f);
    CHECK(hits->activeShare < 0.3f);
    CHECK(hits->activeShare > 0.1f);

    const auto* st = stemOf(o, "steady");
    REQUIRE(st != nullptr);
    REQUIRE(st->meanRmsDb.has_value());
    REQUIRE(st->peakRmsDb.has_value());
    CHECK_THAT(*st->meanRmsDb, Catch::Matchers::WithinAbs(-23.0, 1.0));
    CHECK(*st->peakRmsDb >= *st->meanRmsDb);
    CHECK_THAT(*st->peakRmsDb, Catch::Matchers::WithinAbs(-23.0, 1.0));
    REQUIRE(st->firstEntry.has_value());
    REQUIRE(st->lastExit.has_value());
    CHECK_THAT(*st->firstEntry, Catch::Matchers::WithinAbs(1.0, 0.1));
    CHECK_THAT(*st->lastExit, Catch::Matchers::WithinAbs(4.0, 0.1));
}

TEST_CASE("overview: a stem of short, separate hits is not called silent", "[music][music-d][overview][stems]") {
    Mono hits;
    for (double t = 1.0; t < 15.0; t += 2.0) {
        click(hits, t, 1000.0, 0.5f);
    }
    SongInput song;
    song.durationSeconds = 16.0;
    song.stems = {makeStem("snare", hits, 0.0, 16.0)};
    const auto o = songOverview(song);
    REQUIRE(o.stems.size() == 1);
    INFO(o.stems[0].note);
    CHECK(o.stems[0].note.find("short, separate hits (7)") != std::string::npos);
    CHECK(o.stems[0].note.find("silent") == std::string::npos);
}

TEST_CASE("overview: a stem with nothing to measure says why and carries no numbers", "[music][music-d][overview][stems]") {
    SongInput song;
    song.durationSeconds = 5.0;
    song.stems = {makeStem("silent", Mono{}, 0.0, 5.0)};
    StemInput gone;
    gone.key = "gone";
    song.stems.push_back(gone);
    const auto o = songOverview(song);
    REQUIRE(o.stems.size() == 2);
    for (const auto& s : o.stems) {
        INFO(s.key);
        CHECK(s.active.empty());
        CHECK(s.activeShare == 0.0f);
        CHECK_FALSE(s.firstEntry.has_value());
        CHECK_FALSE(s.lastExit.has_value());
        CHECK_FALSE(s.onsetsPerSecond.has_value());
        CHECK_FALSE(s.brightnessHz.has_value());
        CHECK_FALSE(s.meanRmsDb.has_value());
        CHECK_FALSE(s.peakRmsDb.has_value());
        CHECK_FALSE(s.note.empty());
    }
}

TEST_CASE("overview: tempo is absent with a reason without a grid, with half and double inside 40-240 BPM",
          "[music][music-d][overview][tempo]") {
    SongInput none;
    none.durationSeconds = 30.0;
    const auto a = songOverview(none);
    CHECK_FALSE(a.tempoBpm.has_value());
    CHECK(hasUnavailable(a.unavailable, "tempo"));

    SongInput song;
    song.durationSeconds = 30.0;
    song.grid = gridAt(120.0, 30.0);
    const auto b = songOverview(song);
    REQUIRE(b.tempoBpm.has_value());
    CHECK_THAT(*b.tempoBpm, Catch::Matchers::WithinAbs(120.0, 1e-3));
    CHECK_FALSE(hasUnavailable(b.unavailable, "tempo"));
    REQUIRE(b.tempo.confidence.has_value());
    CHECK_THAT(*b.tempo.confidence, Catch::Matchers::WithinAbs(0.8, 1e-6));
    REQUIRE(b.tempo.alternatives.size() == 2);
    CHECK(std::count(b.tempo.alternatives.begin(), b.tempo.alternatives.end(), 60.0) == 1);
    CHECK(std::count(b.tempo.alternatives.begin(), b.tempo.alternatives.end(), 240.0) == 1);

    song.grid = gridAt(200.0, 30.0); // double (400) is out of range
    const auto c = songOverview(song);
    REQUIRE(c.tempo.alternatives.size() == 1);
    CHECK_THAT(c.tempo.alternatives[0], Catch::Matchers::WithinAbs(100.0, 1e-3));

    song.grid = gridAt(50.0, 30.0); // half (25) is out of range
    const auto d = songOverview(song);
    REQUIRE(d.tempo.alternatives.size() == 1);
    CHECK_THAT(d.tempo.alternatives[0], Catch::Matchers::WithinAbs(100.0, 1e-3));
}

TEST_CASE("overview: the meter is Default unless a person stated the beats per bar", "[music][music-d][overview][tempo]") {
    SongInput song;
    song.durationSeconds = 10.0;
    song.grid = gridAt(120.0, 10.0);
    const auto d = songOverview(song);
    CHECK(d.beatsPerBar == 4);
    CHECK(d.meter.kind == ValueKind::Default);

    song.meter.beatsPerBar = 3;
    song.beatsPerBarStated = true;
    const auto s = songOverview(song);
    CHECK(s.beatsPerBar == 3);
    CHECK(s.meter.kind == ValueKind::Stated);
}

namespace {

// 36 s: dark and quiet, bright and loud, dark and quiet again, at 12 s each.
analysis::AnalysisTrack makeMix() {
    Mono m;
    for (int part = 0; part < 3; ++part) {
        const bool bright = part == 1;
        const double t0 = 12.0 * part;
        tone(m, t0, 12.0, bright ? 294.0 : 220.0, bright ? 0.3f : 0.15f);
        tone(m, t0, 12.0, bright ? 1760.0 : 330.0, bright ? 0.25f : 0.05f);
        for (int b = 0; b < 24; ++b) {
            click(m, t0 + 0.5 * b, 2000.0, bright ? 0.5f : 0.2f);
        }
    }
    const auto file = audio::AudioFile::fromInterleaved(std::move(m), 1, kRate);
    return analysis::AnalysisTrack::analyze(file, {});
}

SectionInput section(const char* id, double a, double b, int group = -1, int occurrence = 0) {
    SectionInput s;
    s.id = id;
    s.label = id;
    s.start = a;
    s.end = b;
    s.group = group;
    s.occurrence = occurrence;
    return s;
}

} // namespace

TEST_CASE("overview: sections carry profileSpan's numbers, bars from the grid and meter, and which stems play",
          "[music][music-d][overview][sections]") {
    SongInput song;
    song.mix = std::make_shared<const analysis::AnalysisTrack>(makeMix());
    song.durationSeconds = 36.0;
    song.grid = gridAt(120.0, 36.0);
    song.sections = {section("s1", 0.0, 12.0, 0), section("s2", 12.0, 24.0, 1), section("s3", 24.0, 36.0, 0, 1)};

    Mono always, mid, late, brief;
    tone(always, 0.0, 36.0, 110.0, 0.3f);
    tone(mid, 12.0, 12.0, 880.0, 0.3f);   // exactly section 2
    tone(late, 5.0, 7.0, 880.0, 0.3f);    // 58% of section 1
    tone(brief, 9.0, 3.0, 880.0, 0.3f);   // 25% of section 1
    song.stems = {makeStem("always", always, 0.0, 36.0), makeStem("mid", mid, 0.0, 36.0),
                  makeStem("late", late, 0.0, 36.0), makeStem("brief", brief, 0.0, 36.0)};

    const auto o = songOverview(song);
    REQUIRE(o.sections.size() == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& sec = song.sections[i];
        const auto p = analysis::profileSpan(*song.mix, sec.start, sec.end);
        INFO("section " << sec.id);
        CHECK(o.sections[i].section.id == sec.id);
        CHECK(o.sections[i].energy == p.energy);
        CHECK(o.sections[i].onsetsPerSecond == p.onsetRate);
        CHECK(o.sections[i].brightnessHz == p.brightnessHz);
        REQUIRE(o.sections[i].bars.has_value());
        CHECK_THAT(*o.sections[i].bars, Catch::Matchers::WithinAbs(6.0, 0.01)); // 24 beats of 4
    }
    CHECK(o.sections[1].brightnessHz > o.sections[0].brightnessHz); // the bright part is brighter

    // Three beats to the bar, stated: 24 beats are 8 bars.
    song.meter.beatsPerBar = 3;
    song.beatsPerBarStated = true;
    CHECK_THAT(*songOverview(song).sections[0].bars, Catch::Matchers::WithinAbs(8.0, 0.01));
    song.meter.beatsPerBar = 4;
    song.beatsPerBarStated = false;

    auto names = [&](const std::vector<std::string>& v) { return v; };
    CHECK(names(o.sections[0].activeStems) == std::vector<std::string>{"always", "late"}); // 58%, not 25%
    CHECK(names(o.sections[1].activeStems) == std::vector<std::string>{"always", "mid"});
    CHECK(names(o.sections[2].activeStems) == std::vector<std::string>{"always"});
    CHECK(names(o.sections[1].entering) == std::vector<std::string>{"mid"});
    CHECK(names(o.sections[2].leaving) == std::vector<std::string>{"mid"});
    CHECK(o.sections[2].entering.empty());

    // No grid: the bars are absent, and the answer says so.
    song.grid = {};
    const auto bare = songOverview(song);
    CHECK_FALSE(bare.sections[0].bars.has_value());
    CHECK(hasUnavailable(bare.unavailable, "bars"));
}

TEST_CASE("overview: sections with no mix analysis say so instead of reading 0", "[music][music-d][overview][sections]") {
    SongInput song;
    song.durationSeconds = 20.0;
    song.sections = {section("s1", 0.0, 10.0)};
    const auto o = songOverview(song);
    REQUIRE(o.sections.size() == 1);
    CHECK(hasUnavailable(o.unavailable, "s1"));
}

TEST_CASE("overview: the same input gives the same answer", "[music][music-d][overview][determinism]") {
    SongInput song;
    song.durationSeconds = 12.0;
    song.grid = gridAt(100.0, 12.0);
    Mono m;
    tone(m, 1.0, 5.0, 330.0, 0.3f);
    song.stems = {makeStem("a", m, 0.5, 12.0)};
    const auto x = songOverview(song);
    const auto y = songOverview(song);
    REQUIRE(x.stems.size() == 1);
    CHECK(x.stems[0].active == y.stems[0].active);
    CHECK(x.stems[0].brightnessHz == y.stems[0].brightnessHz);
    CHECK(x.stems[0].meanRmsDb == y.stems[0].meanRmsDb);
    CHECK(x.tempoBpm == y.tempoBpm);
}
