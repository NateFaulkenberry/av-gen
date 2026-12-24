// ADR-3200 package D: feature timelines.
//
// What these tests hold to: a window's dB is the average POWER converted, not the mean of dB; silence is absent, not a
// floor value; joining windows keeps the whole span covered and `max` keeps the peak; a window shorter than a hop reads
// the nearest frame; a stem's offset moves its series; every refusal names what does exist. Every case generates audio
// and runs the real analyzers.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "music/timeline.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <set>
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

void click(Mono& m, double t, double hz, float amp) {
    ensure(m, t + 0.07);
    const auto first = static_cast<std::size_t>(t * kRate);
    const auto count = static_cast<std::size_t>(0.06 * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        m[first + i] += amp * static_cast<float>(std::exp(-x * 90.0) * std::sin(2.0 * std::numbers::pi * hz * x));
    }
}

StemInput makeStem(const std::string& key, Mono mono, double offset = 0.0, double seconds = 0.0,
                   std::uint32_t channels = 1) {
    if (channels == 1) {
        ensure(mono, seconds);
    }
    StemInput s;
    s.key = key;
    s.label = key;
    s.offsetSeconds = offset;
    const auto file = audio::AudioFile::fromInterleaved(std::move(mono), channels, kRate);
    s.track = std::make_shared<const analysis::StemTrack>(analysis::StemTrack::analyze(file, {}));
    return s;
}

std::shared_ptr<const analysis::AnalysisTrack> makeMix(Mono mono) {
    const auto file = audio::AudioFile::fromInterleaved(std::move(mono), 1, kRate);
    return std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(file, {}));
}

const TimelineSeries* seriesOf(const Timeline& t, const std::string& source, const std::string& feature) {
    for (const auto& s : t.series) {
        if (s.source == source && s.feature == feature) {
            return &s;
        }
    }
    return nullptr;
}

TimelineRequest request(std::vector<std::string> sources, std::vector<std::string> features, double a, double b,
                        double step = 1.0) {
    TimelineRequest r;
    r.sources = std::move(sources);
    r.features = std::move(features);
    r.start = a;
    r.end = b;
    r.stepSeconds = step;
    return r;
}

bool hasUnavailable(const std::vector<Unavailable>& list, const std::string& what) {
    return std::any_of(list.begin(), list.end(), [&](const Unavailable& u) {
        return u.what.find(what) != std::string::npos && !u.reason.empty();
    });
}

// rms of an amplitude-0.1 sine, in dB: 20 log10(0.1 / sqrt 2).
constexpr float kTenthDb = -23.0103f;

} // namespace

TEST_CASE("timeline features: one table, with a unit and a sentence each", "[music][music-d][timeline][table]") {
    const auto features = timelineFeatures();
    REQUIRE(features.size() >= 13);
    std::set<std::string_view> names;
    for (const auto& f : features) {
        INFO(f.name);
        CHECK(names.insert(f.name).second); // no duplicate
        CHECK_FALSE(f.unit.empty());
        CHECK(f.meaning.size() > 10);
        CHECK(f.meaning.back() == '.');
        CHECK((f.mix || f.stem));
    }
    for (const char* wanted : {"rms", "peak", "level", "energy", "onsetRate", "brightness", "bass", "lowMid", "mid",
                               "highMid", "treble", "width", "activity"}) {
        INFO(wanted);
        CHECK(names.count(wanted) == 1);
    }
    auto find = [&](std::string_view n) -> const FeatureInfo* {
        for (const auto& f : features) {
            if (f.name == n) {
                return &f;
            }
        }
        return nullptr;
    };
    CHECK(find("level")->stem);
    CHECK_FALSE(find("level")->mix);
    CHECK(find("energy")->mix);
    CHECK_FALSE(find("energy")->stem);
    CHECK(find("activity")->stem);
    CHECK_FALSE(find("activity")->mix);
    // The mix's bands are long-term dB; the stems' are auto-gained. They are not the same quantity, so not one name.
    CHECK(find("bass")->mix);
    CHECK_FALSE(find("bass")->stem);
    CHECK(find("bass")->unit == "dB");
    std::size_t stemBands = 0;
    for (const auto& f : features) {
        if (f.stem && !f.mix && f.name.find("bass") != std::string_view::npos) {
            ++stemBands;
            CHECK(f.unit != "dB");
            CHECK(f.meaning.find("loudest") != std::string_view::npos); // says what auto-gained means
        }
    }
    CHECK(stemBands == 1);
}

