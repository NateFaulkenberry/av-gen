// ADR-3200 package D: how stems relate.
//
// What these tests hold to: lag is b after a and removes before matching; the offset of a stem is part of the time that
// is compared; two parts on one dense grid are "same grid", never "together", because the chance level is the grid's own
// and is computed WITH THE SAME LAG; a pair with too few onsets says so and gives no share; alternation is judged on
// activity; every refusal names what exists. Cases generate audio and run the real analyzers. The last cases run on the
// Music Lab's generated songs when AVGEN_MUSIC_LAB_SONGS names their folder, and are skipped (with the reason) when not.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "music/compare.hpp"
#include "music/overview.hpp"
#include "music/timeline.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::music;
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

void click(Mono& m, double t, double hz, float amp) {
    ensure(m, t + 0.07);
    const auto first = static_cast<std::size_t>(t * kRate);
    const auto count = static_cast<std::size_t>(0.06 * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        m[first + i] += amp * static_cast<float>(std::exp(-x * 90.0) * std::sin(2.0 * std::numbers::pi * hz * x));
    }
}

StemInput makeStem(const std::string& key, const std::vector<double>& onsets, double hz, double seconds,
                   double offset = 0.0, float amp = 0.5f) {
    Mono m;
    ensure(m, seconds);
    for (const double t : onsets) {
        click(m, t, hz, amp);
    }
    StemInput s;
    s.key = key;
    s.label = key;
    s.offsetSeconds = offset;
    const auto file = audio::AudioFile::fromInterleaved(std::move(m), 1, kRate);
    s.track = std::make_shared<const analysis::StemTrack>(analysis::StemTrack::analyze(file, {}));
    return s;
}

// Onsets that sit on no grid: gaps of 0.2 .. 0.9 s from a fixed generator. `seed` makes independent streams.
std::vector<double> irregular(std::uint32_t seed, double from, double to) {
    std::uint32_t x = seed * 2654435761u + 12345u;
    auto next = [&] {
        x = x * 1664525u + 1013904223u;
        return static_cast<double>(x >> 8) / static_cast<double>(1u << 24);
    };
    std::vector<double> out;
    for (double t = from; t < to; t += 0.2 + 0.7 * next()) {
        out.push_back(t);
    }
    return out;
}

std::vector<double> shifted(std::vector<double> v, double by) {
    for (auto& t : v) {
        t += by;
    }
    return v;
}

std::vector<double> every(double step, double from, double to) {
    std::vector<double> out;
    for (double t = from; t < to; t += step) {
        out.push_back(t);
    }
    return out;
}

analysis::TrackedGrid gridAt(double bpm, double seconds) {
    analysis::TrackedGrid g;
    g.beats.tempoBpm = static_cast<float>(bpm);
    g.beats.confidence = 0.9f;
    for (double t = 0.0; t < seconds; t += 60.0 / bpm) {
        g.beats.beatTimes.push_back(t);
    }
    return g;
}

SongInput songOf(std::vector<StemInput> stems, double seconds, bool grid = true) {
    SongInput s;
    s.durationSeconds = seconds;
    s.stems = std::move(stems);
    if (grid) {
        s.grid = gridAt(120.0, seconds);
    }
    return s;
}

const StemPair& only(const StemComparison& c) {
    REQUIRE(c.pairs.size() == 1);
    return c.pairs[0];
}

bool hasContrast(const StemComparison& c, const std::string& stem, const std::string& what, double at, double tol) {
    return std::any_of(c.contrasts.begin(), c.contrasts.end(), [&](const StemContrast& k) {
        return k.stem == stem && k.what == what && std::abs(k.at - at) <= tol;
    });
}

} // namespace

