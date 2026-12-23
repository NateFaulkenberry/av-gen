// ADR-3200 package G: how two sections of one song differ.
//
// What these tests hold to: two sections that are the same music differ in nothing; a part entering, a louder, brighter,
// busier section are each reported with their from and to and a unit; a difference smaller than how much the sections
// ordinarily vary inside themselves is not a change; every refusal names what exists. A hand-made song with sections
// whose differences are known by construction; no lab files are needed.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "music/sections_compare.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::music;
using Catch::Matchers::WithinAbs;

namespace {

constexpr std::uint32_t kRate = 48000;
using Mono = std::vector<float>;

void ensure(Mono& m, double seconds) {
    const auto n = static_cast<std::size_t>(seconds * kRate);
    if (m.size() < n) {
        m.resize(n, 0.0f);
    }
}

std::uint32_t seedState = 9;
float noise() {
    seedState = seedState * 1664525u + 1013904223u;
    return static_cast<float>(seedState >> 8) / static_cast<float>(1u << 24) * 2.0f - 1.0f;
}

// A pad of sines at `amp`, optionally pulsing between `amp` and `amp * pulse` every `every` seconds.
void pad(Mono& m, double a, double b, float amp, double hz = 220.0, double every = 0.0, float pulse = 1.0f) {
    ensure(m, b);
    for (auto i = static_cast<std::size_t>(a * kRate); i < static_cast<std::size_t>(b * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const float g = every > 0.0 && static_cast<long>(std::floor((t - a) / every)) % 2 == 1 ? pulse : 1.0f;
        m[i] += amp * g * static_cast<float>(std::sin(2.0 * std::numbers::pi * hz * t) + 0.5 * std::sin(2.0 * std::numbers::pi * hz * 1.5 * t));
    }
}

void kicks(Mono& m, double a, double b, float amp) {
    ensure(m, b);
    for (double t = a; t < b - 0.2; t += 0.5) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.2 * kRate); ++i) {
            const double x = static_cast<double>(i) / kRate;
            m[first + i] += amp * static_cast<float>(std::exp(-x * 22.0) * std::sin(2.0 * std::numbers::pi * 55.0 * x));
        }
    }
}

void hats(Mono& m, double a, double b, float amp) {
    ensure(m, b);
    for (double t = a; t < b - 0.05; t += 0.125) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.03 * kRate); ++i) {
            m[first + i] += amp * static_cast<float>(std::exp(-static_cast<double>(i) / kRate * 120.0)) * noise();
        }
    }
}

StemInput stemOf(const std::string& key, const Mono& m) {
    StemInput s;
    s.key = key;
    s.label = key;
    s.track = std::make_shared<const analysis::StemTrack>(
        analysis::StemTrack::analyze(audio::AudioFile::fromInterleaved(m, 1, kRate), {}));
    return s;
}

SectionInput section(const std::string& id, double a, double b) {
    SectionInput s;
    s.id = id;
    s.label = id;
    s.start = a;
    s.end = b;
    return s;
}

SongInput songOf(const std::vector<std::pair<std::string, Mono>>& stems, double seconds, std::vector<SectionInput> sections) {
    SongInput song;
    Mono mix(static_cast<std::size_t>(seconds * kRate), 0.0f);
    for (const auto& [key, m] : stems) {
        for (std::size_t i = 0; i < mix.size() && i < m.size(); ++i) {
            mix[i] += m[i];
        }
        song.stems.push_back(stemOf(key, m));
    }
    song.mix = std::make_shared<const analysis::AnalysisTrack>(
        analysis::AnalysisTrack::analyze(audio::AudioFile::fromInterleaved(mix, 1, kRate), analysis::AnalyzerConfig{}));
    song.durationSeconds = seconds;
    song.sections = std::move(sections);
    return song;
}