TEST_CASE("timeline: rms and peak are in dB, and a window's dB is the average power converted",
          "[music][music-d][timeline][db]") {
    Mono m;
    tone(m, 0.0, 4.0, 440.0, 0.1f);  // 0 .. 4 s steady
    tone(m, 4.0, 1.0, 440.0, 0.1f);  // 4 .. 5 s on, 5 .. 8 s silent
    SongInput song;
    song.durationSeconds = 8.0;
    song.stems = {makeStem("a", m, 0.0, 8.0)};

    const auto t = songTimeline(song, request({"stem.a"}, {"rms", "peak"}, 0.0, 8.0, 1.0));
    REQUIRE(t.has_value());
    const auto* rms = seriesOf(*t, "stem.a", "rms");
    const auto* peak = seriesOf(*t, "stem.a", "peak");
    REQUIRE((rms && peak));
    REQUIRE(rms->mean.size() == 8);
    CHECK(rms->unit == "dB");
    REQUIRE(rms->mean[2].has_value());
    CHECK_THAT(*rms->mean[2], Catch::Matchers::WithinAbs(static_cast<double>(kTenthDb), 0.3));
    REQUIRE(peak->mean[2].has_value());
    CHECK(*peak->mean[2] > *rms->mean[2]); // a sine's peak is above its rms
    CHECK_THAT(*peak->mean[2], Catch::Matchers::WithinAbs(-20.0, 0.5));
    // Silence is absent, not a floor.
    CHECK_FALSE(rms->mean[7].has_value());
    CHECK_FALSE(rms->max[7].has_value());
    CHECK_FALSE(peak->mean[7].has_value());

    // One 2 s window over 1 s of tone and 1 s of silence: half the power is 3.01 dB down. A mean of dB would give
    // something else (the silent frames are absent or far lower), so only the power average can pass.
    const auto w = songTimeline(song, request({"stem.a"}, {"rms"}, 4.0, 6.0, 2.0));
    REQUIRE(w.has_value());
    const auto* one = seriesOf(*w, "stem.a", "rms");
    REQUIRE((one && one->mean.size() == 1 && one->mean[0].has_value()));
    CHECK_THAT(*one->mean[0], Catch::Matchers::WithinAbs(static_cast<double>(kTenthDb) - 3.0103, 0.6));
}

TEST_CASE("timeline: joining windows covers the span and keeps the peak", "[music][music-d][timeline][joined]") {
    Mono m;
    tone(m, 0.0, 20.0, 440.0, 0.01f);
    click(m, 7.2, 1000.0, 0.8f); // one loud event inside what will be a joined window
    SongInput song;
    song.durationSeconds = 20.0;
    song.stems = {makeStem("a", m, 0.0, 20.0)};

    auto r = request({"stem.a"}, {"rms", "peak"}, 0.0, 20.0, 1.0);
    r.maxPoints = 20; // 20 windows x 2 series = 40 points: joined by 2
    const auto two = songTimeline(song, r);
    REQUIRE(two.has_value());
    CHECK(two->joined == 2);
    CHECK(two->windows.size() == 10);

    r.maxPoints = 9; // 2 series -> at most 4 windows: the smallest whole number that fits is 5
    const auto t = songTimeline(song, r);
    REQUIRE(t.has_value());
    CHECK(t->joined == 5);
    REQUIRE(t->windows.size() == 4);
    CHECK(t->windows.front().start == 0.0);
    CHECK(t->windows.back().end == 20.0);
    for (std::size_t i = 1; i < t->windows.size(); ++i) {
        CHECK(t->windows[i].start == t->windows[i - 1].end); // contiguous, half-open
    }
    for (const auto& s : t->series) {
        CHECK(s.mean.size() == t->windows.size());
        CHECK(s.max.size() == t->windows.size());
    }
    CHECK(t->windows.size() * t->series.size() <= r.maxPoints);

    // The click is in [5, 10): its peak shows in that window's max though its mean is dominated by the quiet tone.
    const auto* peak = seriesOf(*t, "stem.a", "peak");
    REQUIRE(peak != nullptr);
    REQUIRE((peak->max[1].has_value() && peak->mean[1].has_value()));
    CHECK(*peak->max[1] > -3.0f);
    CHECK(*peak->mean[1] < *peak->max[1] - 15.0f);
    REQUIRE(peak->max[0].has_value());
    CHECK(*peak->max[0] < -30.0f);

    // Nothing joined when it fits.
    r.maxPoints = 400;
    const auto fits = songTimeline(song, r);
    REQUIRE(fits.has_value());
    CHECK(fits->joined == 1);
    CHECK(fits->windows.size() == 20);
}

