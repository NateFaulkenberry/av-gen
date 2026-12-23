// ADR-3200 package E: sections found with no window open, and kept in the analysis cache.
//
// What these tests hold to: the cached answer IS the detector's answer (field for field, not "similar"); every
// parameter that changes the answer changes the key; a damaged entry is a miss and never a crash; a cancelled job
// stores nothing; a person's sections always beat a detected one. All of it runs against a private cache folder.

#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"
#include "analysis/structure.hpp"
#include "audio/audio_file.hpp"
#include "music/song_job.hpp"
#include "seq/sequence.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using namespace avgen::music;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr const char* kKind = "music-sections"; // the cache kind song_job.cpp stores under

fs::path scratch(const char* name) {
    const fs::path dir = testsupport::processTempDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

std::size_t filesIn(const fs::path& dir) {
    std::size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        n += e.is_regular_file() ? 1 : 0;
    }
    return n;
}

// One section of synthetic music: chord + a click on every beat (the beat tracker needs the click).
struct Material {
    std::vector<float> partials;
    float level;
    float brightness;
};
const Material kA{{220.0f, 277.2f, 329.6f, 1760.0f}, 0.30f, 0.15f};
const Material kB{{293.7f, 370.0f, 440.0f, 1760.0f}, 0.55f, 0.85f};

void append(std::vector<float>& out, const Material& m, double seconds, double bpm) {
    const auto samples = static_cast<std::size_t>(seconds * kRate);
    const auto beatSamples = static_cast<std::size_t>(60.0 / bpm * kRate);
    const std::size_t start = out.size();
    for (std::size_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / kRate;
        float value = 0.0f;
        for (std::size_t p = 0; p < m.partials.size(); ++p) {
            const float amp = p + 1 == m.partials.size() ? m.level * m.brightness : m.level;
            value += amp * static_cast<float>(std::sin(2.0 * std::numbers::pi * m.partials[p] * t));
        }
        const std::size_t since = (start + i) % beatSamples;
        if (since < beatSamples / 8) {
            const float decay = 1.0f - static_cast<float>(since) / static_cast<float>(beatSamples / 8);
            value += 0.5f * decay * decay * static_cast<float>(std::sin(2.0 * std::numbers::pi * 2000.0 * t));
        }
        out.push_back(std::tanh(value * 0.6f));
    }
}

// A B A, sixteen seconds each at 120 bpm: analysed once and shared, it is the slow part.
std::shared_ptr<const analysis::AnalysisTrack> abaTrack() {
    static const auto track = [] {
        std::vector<float> mono;
        append(mono, kA, 16.0, 120.0);
        append(mono, kB, 16.0, 120.0);
        append(mono, kA, 16.0, 120.0);
        const auto file = audio::AudioFile::fromInterleaved(mono, 1, kRate);
        return std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(file, {}));
    }();
    return track;
}

std::shared_ptr<const analysis::AnalysisTrack> silentTrack() {
    static const auto track = [] {
        const auto file = audio::AudioFile::fromInterleaved(std::vector<float>(kRate, 0.0f), 1, kRate);
        return std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(file, {}));
    }();
    return track;
}

Hash128 keyOf(std::uint64_t n) { return Hash128{n, n * 7919 + 1}; }

bool sameSection(const analysis::SongSection& a, const analysis::SongSection& b) {
    return a.function == b.function && a.label == b.label && a.startSeconds == b.startSeconds &&
           a.endSeconds == b.endSeconds && a.labelConfidence == b.labelConfidence &&
           a.startConfidence == b.startConfidence && a.endConfidence == b.endConfidence &&
           a.repetitionGroup == b.repetitionGroup && a.occurrence == b.occurrence && a.energy == b.energy &&
           a.density == b.density && a.origin == b.origin;
}