const SectionChange* find(const std::vector<SectionChange>& v, const std::string& what, const std::string& subject = "") {
    for (const auto& c : v) {
        if (c.what == what && c.subject == subject) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("compare sections: the same music twice differs in nothing", "[music][music-g][sections-compare]") {
    Mono padM, kickM;
    for (const double a : {0.0, 30.0}) {
        pad(padM, a, a + 30.0, 0.1f);
        kicks(kickM, a, a + 30.0, 0.4f);
    }
    const auto song = songOf({{"pad", padM}, {"kick", kickM}}, 60.0, {section("s1", 0.0, 30.0), section("s2", 30.0, 60.0)});
    const auto c = compareSections(song, "s1", "s2");
    REQUIRE(c.has_value());
    INFO(c->changed.size() << " changes; first: " << (c->changed.empty() ? "" : c->changed.front().text));
    CHECK(c->changed.empty());
    CHECK(find(c->unchanged, "level") != nullptr);
    CHECK(find(c->unchanged, "brightness") != nullptr);
    CHECK(find(c->unchanged, "onset rate") != nullptr);
    CHECK(find(c->unchanged, "length") != nullptr);
    CHECK(find(c->unchanged, "stem", "kick") != nullptr);
    CHECK(find(c->unchanged, "stem", "pad") != nullptr);
    CHECK(c->a.id == "s1");
    CHECK(c->b.id == "s2");
}

TEST_CASE("compare sections: a part entering, louder, brighter and busier are reported with numbers and units",
          "[music][music-g][sections-compare]") {
    Mono padM, kickM, hatM;
    pad(padM, 0.0, 60.0, 0.1f);
    kicks(kickM, 0.0, 30.0, 0.3f);
    kicks(kickM, 30.0, 60.0, 0.6f);
    hats(hatM, 30.0, 60.0, 0.25f);
    const auto song = songOf({{"pad", padM}, {"kick", kickM}, {"hats", hatM}}, 60.0, {section("s1", 0.0, 30.0), section("s2", 30.0, 60.0)});
    const auto c = compareSections(song, "s1", "s2");
    REQUIRE(c.has_value());

    const auto* hat = find(c->changed, "stem", "hats");
    REQUIRE(hat != nullptr);
    CHECK(hat->change == "enters");
    CHECK_FALSE(hat->from.has_value());
    CHECK(find(c->changed, "stem", "kick") == nullptr);

    const auto* level = find(c->changed, "level");
    REQUIRE(level != nullptr);
    CHECK(level->change == "up");
    CHECK(level->unit == "dBFS");
    REQUIRE((level->from.has_value() && level->to.has_value()));
    CHECK(*level->to > *level->from + 1.0);
    REQUIRE(level->ordinaryVariation.has_value());
    CHECK(std::abs(*level->to - *level->from) > *level->ordinaryVariation);
    CHECK(level->text.find("up") != std::string::npos);

    const auto* bright = find(c->changed, "brightness");
    REQUIRE(bright != nullptr);
    CHECK(bright->change == "up");
    CHECK(bright->unit == "Hz");
    CHECK(*bright->to > *bright->from);

    const auto* onsets = find(c->changed, "onset rate");
    REQUIRE(onsets != nullptr);
    CHECK(onsets->change == "up");
    CHECK(onsets->unit == "onsets/s");

    const auto* high = find(c->changed, "high band");
    REQUIRE(high != nullptr);
    CHECK(high->change == "up");
    CHECK(high->unit == "dB");

    // The length did not change, and that is said too.
    const auto* len = find(c->unchanged, "length");
    REQUIRE(len != nullptr);
    CHECK(len->unit == "s");
    CHECK_THAT(*len->from, WithinAbs(30.0, 1e-9));
    CHECK(find(c->unchanged, "stem", "pad") != nullptr);
    // Going the other way, the same things leave and go down.
    const auto back = compareSections(song, "s2", "s1");
    REQUIRE(back.has_value());
    REQUIRE(find(back->changed, "stem", "hats") != nullptr);
    CHECK(find(back->changed, "stem", "hats")->change == "leaves");
    CHECK(find(back->changed, "level")->change == "down");
}

TEST_CASE("compare sections: a difference smaller than the sections' own ordinary variation is not a change",
          "[music][music-g][sections-compare][variation]") {
    // Both sections pulse 6 dB every 4 s; the second is a touch louder overall (about 1 dB). That is within how much
    // each moves on its own, so the level has not changed. A third section, 10 dB louder, has.
    Mono padM;
    pad(padM, 0.0, 30.0, 0.1f, 220.0, 4.0, 0.5f);
    pad(padM, 30.0, 60.0, 0.1122f, 220.0, 4.0, 0.5f);
    pad(padM, 60.0, 90.0, 0.316f, 220.0, 4.0, 0.5f);
    const auto song = songOf({{"pad", padM}}, 90.0, {section("s1", 0.0, 30.0), section("s2", 30.0, 60.0), section("s3", 60.0, 90.0)});
    const auto small = compareSections(song, "s1", "s2");
    REQUIRE(small.has_value());
    const auto* l = find(small->unchanged, "level");
    REQUIRE(l != nullptr);
    CHECK(l->change == "same");
    CHECK(std::abs(*l->to - *l->from) < *l->ordinaryVariation);
    CHECK(*l->ordinaryVariation > 1.5); // the pulsing, measured
    CHECK(find(small->changed, "level") == nullptr);

    const auto big = compareSections(song, "s1", "s3");
    REQUIRE(big.has_value());
    const auto* up = find(big->changed, "level");
    REQUIRE(up != nullptr);
    CHECK(up->change == "up");
}

TEST_CASE("compare sections: length is in bars when there is a beat grid, and in seconds when not",
          "[music][music-g][sections-compare]") {
    Mono padM;
    pad(padM, 0.0, 70.0, 0.1f);
    auto song = songOf({{"pad", padM}}, 70.0, {section("s1", 0.0, 20.0), section("s2", 20.0, 70.0)});
    const auto seconds = compareSections(song, "s1", "s2");
    REQUIRE(seconds.has_value());
    const auto* len = find(seconds->changed, "length");
    REQUIRE(len != nullptr);
    CHECK(len->unit == "s");
    CHECK_THAT(*len->from, WithinAbs(20.0, 1e-9));
    CHECK_THAT(*len->to, WithinAbs(50.0, 1e-9));
    song.grid.beats.tempoBpm = 120.0f;
    song.grid.beats.confidence = 0.9f;
    for (double t = 0.0; t < 70.0; t += 0.5) {
        song.grid.beats.beatTimes.push_back(t);
    }
    const auto bars = compareSections(song, "s1", "s2");
    REQUIRE(bars.has_value());
    const auto* b = find(bars->changed, "length");
    REQUIRE(b != nullptr);
    CHECK(b->unit == "bars");
    CHECK_THAT(*b->from, WithinAbs(10.0, 1e-9));
    CHECK_THAT(*b->to, WithinAbs(25.0, 1e-9));
}

TEST_CASE("compare sections: refusals name what exists", "[music][music-g][sections-compare]") {
    Mono padM;
    pad(padM, 0.0, 40.0, 0.1f);
    auto song = songOf({{"pad", padM}}, 40.0, {section("s1", 0.0, 20.0), section("s2", 20.0, 40.0), section("s3", 40.0, 40.0)});
    const auto unknown = compareSections(song, "s1", "verse");
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.find("verse") != std::string::npos);
    CHECK(unknown.error().message.find("s1, s2, s3") != std::string::npos);
    CHECK_FALSE(compareSections(song, "s1", "s1").has_value());
    CHECK_FALSE(compareSections(song, "s1", "s3").has_value()); // no length
    SongInput none;
    none.sections = {section("s1", 0.0, 10.0), section("s2", 10.0, 20.0)};
    CHECK_FALSE(compareSections(none, "s1", "s2").has_value());
}

TEST_CASE("compare sections: a short section says its variation could not be measured", "[music][music-g][sections-compare]") {
    Mono padM;
    pad(padM, 0.0, 30.0, 0.1f);
    const auto song = songOf({{"pad", padM}}, 30.0, {section("s1", 0.0, 2.0), section("s2", 10.0, 30.0)});
    const auto c = compareSections(song, "s1", "s2");
    REQUIRE(c.has_value());
    const bool said = std::any_of(c->unavailable.begin(), c->unavailable.end(), [](const Unavailable& u) { return u.what == "variation"; });
    CHECK(said);
}