TEST_CASE("compare: a part that follows another by 20 ms is together, with that lag, b after a",
          "[music][music-d][compare][together]") {
    const auto lead = irregular(1, 2.0, 62.0);
    for (const bool grid : {true, false}) {
        INFO((grid ? "with a beat grid" : "without a beat grid"));
        const auto song = songOf({makeStem("a", lead, 1000.0, 64.0), makeStem("b", shifted(lead, 0.020), 1000.0, 64.0)},
                                 64.0, grid);
        const auto c = compareStems(song, {"a", "b"}, {0.0, 64.0});
        REQUIRE(c.has_value());
        const auto& p = only(*c);
        CHECK(p.relation == "together");
        REQUIRE(p.together.has_value());
        REQUIRE(p.expectedByChance.has_value());
        REQUIRE(p.lagMs.has_value());
        REQUIRE(p.lagSpreadMs.has_value());
        CHECK(*p.together > 0.8f);
        CHECK(*p.expectedByChance < 0.35f);
        CHECK_THAT(*p.lagMs, Catch::Matchers::WithinAbs(20.0, 8.0));
        CHECK(*p.lagSpreadMs < 10.0);
        CHECK(p.overlapSeconds > 50.0);
        REQUIRE(p.provenance.confidence.has_value());
        CHECK(*p.provenance.confidence > 0.3f);
        CHECK(*p.provenance.confidence <= 1.0f);
        REQUIRE_FALSE(p.provenance.basis.empty());
        // The basis says the counts in words.
        std::string all;
        for (const auto& b : p.provenance.basis) {
            all += b + "\n";
        }
        CHECK(all.find("onsets") != std::string::npos);
        CHECK(all.find_first_of("0123456789") != std::string::npos); // the counts themselves

        // Reversed, the same pair follows the other way: the lag changes sign and nothing else.
        const auto r = compareStems(song, {"b", "a"}, {0.0, 64.0});
        REQUIRE(r.has_value());
        const auto& q = only(*r);
        REQUIRE(q.lagMs.has_value());
        CHECK_THAT(*q.lagMs, Catch::Matchers::WithinAbs(-*p.lagMs, 1e-6));
        CHECK(q.relation == "together");
        CHECK(*q.together == *p.together);
    }
}

TEST_CASE("compare: a stem's offset is part of the time that is compared", "[music][music-d][compare][offset]") {
    // b's file starts 1 s late: its audio holds the pattern one second early, and its offset puts it back.
    const auto lead = irregular(2, 2.5, 62.0);
    const auto song = songOf({makeStem("a", lead, 1000.0, 64.0), makeStem("b", shifted(lead, 0.020 - 1.0), 1000.0, 64.0, 1.0)},
                             64.0);
    const auto c = compareStems(song, {"a", "b"}, {0.0, 64.0});
    REQUIRE(c.has_value());
    const auto& p = only(*c);
    CHECK(p.relation == "together");
    REQUIRE(p.lagMs.has_value());
    CHECK_THAT(*p.lagMs, Catch::Matchers::WithinAbs(20.0, 8.0));
    CHECK(p.overlapSeconds > 50.0);
}

TEST_CASE("compare: two parts on one dense grid are 'same grid', not 'together'", "[music][music-d][compare][chance]") {
    // Every sixteenth at 120 BPM, both stems. They line up perfectly; so would anything on this grid, and the chance
    // level (the same share with one stem moved by whole sixteenths, at the same lag) says so.
    const auto grid16 = every(0.125, 1.0, 41.0);
    const auto song = songOf({makeStem("a", grid16, 3000.0, 44.0), makeStem("b", grid16, 1000.0, 44.0)}, 44.0);
    const auto c = compareStems(song, {"a", "b"}, {0.0, 44.0});
    REQUIRE(c.has_value());
    const auto& p = only(*c);
    REQUIRE(p.together.has_value());
    REQUIRE(p.expectedByChance.has_value());
    CHECK(*p.together > 0.8f);
    CHECK(*p.expectedByChance > *p.together - 0.2f); // the gap is small
    CHECK(p.relation == "same grid");
}