// Every field, bit for bit.
void checkSame(const analysis::SongStructure& got, const analysis::SongStructure& want) {
    REQUIRE(got.sections.size() == want.sections.size());
    for (std::size_t i = 0; i < want.sections.size(); ++i) {
        INFO("section " << i);
        CHECK(sameSection(got.sections[i], want.sections[i]));
    }
    CHECK(got.durationSeconds == want.durationSeconds);
    CHECK(got.tempoBpm == want.tempoBpm);
    CHECK(got.tempoConfidence == want.tempoConfidence);
    CHECK(got.beatTimes == want.beatTimes);
    CHECK(got.novelty == want.novelty);
}

std::uint64_t traffic(const analysis::AnalysisCache::Stats& s) { return s.hits + s.misses + s.writes + s.rejected; }

// The one entry in `dir`: its key (from the file name: hi then lo, 16 hex digits each) and payload.
struct Entry {
    Hash128 key;
    std::string payload;
    fs::path path;
};
Entry theEntry(const fs::path& dir, analysis::AnalysisCache& cache) {
    Entry e;
    for (const auto& f : fs::directory_iterator(dir)) {
        if (f.is_regular_file()) {
            e.path = f.path();
        }
    }
    REQUIRE_FALSE(e.path.empty());
    const std::string name = e.path.filename().string();
    REQUIRE(name.size() > 32);
    e.key.hi = std::stoull(name.substr(0, 16), nullptr, 16);
    e.key.lo = std::stoull(name.substr(16, 16), nullptr, 16);
    auto payload = cache.read(kKind, e.key);
    REQUIRE(payload.has_value());
    e.payload = *payload;
    return e;
}

seq::Sequence timelineOnly() {
    seq::Sequence s;
    song::Section a;
    a.type = "intro";
    a.startSeconds = 0.0;
    a.endSeconds = 10.0;
    a.labelConfidence = 0.4f;
    a.startConfidence = 0.7f;
    song::Section b;
    b.type = "chorus";
    b.startSeconds = 10.0;
    b.endSeconds = 30.0;
    b.labelConfidence = 0.6f;
    b.startConfidence = 0.8f;
    s.sectionTimeline.sections = {a, b};
    s.sectionTimeline.durationSeconds = 30.0;
    s.sectionTimeline.renumber();
    return s;
}

analysis::SongSection structureSection(analysis::SectionFunction f, double a, double b,
                                       analysis::SectionOrigin origin = analysis::SectionOrigin::Detected) {
    analysis::SongSection s;
    s.function = f;
    s.startSeconds = a;
    s.endSeconds = b;
    s.labelConfidence = 0.5f;
    s.startConfidence = 0.9f;
    s.origin = origin;
    return s;
}

} // namespace

TEST_CASE("detectSections gives what detectStructure gives, and the second call is the stored copy",
          "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-roundtrip");
    analysis::AnalysisCache cache(dir);
    const auto track = abaTrack();
    const auto direct = analysis::detectStructure(*track);
    REQUIRE(direct.has_value());
    REQUIRE(direct->sections.size() >= 2);

    const SectionsResult first = detectSections(track, keyOf(1), cache);
    REQUIRE(first.structure.has_value());
    CHECK_FALSE(first.fromCache);
    CHECK_FALSE(first.cancelled);
    checkSame(*first.structure, *direct);

    const SectionsResult second = detectSections(track, keyOf(1), cache);
    REQUIRE(second.structure.has_value());
    CHECK(second.fromCache);
    checkSame(*second.structure, *direct);
    CHECK(cache.stats().writes == 1);

    const auto read = cachedSections(keyOf(1), cache);
    REQUIRE(read.has_value());
    REQUIRE(read->structure.has_value());
    CHECK(read->fromCache);
    checkSame(*read->structure, *direct);

    // Another song under another key is not that song's answer.
    CHECK_FALSE(cachedSections(keyOf(2), cache).has_value());
}