TEST_CASE("timeline: a window shorter than a hop reads the nearest frame instead of coming back empty",
          "[music][music-d][timeline][short]") {
    Mono m;
    tone(m, 0.0, 4.0, 440.0, 0.1f);
    SongInput song;
    song.durationSeconds = 4.0;
    song.stems = {makeStem("a", m, 0.0, 4.0)};
    auto r = request({"stem.a"}, {"rms"}, 1.0, 1.2, 0.001); // 200 windows of 1 ms; a hop is 10.7 ms
    r.maxPoints = 1000;
    const auto t = songTimeline(song, r);
    REQUIRE(t.has_value());
    const auto* rms = seriesOf(*t, "stem.a", "rms");
    REQUIRE(rms != nullptr);
    REQUIRE(rms->mean.size() == 200);
    for (std::size_t i = 0; i < rms->mean.size(); ++i) {
        INFO("window " << i);
        REQUIRE(rms->mean[i].has_value());
        CHECK_THAT(*rms->mean[i], Catch::Matchers::WithinAbs(static_cast<double>(kTenthDb), 0.5));
    }
}

TEST_CASE("timeline: a stem's offset moves its series, and windows outside it are absent",
          "[music][music-d][timeline][offset]") {
    Mono m;
    tone(m, 0.0, 3.0, 440.0, 0.1f); // stem time 0 .. 3 -> project 5 .. 8
    SongInput song;
    song.durationSeconds = 10.0;
    song.stems = {makeStem("late", m, 5.0, 3.0)};
    const auto t = songTimeline(song, request({"stem.late"}, {"rms"}, 0.0, 10.0, 1.0));
    REQUIRE(t.has_value());
    const auto* rms = seriesOf(*t, "stem.late", "rms");
    REQUIRE((rms && rms->mean.size() == 10));
    for (int i : {0, 1, 2, 3, 4, 9}) {
        INFO("window " << i);
        CHECK_FALSE(rms->mean[static_cast<std::size_t>(i)].has_value());
    }
    for (int i : {5, 6, 7}) {
        INFO("window " << i);
        REQUIRE(rms->mean[static_cast<std::size_t>(i)].has_value());
        CHECK_THAT(*rms->mean[static_cast<std::size_t>(i)], Catch::Matchers::WithinAbs(static_cast<double>(kTenthDb), 0.5));
    }
}

TEST_CASE("timeline: the mix's features, bands in long-term dB", "[music][music-d][timeline][mix]") {
    Mono m;
    tone(m, 0.0, 10.0, 100.0, 0.1f); // a 100 Hz sine at -20 dB: the bass band
    for (int b = 0; b < 20; ++b) {
        click(m, 0.5 * b, 2000.0, 0.02f);
    }
    SongInput song;
    song.mix = makeMix(m);
    song.durationSeconds = 10.0;
    const auto t = songTimeline(
        song, request({"mix"}, {"rms", "peak", "energy", "onsetRate", "brightness", "bass", "treble", "width"}, 0.0, 10.0, 5.0));
    REQUIRE(t.has_value());
    for (const char* f : {"rms", "peak", "energy", "onsetRate", "brightness", "bass"}) {
        INFO(f);
        const auto* s = seriesOf(*t, "mix", f);
        REQUIRE(s != nullptr);
        REQUIRE(s->mean.size() == 2);
        CHECK(s->mean[1].has_value());
        CHECK(!s->unit.empty());
    }
    const auto* bass = seriesOf(*t, "mix", "bass");
    const auto* treble = seriesOf(*t, "mix", "treble");
    CHECK(bass->unit == "dB");
    CHECK_THAT(*bass->mean[1], Catch::Matchers::WithinAbs(-20.0, 3.5)); // the long-term level, not auto-gained
    // Nothing in 6-16 kHz: under the -60 dB floor of the long-term scale, so absent and not a number.
    REQUIRE(treble != nullptr);
    CHECK_FALSE(treble->mean[1].has_value());
    const auto* bright = seriesOf(*t, "mix", "brightness");
    CHECK(bright->unit == "Hz");
    CHECK(*bright->mean[1] > 50.0f);
    CHECK(*bright->mean[1] < 4000.0f);
    // A mono mix has no width: the series is absent everywhere and the reason is given.
    const auto* width = seriesOf(*t, "mix", "width");
    if (width != nullptr) {
        for (const auto& v : width->mean) {
            CHECK_FALSE(v.has_value());
        }
    }
    CHECK(hasUnavailable(t->unavailable, "width"));
}