TEST_CASE("compare: a wrongly tracked beat does not turn a shared grid into 'together'", "[music][music-d][compare][chance]") {
    // Two patterns drawn independently on the sixteenths of 96 BPM, while the tracker says 77.4 BPM.
    const double step = 60.0 / 96.0 / 4.0;
    auto pattern = [&](std::uint32_t seed) {
        std::uint32_t x = seed * 2654435761u + 12345u;
        std::vector<double> out;
        for (double t = 1.0; t < 59.0; t += step) {
            x = x * 1664525u + 1013904223u;
            if ((x >> 8) % 2u == 0u) {
                out.push_back(t);
            }
        }
        return out;
    };
    SongInput song;
    song.durationSeconds = 60.0;
    song.grid = gridAt(77.4, 60.0);
    song.stems = {makeStem("shaker", pattern(3), 5000.0, 60.0), makeStem("tick", pattern(8), 6500.0, 60.0)};
    const auto r = compareStems(song, {}, {0.0, 60.0});
    REQUIRE(r);
    REQUIRE(r->pairs.size() == 1);
    INFO("together " << r->pairs[0].together.value_or(-1.0f) << " chance " << r->pairs[0].expectedByChance.value_or(-1.0f));
    CHECK(r->pairs[0].relation == "same grid");

    // And two parts that both play every beat are still together, whatever the tracker says.
    const double beat = 60.0 / 120.0;
    for (const double tracked : {120.0, 97.0}) {
        song.grid = gridAt(tracked, 60.0);
        song.stems = {makeStem("kick", every(beat, 1.0, 59.0), 80.0, 60.0), makeStem("bass", every(beat, 1.0, 59.0), 160.0, 60.0)};
        const auto b = compareStems(song, {}, {0.0, 60.0});
        REQUIRE(b);
        CHECK(b->pairs.at(0).relation == "together");
    }
}

TEST_CASE("compare: independent irregular parts are unrelated", "[music][music-d][compare][unrelated]") {
    const auto song = songOf({makeStem("a", irregular(3, 2.0, 62.0), 1000.0, 64.0),
                              makeStem("b", irregular(4, 2.0, 62.0), 1000.0, 64.0)},
                             64.0);
    const auto c = compareStems(song, {"a", "b"}, {0.0, 64.0});
    REQUIRE(c.has_value());
    const auto& p = only(*c);
    REQUIRE(p.together.has_value());
    CHECK(*p.together < 0.4f);
    CHECK(p.relation == "unrelated");
}

TEST_CASE("compare: too few onsets is 'too little to say' with no shares", "[music][music-d][compare][little]") {
    const auto song = songOf({makeStem("few", every(0.8, 2.0, 6.0), 1000.0, 64.0),
                              makeStem("many", irregular(5, 2.0, 62.0), 1000.0, 64.0)},
                             64.0);
    const auto c = compareStems(song, {"few", "many"}, {0.0, 64.0});
    REQUIRE(c.has_value());
    const auto& p = only(*c);
    CHECK(p.relation == "too little to say");
    CHECK_FALSE(p.together.has_value());
    CHECK_FALSE(p.expectedByChance.has_value());
    CHECK_FALSE(p.provenance.basis.empty()); // says how many it had
    // A looser minimum is a different answer: the config is read.
    CompareConfig loose;
    loose.minOnsets = 3;
    const auto d = compareStems(song, {"few", "many"}, {0.0, 64.0}, loose);
    REQUIRE(d.has_value());
    CHECK(only(*d).relation != "too little to say");
    CHECK(only(*d).together.has_value());
}

TEST_CASE("compare: phrases that hand over to each other are alternating", "[music][music-d][compare][alternating]") {
    std::vector<double> a, b;
    for (int k = 0; k < 5; ++k) {
        const double t0 = 10.0 + 10.0 * k;
        for (double t = t0; t < t0 + 4.7; t += 0.3) {
            a.push_back(t);
        }
        for (double t = t0 + 5.0; t < t0 + 9.7; t += 0.3) {
            b.push_back(t + 0.07); // not on a common grid
        }
    }
    const auto song = songOf({makeStem("call", a, 2000.0, 64.0), makeStem("answer", b, 800.0, 64.0)}, 64.0);
    const auto c = compareStems(song, {"call", "answer"}, {0.0, 64.0});
    REQUIRE(c.has_value());
    const auto& p = only(*c);
    CHECK(p.relation == "alternating");
    REQUIRE(p.alternation.has_value());
    CHECK(*p.alternation > 0.7f);
    CHECK(p.overlapSeconds < 2.0);

    // Two stems that play at once through the whole span are not alternating, whatever their onsets do.
    const auto both = songOf({makeStem("x", irregular(6, 2.0, 62.0), 2000.0, 64.0),
                              makeStem("y", irregular(7, 2.0, 62.0), 800.0, 64.0)},
                             64.0);
    const auto d = compareStems(both, {"x", "y"}, {0.0, 64.0});
    REQUIRE(d.has_value());
    CHECK(only(*d).relation != "alternating");
    CHECK(only(*d).overlapSeconds > 50.0);
}