TEST_CASE("every StructureConfig field is part of the key", "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-config");
    analysis::AnalysisCache cache(dir);
    const auto track = abaTrack();
    REQUIRE(detectSections(track, keyOf(1), cache).structure.has_value());
    REQUIRE(cachedSections(keyOf(1), cache).has_value());

    const analysis::StructureConfig base;
    std::vector<analysis::StructureConfig> variants(9, base);
    variants[0].kernelBeats = {16, 32};
    variants[1].chromaWeight += 0.01f;
    variants[2].timbreWeight += 0.01f;
    variants[3].energyWeight += 0.01f;
    variants[4].minSectionSeconds += 1.0;
    variants[5].peakThresholdMad += 0.1f;
    variants[6].maxSections -= 1;
    variants[7].forceTimeGrid = true;
    variants[8].beatlessGridSeconds += 0.1;
    for (std::size_t i = 0; i < variants.size(); ++i) {
        INFO("variant " << i);
        CHECK_FALSE(cachedSections(keyOf(1), cache, variants[i]).has_value());
    }
    // A different config is a fresh run, not the stored one.
    const SectionsResult other = detectSections(track, keyOf(1), cache, {}, variants[6]);
    CHECK_FALSE(other.fromCache);
    CHECK(cachedSections(keyOf(1), cache).has_value()); // the original answer is still there
}

TEST_CASE("a damaged, truncated or foreign entry is a miss and the song is analysed again",
          "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-damage");
    analysis::AnalysisCache cache(dir);
    const auto track = abaTrack();
    const auto direct = analysis::detectStructure(*track);
    REQUIRE(direct.has_value());
    REQUIRE(detectSections(track, keyOf(1), cache).structure.has_value());
    const Entry entry = theEntry(dir, cache);
    REQUIRE(entry.payload.size() > 64);

    SECTION("a flipped byte on disk fails the cache's checksum") {
        std::fstream f(entry.path, std::ios::binary | std::ios::in | std::ios::out);
        const auto size = fs::file_size(entry.path);
        f.seekg(static_cast<std::streamoff>(size - 50));
        char c = 0;
        f.read(&c, 1);
        c = static_cast<char>(c ^ 0x5A);
        f.seekp(static_cast<std::streamoff>(size - 50));
        f.write(&c, 1);
        f.close();
        CHECK_FALSE(cachedSections(keyOf(1), cache).has_value());
        const SectionsResult again = detectSections(track, keyOf(1), cache);
        CHECK_FALSE(again.fromCache);
        REQUIRE(again.structure.has_value());
        checkSame(*again.structure, *direct);
        CHECK(detectSections(track, keyOf(1), cache).fromCache); // the miss rewrote a good one
    }
    SECTION("a file cut in half") {
        fs::resize_file(entry.path, fs::file_size(entry.path) / 2);
        CHECK_FALSE(cachedSections(keyOf(1), cache).has_value());
        CHECK_FALSE(detectSections(track, keyOf(1), cache).fromCache);
    }
    SECTION("a payload with a good checksum and every possible length is a miss, never a crash") {
        // Rewritten through the store so its own checksum is right: only OUR reader can refuse it.
        for (std::size_t n = 0; n < entry.payload.size(); ++n) {
            cache.write(kKind, entry.key, std::string_view(entry.payload).substr(0, n));
            INFO("cut to " << n << " of " << entry.payload.size());
            REQUIRE_FALSE(cachedSections(keyOf(1), cache).has_value());
        }
        cache.write(kKind, entry.key, entry.payload + "x"); // a byte too many
        CHECK_FALSE(cachedSections(keyOf(1), cache).has_value());
        cache.write(kKind, entry.key, entry.payload); // and the whole thing reads again
        CHECK(cachedSections(keyOf(1), cache).has_value());
    }
    SECTION("another format version") {
        std::string bad = entry.payload;
        bad[0] = static_cast<char>(bad[0] + 1); // the leading version word
        cache.write(kKind, entry.key, bad);
        CHECK_FALSE(cachedSections(keyOf(1), cache).has_value());
    }
    SECTION("an absurd count is refused, not allocated") {
        // Every 8-byte word that holds a plausible count is set to 2^62 in turn; none may crash or allocate.
        for (std::size_t at = 0; at + 8 <= entry.payload.size(); at += 1) {
            std::string bad = entry.payload;
            const std::uint64_t huge = 1ull << 62;
            std::memcpy(bad.data() + at, &huge, 8);
            cache.write(kKind, entry.key, bad);
            INFO("count word at " << at);
            const auto got = cachedSections(keyOf(1), cache);
            if (got.has_value() && got->structure.has_value()) {
                // Only a word that is data (a time, a float pair) can survive; it must not have grown a list.
                CHECK(got->structure->sections.size() == direct->sections.size());
            }
        }
    }
}