TEST_CASE("timeline: stem features, stem-only and mix-only features are refused for the other kind",
          "[music][music-d][timeline][stem]") {
    Mono m;
    for (int i = 0; i < 20; ++i) {
        click(m, 1.0 + 0.25 * i, 3000.0, 0.5f); // 4 per second from 1 s to 6 s
    }
    tone(m, 1.0, 5.0, 110.0, 0.05f);
    // The same stem in stereo, the right channel at half level: a side channel exists, so it has a width.
    Mono stereo;
    for (std::size_t i = 0; i < m.size(); ++i) {
        stereo.push_back(m[i]);
        stereo.push_back(0.5f * m[i]);
    }
    SongInput song;
    song.durationSeconds = 10.0;
    song.stems = {makeStem("mono", m, 0.0, 10.0), makeStem("wide", stereo, 0.0, 0.0, 2)};
    const auto t = songTimeline(
        song, request({"stem.mono", "stem.wide"}, {"level", "onsetRate", "brightness", "activity", "width", "energy"},
                      0.0, 10.0, 5.0));
    REQUIRE(t.has_value());

    const auto* rate = seriesOf(*t, "stem.mono", "onsetRate");
    REQUIRE(rate != nullptr);
    REQUIRE(rate->mean[0].has_value());
    CHECK(*rate->mean[0] > 2.5f); // 20 onsets in 5 s
    CHECK(*rate->mean[0] < 5.5f);
    CHECK(rate->unit == "per second");

    const auto* act = seriesOf(*t, "stem.mono", "activity");
    REQUIRE(act != nullptr);
    CHECK_THAT(*act->mean[0], Catch::Matchers::WithinAbs(0.8, 0.1)); // active 1 .. 5 of 0 .. 5
    CHECK(act->mean[1].value_or(0.0f) < 0.3f);                          // 5 .. 6 of 5 .. 10

    const auto* bright = seriesOf(*t, "stem.mono", "brightness");
    REQUIRE((bright && bright->mean[0].has_value()));
    CHECK(*bright->mean[0] > 500.0f); // in Hz (the clicks are 3 kHz), not 0..1

    const auto* level = seriesOf(*t, "stem.mono", "level");
    REQUIRE((level && level->mean[0].has_value()));

    // Width: absent for the mono stem (named), present for the stereo one.
    const auto* wMono = seriesOf(*t, "stem.mono", "width");
    if (wMono != nullptr) {
        CHECK_FALSE(wMono->mean[0].has_value());
    }
    CHECK(hasUnavailable(t->unavailable, "stem.mono"));
    const auto* wWide = seriesOf(*t, "stem.wide", "width");
    REQUIRE((wWide && wWide->mean[0].has_value()));
    CHECK(*wWide->mean[0] > 0.05f);

    // `energy` is the mix's composite: not given for a stem, with a reason.
    CHECK(seriesOf(*t, "stem.mono", "energy") == nullptr);
    CHECK(hasUnavailable(t->unavailable, "energy"));
}