TEST_CASE("compare: shared bands are where both carry a quarter of their own power while both play",
          "[music][music-d][compare][bands]") {
    const auto onsets = irregular(8, 2.0, 42.0);
    const auto song = songOf({makeStem("low1", onsets, 100.0, 44.0), makeStem("low2", irregular(9, 2.0, 42.0), 100.0, 44.0),
                              makeStem("high", irregular(10, 2.0, 42.0), 3000.0, 44.0)},
                             44.0);
    const auto c = compareStems(song, {"low1", "low2", "high"}, {0.0, 44.0});
    REQUIRE(c.has_value());
    REQUIRE(c->pairs.size() == 3);
    for (const auto& p : c->pairs) {
        INFO(p.a << " / " << p.b);
        if (p.a == "low1" && p.b == "low2") {
            REQUIRE(p.sharedBands.size() >= 1);
            CHECK(std::find(p.sharedBands.begin(), p.sharedBands.end(), "bass") != p.sharedBands.end());
        } else {
            CHECK(std::find(p.sharedBands.begin(), p.sharedBands.end(), "bass") == p.sharedBands.end());
            CHECK(p.sharedBands.empty());
        }
    }
}

TEST_CASE("compare: contrasts are entrances, exits and section changes", "[music][music-d][compare][contrasts]") {
    // x enters at 5 and runs on; y plays all through, 2.5x busier from 30; z is dark then bright; w is out at 45.
    auto build = [](double hz, std::vector<double> t) { return std::make_pair(hz, std::move(t)); };
    (void)build;
    std::vector<double> y = every(0.5, 0.25, 30.0);
    for (double t : every(0.2, 30.0, 59.0)) {
        y.push_back(t);
    }
    std::vector<double> z = every(0.4, 0.25, 30.0);
    std::vector<double> zHigh = every(0.4, 30.0, 59.0);
    const auto song = [&] {
        auto stems = std::vector<StemInput>{
            makeStem("x", every(0.4, 5.0, 59.0), 1000.0, 60.0),
            makeStem("y", y, 1000.0, 60.0),
            makeStem("w", every(0.4, 0.25, 45.0), 1000.0, 60.0),
        };
        Mono zm;
        ensure(zm, 60.0);
        for (double t : z) {
            click(zm, t, 400.0, 0.5f);
        }
        for (double t : zHigh) {
            click(zm, t, 4500.0, 0.5f);
        }
        StemInput zs;
        zs.key = "z";
        zs.label = "z";
        zs.track = std::make_shared<const analysis::StemTrack>(
            analysis::StemTrack::analyze(audio::AudioFile::fromInterleaved(std::move(zm), 1, kRate), {}));
        stems.push_back(zs);
        auto s = songOf(std::move(stems), 60.0);
        SectionInput s1;
        s1.id = "s1";
        s1.start = 0.0;
        s1.end = 30.0;
        SectionInput s2;
        s2.id = "s2";
        s2.start = 30.0;
        s2.end = 60.0;
        s.sections = {s1, s2};
        return s;
    }();
    const auto c = compareStems(song, {}, {0.0, 60.0}); // no keys: every stem
    REQUIRE(c.has_value());
    CHECK(c->pairs.size() == 6);
    CHECK(hasContrast(*c, "x", "enters", 5.0, 0.4));
    CHECK(hasContrast(*c, "w", "exits", 45.0, 0.6));
    CHECK_FALSE(hasContrast(*c, "y", "enters", 0.25, 5.0)); // playing from the start of the span: no entrance
    CHECK_FALSE(hasContrast(*c, "w", "enters", 0.25, 5.0));
    CHECK(hasContrast(*c, "y", "gets busier", 30.0, 0.01));
    CHECK(hasContrast(*c, "z", "gets brighter", 30.0, 0.01));
    CHECK_FALSE(hasContrast(*c, "z", "gets busier", 30.0, 0.01)); // the same rate
    CHECK_FALSE(hasContrast(*c, "x", "gets busier", 30.0, 0.01));
    CHECK_FALSE(hasContrast(*c, "y", "gets brighter", 30.0, 0.01)); // the same tone

    // A span that starts at 20 s: x entered before it, so it is not an entrance inside.
    const auto later = compareStems(song, {}, {20.0, 60.0});
    REQUIRE(later.has_value());
    CHECK_FALSE(hasContrast(*later, "x", "enters", 5.0, 100.0));
    // Without sections there are no section contrasts, and the answer says so.
    auto bare = song;
    bare.sections.clear();
    const auto d = compareStems(bare, {}, {0.0, 60.0});
    REQUIRE(d.has_value());
    CHECK_FALSE(hasContrast(*d, "y", "gets busier", 30.0, 0.01));
    CHECK_FALSE(d->unavailable.empty());
}