TEST_CASE("cancelling stores nothing and says so", "[music][music-e][sections]") {
    const auto track = abaTrack();
    SECTION("before detection") {
        const fs::path dir = scratch("music-e-cancel-before");
        analysis::AnalysisCache cache(dir);
        int calls = 0;
        const SectionsResult r = detectSections(track, keyOf(1), cache, [&](double, const std::string&) {
            ++calls;
            return false;
        });
        CHECK(r.cancelled);
        CHECK_FALSE(r.structure.has_value());
        CHECK_FALSE(r.fromCache);
        CHECK(calls == 1);
        CHECK(cache.stats().writes == 0);
        CHECK(filesIn(dir) == 0);
    }
    SECTION("after detection, before the store") {
        const fs::path dir = scratch("music-e-cancel-after");
        analysis::AnalysisCache cache(dir);
        int calls = 0;
        const SectionsResult r = detectSections(track, keyOf(1), cache, [&](double, const std::string&) {
            return ++calls < 2;
        });
        CHECK(r.cancelled);
        CHECK_FALSE(r.structure.has_value());
        CHECK(cache.stats().writes == 0);
        CHECK(filesIn(dir) == 0);
    }
}

TEST_CASE("progress is reported before and after detection and nowhere between", "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-progress");
    analysis::AnalysisCache cache(dir);
    std::vector<double> seen;
    const SectionsResult r = detectSections(abaTrack(), keyOf(1), cache, [&](double f, const std::string& phase) {
        CHECK_FALSE(phase.empty());
        seen.push_back(f);
        return true;
    });
    REQUIRE(r.structure.has_value());
    REQUIRE(seen.size() == 2);
    CHECK(seen.front() == 0.0);
    CHECK(seen.back() == 1.0);
}

TEST_CASE("a song with too few beats is an answer that is kept; no track is an answer that is not",
          "[music][music-e][sections]") {
    SECTION("beatless") {
        const fs::path dir = scratch("music-e-beatless");
        analysis::AnalysisCache cache(dir);
        const auto track = silentTrack();
        REQUIRE(track->beats().beatTimes.size() < 8);
        const SectionsResult first = detectSections(track, keyOf(1), cache);
        CHECK_FALSE(first.structure.has_value());
        CHECK_FALSE(first.cancelled);
        CHECK_FALSE(first.reason.empty());
        CHECK(cache.stats().writes == 1);

        const SectionsResult second = detectSections(track, keyOf(1), cache);
        CHECK_FALSE(second.structure.has_value());
        CHECK(second.fromCache);
        CHECK(second.reason == first.reason);
        const auto read = cachedSections(keyOf(1), cache);
        REQUIRE(read.has_value());
        CHECK(read->reason == first.reason);
    }
    SECTION("null and empty tracks") {
        const fs::path dir = scratch("music-e-notrack");
        analysis::AnalysisCache cache(dir);
        const SectionsResult none = detectSections(nullptr, keyOf(1), cache);
        CHECK_FALSE(none.structure.has_value());
        CHECK_FALSE(none.reason.empty());
        const SectionsResult empty =
            detectSections(std::make_shared<const analysis::AnalysisTrack>(), keyOf(1), cache);
        CHECK_FALSE(empty.structure.has_value());
        CHECK_FALSE(empty.reason.empty());
        CHECK(traffic(cache.stats()) == 0);
        CHECK(filesIn(dir) == 0);
    }
}