TEST_CASE("timeline: beats, bars and sections as windows", "[music][music-d][timeline][resolution]") {
    Mono m;
    tone(m, 0.0, 10.0, 440.0, 0.1f);
    SongInput song;
    song.durationSeconds = 10.0;
    song.stems = {makeStem("a", m, 0.0, 10.0)};
    for (double t = 0.0; t < 10.0; t += 0.5) {
        song.grid.beats.beatTimes.push_back(t);
    }
    song.grid.beats.tempoBpm = 120.0f;
    SectionInput s1;
    s1.id = "s1";
    s1.start = 0.0;
    s1.end = 4.0;
    SectionInput s2;
    s2.id = "s2";
    s2.start = 4.0;
    s2.end = 10.0;
    song.sections = {s1, s2};

    auto r = request({"stem.a"}, {"rms"}, 0.0, 10.0);
    r.resolution = Resolution::Beat;
    auto beats = songTimeline(song, r);
    REQUIRE(beats.has_value());
    CHECK(beats->resolution == Resolution::Beat);
    CHECK(beats->windows.size() == 20);
    CHECK_THAT(beats->windows[3].start, Catch::Matchers::WithinAbs(1.5, 1e-9));
    CHECK_THAT(beats->windows[3].end, Catch::Matchers::WithinAbs(2.0, 1e-9));

    r.resolution = Resolution::Bar;
    auto bars = songTimeline(song, r);
    REQUIRE(bars.has_value());
    CHECK(bars->windows.size() == 5);
    CHECK_THAT(bars->windows[1].start, Catch::Matchers::WithinAbs(2.0, 1e-9));
    CHECK_THAT(bars->windows[1].end, Catch::Matchers::WithinAbs(4.0, 1e-9));

    r.resolution = Resolution::Section;
    auto secs = songTimeline(song, r);
    REQUIRE(secs.has_value());
    REQUIRE(secs->windows.size() == 2);
    CHECK(secs->windows[1] == TimeSpan{4.0, 10.0});

    // With no beats, bars or sections there is nothing to use: an error, not an empty answer.
    song.grid = {};
    r.resolution = Resolution::Beat;
    CHECK_FALSE(songTimeline(song, r).has_value());
    r.resolution = Resolution::Bar;
    CHECK_FALSE(songTimeline(song, r).has_value());
    song.sections.clear();
    r.resolution = Resolution::Section;
    CHECK_FALSE(songTimeline(song, r).has_value());
}

TEST_CASE("timeline: refusals name what does exist", "[music][music-d][timeline][errors]") {
    Mono m;
    tone(m, 0.0, 4.0, 440.0, 0.1f);
    SongInput song;
    song.durationSeconds = 4.0;
    song.stems = {makeStem("a", m, 0.0, 4.0)};

    auto bad = songTimeline(song, request({"stem.a"}, {"loudness"}, 0.0, 4.0));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("loudness") != std::string::npos);
    CHECK(bad.error().message.find("onsetRate") != std::string::npos); // lists the features

    bad = songTimeline(song, request({"stem.nope"}, {"rms"}, 0.0, 4.0));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("stem.nope") != std::string::npos);
    CHECK(bad.error().message.find("stem.a") != std::string::npos); // lists the sources

    bad = songTimeline(song, request({"mix"}, {"rms"}, 0.0, 4.0)); // no mix analysis
    CHECK_FALSE(bad.has_value());
    bad = songTimeline(song, request({"stem.a"}, {"rms"}, 3.0, 2.0)); // inverted
    CHECK_FALSE(bad.has_value());
    bad = songTimeline(song, request({"stem.a"}, {"rms"}, 2.0, 2.0)); // empty
    CHECK_FALSE(bad.has_value());
    bad = songTimeline(song, request({}, {"rms"}, 0.0, 4.0));
    CHECK_FALSE(bad.has_value());
    bad = songTimeline(song, request({"stem.a"}, {}, 0.0, 4.0));
    CHECK_FALSE(bad.has_value());
    bad = songTimeline(song, request({"stem.a"}, {"rms"}, 0.0, 4.0, 0.0)); // a zero step
    CHECK_FALSE(bad.has_value());

    // 0 .. 0 is the whole song.
    const auto whole = songTimeline(song, request({"stem.a"}, {"rms"}, 0.0, 0.0, 1.0));
    REQUIRE(whole.has_value());
    CHECK(whole->windows.size() == 4);
}

TEST_CASE("timeline: the same request gives the same answer", "[music][music-d][timeline][determinism]") {
    Mono m;
    tone(m, 0.5, 3.0, 440.0, 0.1f);
    SongInput song;
    song.durationSeconds = 5.0;
    song.stems = {makeStem("a", m, 0.25, 5.0)};
    const auto r = request({"stem.a"}, {"rms", "brightness", "level", "activity"}, 0.0, 5.0, 0.5);
    const auto x = songTimeline(song, r);
    const auto y = songTimeline(song, r);
    REQUIRE((x.has_value() && y.has_value()));
    REQUIRE(x->series.size() == y->series.size());
    for (std::size_t i = 0; i < x->series.size(); ++i) {
        CHECK(x->series[i].mean == y->series[i].mean);
        CHECK(x->series[i].max == y->series[i].max);
    }
}