TEST_CASE("compare: refusals name what exists", "[music][music-d][compare][errors]") {
    const auto song = songOf({makeStem("a", irregular(11, 2.0, 22.0), 1000.0, 24.0),
                              makeStem("b", irregular(12, 2.0, 22.0), 1000.0, 24.0)},
                             24.0);
    auto bad = compareStems(song, {"a", "ghost"}, {0.0, 24.0});
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("ghost") != std::string::npos);
    CHECK(bad.error().message.find("a") != std::string::npos);
    CHECK(bad.error().message.find("b") != std::string::npos);

    CHECK_FALSE(compareStems(song, {"a"}, {0.0, 24.0}).has_value());   // one stem
    CHECK_FALSE(compareStems(song, {"a", "b"}, {5.0, 5.0}).has_value()); // empty
    CHECK_FALSE(compareStems(song, {"a", "b"}, {9.0, 3.0}).has_value()); // inverted
    const auto one = songOf({makeStem("a", irregular(11, 2.0, 22.0), 1000.0, 24.0)}, 24.0);
    CHECK_FALSE(compareStems(one, {}, {0.0, 24.0}).has_value());
    CHECK(compareStems(song, {}, {0.0, 24.0}).has_value()); // every stem
}

TEST_CASE("compare: the same input gives the same answer", "[music][music-d][compare][determinism]") {
    const auto lead = irregular(13, 2.0, 42.0);
    const auto song = songOf({makeStem("a", lead, 1000.0, 44.0), makeStem("b", shifted(lead, 0.02), 1000.0, 44.0)}, 44.0);
    const auto x = compareStems(song, {"a", "b"}, {0.0, 44.0});
    const auto y = compareStems(song, {"a", "b"}, {0.0, 44.0});
    REQUIRE((x.has_value() && y.has_value()));
    CHECK(only(*x).together == only(*y).together);
    CHECK(only(*x).expectedByChance == only(*y).expectedByChance);
    CHECK(only(*x).lagMs == only(*y).lagMs);
    CHECK(only(*x).relation == only(*y).relation);
}

// ---- the Music Lab's generated songs ----------------------------------------------------------------------------------

namespace {

struct LabSong {
    SongInput song;
    nlohmann::json truth;
};

// A folder named by the environment holds one folder per song. Not present: nullptr, and the case skips.
const LabSong* labSong(const std::string& id) {
    static std::map<std::string, LabSong> cache;
    const char* env = std::getenv("AVGEN_MUSIC_LAB_SONGS");
    if (env == nullptr || !fs::is_directory(fs::path(env) / id)) {
        return nullptr;
    }
    if (const auto it = cache.find(id); it != cache.end()) {
        return &it->second;
    }
    const fs::path dir = fs::path(env) / id;
    LabSong lab;
    std::ifstream in(dir / "truth.json");
    lab.truth = nlohmann::json::parse(in);
    lab.song.durationSeconds = lab.truth.at("durationSeconds").get<double>();

    const auto mixFile = audio::AudioFile::load(dir / lab.truth.at("audio").at("mix").get<std::string>());
    REQUIRE(mixFile.has_value());
    auto mix = std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(*mixFile, {}));
    lab.song.mix = mix;
    lab.song.grid.beats = mix->beats();
    lab.song.grid.meter = mix->meterEstimate();
    lab.song.meter.downbeat = lab.song.grid.meter.downbeat;