TEST_CASE("a zero key never touches the cache", "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-zerokey");
    analysis::AnalysisCache cache(dir);
    const auto track = abaTrack();
    const SectionsResult r = detectSections(track, Hash128{}, cache);
    REQUIRE(r.structure.has_value());
    CHECK_FALSE(r.fromCache);
    CHECK(detectSections(silentTrack(), Hash128{}, cache).reason.size() > 0);
    CHECK_FALSE(cachedSections(Hash128{}, cache).has_value());
    CHECK(traffic(cache.stats()) == 0);
    CHECK(filesIn(dir) == 0);
}

TEST_CASE("two threads asking for the same song at once both get the right answer", "[music][music-e][sections]") {
    const fs::path dir = scratch("music-e-threads");
    analysis::AnalysisCache cache(dir);
    const auto track = abaTrack();
    const auto direct = analysis::detectStructure(*track);
    REQUIRE(direct.has_value());
    SectionsResult a;
    SectionsResult b;
    std::thread ta([&] { a = detectSections(track, keyOf(1), cache); });
    std::thread tb([&] { b = detectSections(track, keyOf(1), cache); });
    ta.join();
    tb.join();
    REQUIRE(a.structure.has_value());
    REQUIRE(b.structure.has_value());
    checkSame(*a.structure, *direct);
    checkSame(*b.structure, *direct);
    // And what is left on disk reads back whole.
    const auto read = cachedSections(keyOf(1), cache);
    REQUIRE(read.has_value());
    REQUIRE(read->structure.has_value());
    checkSame(*read->structure, *direct);
}

TEST_CASE("sectionsFor reads the timeline, then the structure, then the found result", "[music][music-e][sections]") {
    SECTION("nothing anywhere") {
        const seq::Sequence empty;
        const SectionsForReader none = sectionsFor(empty, std::nullopt);
        CHECK(none.from == "none");
        CHECK(none.sections.empty());
        CHECK_FALSE(none.reason.empty());

        SectionsResult noBeats;
        noBeats.reason = "this song has no beats to cut sections on";
        const SectionsForReader why = sectionsFor(empty, noBeats);
        CHECK(why.from == "none");
        CHECK(why.reason == noBeats.reason);
    }
    SECTION("the timeline wins over a structure and a found result") {
        seq::Sequence s = timelineOnly();
        s.structure.sections = {structureSection(analysis::SectionFunction::Verse, 0.0, 99.0)};
        SectionsResult found;
        found.structure = analysis::SongStructure{};
        found.structure->sections = {structureSection(analysis::SectionFunction::Drop, 0.0, 77.0)};
        const SectionsForReader r = sectionsFor(s, found);
        CHECK(r.from == "sectionTimeline");
        REQUIRE(r.sections.size() == 2);
        CHECK(r.sections[0].id == "s1");
        CHECK(r.sections[1].id == "s2");
        CHECK(r.sections[1].label == "chorus");
        CHECK(r.sections[1].start == 10.0);
        CHECK(r.sections[1].end == 30.0);
        CHECK(r.sections[1].kind == ValueKind::Estimated);
        REQUIRE(r.sections[1].confidence.has_value());
        CHECK(*r.sections[1].confidence == 0.6f);
        REQUIRE(r.sections[1].startConfidence.has_value());
        CHECK(*r.sections[1].startConfidence == 0.8f);
    }
    SECTION("an empty timeline with a non-empty structure reads the structure") {
        seq::Sequence s;
        REQUIRE(s.sectionTimeline.sections.empty());
        s.structure.sections = {structureSection(analysis::SectionFunction::Intro, 0.0, 12.0),
                                structureSection(analysis::SectionFunction::Chorus, 12.0, 40.0)};
        SectionsResult found;
        found.structure = analysis::SongStructure{};
        found.structure->sections = {structureSection(analysis::SectionFunction::Drop, 0.0, 77.0)};
        const SectionsForReader r = sectionsFor(s, found);
        CHECK(r.from == "structure");
        REQUIRE(r.sections.size() == 2);
        CHECK(r.sections[0].label == analysis::sectionFunctionName(analysis::SectionFunction::Intro));
        CHECK(r.sections[1].end == 40.0);
        CHECK(r.sections[0].kind == ValueKind::Estimated);
    }
    SECTION("the found result is the last resort, in time order with ids from s1") {
        seq::Sequence s;
        SectionsResult found;
        found.structure = analysis::SongStructure{};
        found.structure->sections = {structureSection(analysis::SectionFunction::Chorus, 20.0, 40.0),
                                     structureSection(analysis::SectionFunction::Intro, 0.0, 20.0)};
        const SectionsForReader r = sectionsFor(s, found);
        CHECK(r.from == "analysis");
        REQUIRE(r.sections.size() == 2);
        CHECK(r.sections[0].id == "s1");
        CHECK(r.sections[0].start == 0.0);
        CHECK(r.sections[1].id == "s2");
        CHECK(r.sections[1].start == 20.0);
    }
    SECTION("a found result with no structure and an empty one are both none") {
        const seq::Sequence s;
        SectionsResult found;
        found.structure = analysis::SongStructure{};
        const SectionsForReader r = sectionsFor(s, found);
        CHECK(r.from == "none");
        CHECK_FALSE(r.reason.empty());
    }
}