    for (const auto& [key, info] : lab.truth.at("audio").at("stems").items()) {
        StemInput s;
        s.key = key;
        s.label = info.value("label", key);
        s.role = audio::sourceRoleFromName(info.value("role", "other")).value_or(audio::SourceRole::Other);
        audio::StemFileFacts facts;
        auto track = analysis::StemTrack::analyzeFile(dir / info.at("file").get<std::string>(), {}, facts);
        REQUIRE(track.has_value());
        s.track = std::make_shared<const analysis::StemTrack>(std::move(*track));
        lab.song.stems.push_back(std::move(s));
    }
    std::map<std::string, int> groups;
    int n = 0;
    for (const auto& sec : lab.truth.at("sections")) {
        SectionInput si;
        si.id = "s" + std::to_string(++n);
        si.label = sec.at("label").get<std::string>();
        si.start = sec.at("start").get<double>();
        si.end = sec.at("end").get<double>();
        const auto g = sec.at("group").get<std::string>();
        si.group = groups.emplace(g, static_cast<int>(groups.size())).first->second;
        si.occurrence = sec.at("occurrence").get<int>();
        si.kind = ValueKind::Stated;
        lab.song.sections.push_back(si);
    }
    return &cache.emplace(id, std::move(lab)).first->second;
}

const nlohmann::json* relationOf(const LabSong& lab, const std::string& a, const std::string& b) {
    for (const auto& r : lab.truth.at("relations")) {
        if (r.at("a") == a && r.at("b") == b) {
            return &r;
        }
    }
    return nullptr;
}

StemPair pairOf(const LabSong& lab, const std::string& a, const std::string& b) {
    const auto* rel = relationOf(lab, a, b);
    REQUIRE(rel != nullptr);
    const auto c = compareStems(lab.song, {a, b}, {rel->at("start").get<double>(), rel->at("end").get<double>()});
    REQUIRE(c.has_value());
    REQUIRE(c->pairs.size() == 1);
    const auto& p = c->pairs[0];
    WARN(a << " / " << b << ": relation=" << p.relation << " together=" << p.together.value_or(-1.0f)
           << " chance=" << p.expectedByChance.value_or(-1.0f) << " lagMs=" << p.lagMs.value_or(-999.0)
           << " spreadMs=" << p.lagSpreadMs.value_or(-1.0) << " alternation=" << p.alternation.value_or(-1.0f)
           << " overlapSeconds=" << p.overlapSeconds << " confidence=" << p.provenance.confidence.value_or(-1.0f));
    return p;
}

} // namespace

TEST_CASE("lab g6: the four designed relations", "[music][music-d][compare][lab]") {
    if (labSong("g6-relations") == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set to a folder holding g6-relations");
    }
    const auto& lab = *labSong("g6-relations");

    const auto kb = pairOf(lab, "kick", "bass");
    CHECK(kb.relation == "together");
    REQUIRE(kb.lagMs.has_value());
    CHECK_THAT(*kb.lagMs, Catch::Matchers::WithinAbs(20.0, 8.0));

    const auto ca = pairOf(lab, "call", "answer");
    CHECK(ca.relation == "alternating");

    // The decoy: two busy patterns drawn independently on one sixteenth grid. They coincide often, and no more often
    // than the grid explains.
    const auto st = pairOf(lab, "shaker", "tick");
    CHECK(st.relation == "same grid");

    const auto bs = pairOf(lab, "blips", "shaker");
    CHECK(bs.relation == "unrelated");
}

TEST_CASE("lab g1: each stem's activity edges are within 0.6 s of the truth", "[music][music-d][overview][lab]") {
    if (labSong("g1-house") == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set to a folder holding g1-house");
    }
    const auto& lab = *labSong("g1-house");
    // The truth's edges are a -60 dB line, so this case listens 50 dB down. The product's default stays at 40: on real
    // multitracks 50 counts reverb tails as playing (a pluck stem goes from 67% of the song to 93%).
    ActivityConfig config;
    config.belowPeakDb = 50.0f;
    for (const auto& stem : lab.song.stems) {
        const auto spans = activitySpans(stem, config);
        const auto& truth = lab.truth.at("activity").at(stem.key);
        std::string got;
        for (const auto& s : spans) {
            got += " [" + std::to_string(s.start) + "," + std::to_string(s.end) + ")";
        }
        INFO(stem.key << " found:" << got);
        REQUIRE(spans.size() == truth.size());
        for (std::size_t i = 0; i < spans.size(); ++i) {
            CHECK_THAT(spans[i].start, Catch::Matchers::WithinAbs(truth[i][0].get<double>(), 0.6));
            CHECK_THAT(spans[i].end, Catch::Matchers::WithinAbs(truth[i][1].get<double>(), 0.6));
        }
    }
}

TEST_CASE("lab g7: the strings enter only in the second chorus", "[music][music-d][overview][lab]") {
    if (labSong("g7-two-choruses") == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set to a folder holding g7-two-choruses");
    }
    const auto& lab = *labSong("g7-two-choruses");
    const auto o = songOverview(lab.song);
    REQUIRE(o.sections.size() == 6);
    for (const auto& sec : o.sections) {
        const bool strings = std::find(sec.activeStems.begin(), sec.activeStems.end(), "strings") != sec.activeStems.end();
        const bool secondChorus = sec.section.label == "chorus" && sec.section.occurrence == 1;
        INFO(sec.section.id << " " << sec.section.label << " occurrence " << sec.section.occurrence);
        CHECK(strings == secondChorus);
        const bool entering = std::find(sec.entering.begin(), sec.entering.end(), "strings") != sec.entering.end();
        CHECK(entering == secondChorus);
    }
    const auto it = std::find_if(o.stems.begin(), o.stems.end(), [](const StemSummary& s) { return s.key == "strings"; });
    REQUIRE(it != o.stems.end());
    REQUIRE(it->firstEntry.has_value());
    CHECK_THAT(*it->firstEntry, Catch::Matchers::WithinAbs(56.04, 0.6));
}

TEST_CASE("lab: time taken by each function on the longest generated song", "[music][music-d][lab][timing]") {
    if (labSong("g8-traps") == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set to a folder holding g8-traps");
    }
    const auto& lab = *labSong("g8-traps");
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point a) {
        return std::chrono::duration<double, std::milli>(Clock::now() - a).count();
    };
    auto t0 = Clock::now();
    std::size_t spans = 0;
    for (const auto& s : lab.song.stems) {
        spans += activitySpans(s).size();
    }
    const double tSpans = ms(t0);
    t0 = Clock::now();
    const auto o = songOverview(lab.song);
    const double tOverview = ms(t0);
    TimelineRequest r;
    r.sources = {"mix"};
    for (const auto& s : lab.song.stems) {
        r.sources.push_back("stem." + s.key);
    }
    for (const auto& f : timelineFeatures()) {
        r.features.emplace_back(f.name);
    }
    r.end = lab.song.durationSeconds;
    r.maxPoints = 1000000;
    t0 = Clock::now();
    const auto tl = songTimeline(lab.song, r);
    const double tTimeline = ms(t0);
    t0 = Clock::now();
    const auto cmp = compareStems(lab.song, {}, {0.0, lab.song.durationSeconds});
    const double tCompare = ms(t0);
    REQUIRE(tl.has_value());
    REQUIRE(cmp.has_value());
    WARN("g8-traps " << lab.song.durationSeconds << " s, " << lab.song.stems.size() << " stems: activitySpans (all stems) "
                     << tSpans << " ms (" << spans << " spans); songOverview " << tOverview << " ms; songTimeline (every"
                     << " feature, every source, 1 s windows, " << tl->series.size() << " series) " << tTimeline
                     << " ms; compareStems (" << cmp->pairs.size() << " pairs) " << tCompare << " ms");
    CHECK(o.stems.size() == lab.song.stems.size());
}