TEST_CASE("a person's edit survives and is stated, not estimated", "[music][music-e][sections]") {
    SECTION("a timeline section a person labelled") {
        seq::Sequence s = timelineOnly();
        s.sectionTimeline.sections[1].label = "My Hook";
        s.sectionTimeline.sections[1].edited = song::SectionField::Label;
        s.sectionTimeline.sections[0].authored = true;
        SectionsResult found;
        found.structure = analysis::SongStructure{};
        found.structure->sections = {structureSection(analysis::SectionFunction::Verse, 0.0, 30.0)};
        const SectionsForReader r = sectionsFor(s, found);
        REQUIRE(r.from == "sectionTimeline");
        REQUIRE(r.sections.size() == 2);
        for (const SectionInput& in : r.sections) {
            CHECK(in.kind == ValueKind::Stated);
            CHECK_FALSE(in.confidence.has_value());
            CHECK_FALSE(in.startConfidence.has_value());
        }
        CHECK(r.sections[1].label == "My Hook"); // the person's label, not "chorus"
    }
    SECTION("a structure section a person refined or made") {
        seq::Sequence s;
        s.structure.sections = {structureSection(analysis::SectionFunction::Intro, 0.0, 10.0),
                                structureSection(analysis::SectionFunction::Verse, 10.0, 20.0,
                                                 analysis::SectionOrigin::Refined),
                                structureSection(analysis::SectionFunction::Chorus, 20.0, 30.0,
                                                 analysis::SectionOrigin::Authored)};
        s.structure.sections[1].label = "Walk-in";
        const SectionsForReader r = sectionsFor(s, std::nullopt);
        REQUIRE(r.from == "structure");
        REQUIRE(r.sections.size() == 3);
        CHECK(r.sections[0].kind == ValueKind::Estimated);
        CHECK(r.sections[0].confidence.has_value());
        CHECK(r.sections[1].kind == ValueKind::Stated);
        CHECK_FALSE(r.sections[1].confidence.has_value());
        CHECK(r.sections[1].label == "Walk-in");
        CHECK(r.sections[2].kind == ValueKind::Stated);
        CHECK(r.sections[2].label == analysis::sectionFunctionName(analysis::SectionFunction::Chorus));
    }
}
