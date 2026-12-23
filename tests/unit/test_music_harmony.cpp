// ADR-3200 package G: chroma and key.
//
// Hand-made tracks with known keys: triads with a few partials and a bass root, so the answer is known by construction.
// What these tests hold to: the stored 2048-point spectra cannot separate two semitones in the bass and the chroma pass
// can; a drum pattern does not move the key; noise and a chromatic wash are "no clear key", not a guess; a section gets
// its own key; the tuning of the music is removed; the answer names the relative and parallel keys; the chroma track
// survives the analysis cache and refuses damage. The last cases run on the Music Lab's generated songs when
// AVGEN_MUSIC_LAB_SONGS names their folder, and are skipped (with the reason) when not.

#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"
#include "audio/audio_file.hpp"
#include "music/harmony.hpp"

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

double hzOf(double midi, double cents = 0.0) { return 440.0 * std::pow(2.0, (midi - 69.0 + cents / 100.0) / 12.0); }

void ensure(Mono& m, double seconds) {
    const auto n = static_cast<std::size_t>(seconds * kRate);
    if (m.size() < n) {
        m.resize(n, 0.0f);
    }
}

// One sustained note with a 20 ms fade at each end and five decaying partials.
void note(Mono& m, double t0, double seconds, double midi, float amp, double cents = 0.0) {
    ensure(m, t0 + seconds);
    const double hz = hzOf(midi, cents);
    const auto first = static_cast<std::size_t>(t0 * kRate);
    const auto count = static_cast<std::size_t>(seconds * kRate);
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        const double fade = std::min({1.0, x / 0.02, (seconds - x) / 0.02});
        double v = 0.0;
        for (int p = 1; p <= 5; ++p) {
            v += std::sin(2.0 * std::numbers::pi * hz * p * x) / p;
        }
        m[first + i] += amp * static_cast<float>(fade * v);
    }
}

// A chord of three notes over a bass root two octaves under the chord's root.
void chord(Mono& m, double t0, double seconds, int rootMidi, bool minor, double cents = 0.0, float amp = 0.08f) {
    note(m, t0, seconds, rootMidi - 24, amp * 1.5f, cents);
    note(m, t0, seconds, rootMidi, amp, cents);
    note(m, t0, seconds, rootMidi + (minor ? 3 : 4), amp, cents);
    note(m, t0, seconds, rootMidi + 7, amp, cents);
}

// I vi IV V in `tonicMidi` major (C3 = 48), each chord two seconds.
void progressionMajor(Mono& m, double t0, double seconds, int tonicMidi, double cents = 0.0) {
    const int degrees[4][2] = {{0, 0}, {9, 1}, {5, 0}, {7, 0}};
    for (double t = 0.0; t < seconds - 1e-9; t += 2.0) {
        const auto& d = degrees[static_cast<std::size_t>(t / 2.0) % 4];
        chord(m, t0 + t, 2.0, tonicMidi + d[0], d[1] != 0, cents);
    }
}

// i VI V i in `tonicMidi` minor (A minor: Am F E Am): the V is major, so it carries the raised seventh that tells the
// minor key from the major key its other chords also fit.
void progressionMinor(Mono& m, double t0, double seconds, int tonicMidi) {
    const int degrees[4][2] = {{0, 1}, {8, 0}, {7, 0}, {0, 1}};
    for (double t = 0.0; t < seconds - 1e-9; t += 2.0) {
        const auto& d = degrees[static_cast<std::size_t>(t / 2.0) % 4];
        chord(m, t0 + t, 2.0, tonicMidi + d[0], d[1] != 0);
    }
}

std::uint32_t lcg(std::uint32_t& x) {
    x = x * 1664525u + 1013904223u;
    return x;
}

// A drum machine: a 55 Hz thump and a noise burst on every beat, a noise hat on every offbeat. Loud on purpose.
void drums(Mono& m, double seconds, double bpm, float amp) {
    ensure(m, seconds);
    std::uint32_t seed = 7;
    const double beat = 60.0 / bpm;
    for (double t = 0.0; t < seconds - 0.2; t += beat) {
        const auto first = static_cast<std::size_t>(t * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.15 * kRate); ++i) {
            const double x = static_cast<double>(i) / kRate;
            const double noise = static_cast<double>(lcg(seed) >> 8) / (1 << 24) * 2.0 - 1.0;
            m[first + i] += amp * static_cast<float>(std::exp(-x * 30.0) * std::sin(2.0 * std::numbers::pi * 55.0 * x) +
                                                     0.5 * std::exp(-x * 40.0) * noise);
        }
        const auto off = static_cast<std::size_t>((t + 0.5 * beat) * kRate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.05 * kRate) && off + i < m.size(); ++i) {
            const double x = static_cast<double>(i) / kRate;
            const double noise = static_cast<double>(lcg(seed) >> 8) / (1 << 24) * 2.0 - 1.0;
            m[off + i] += 0.6f * amp * static_cast<float>(std::exp(-x * 80.0) * noise);
        }
    }
}

ChromaTrack chromaOf(const Mono& m) { return computeChroma(m, kRate); }

SongInput songOf(double seconds, std::vector<SectionInput> sections = {}) {
    SongInput s;
    s.durationSeconds = seconds;
    s.sections = std::move(sections);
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

double cosine(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (std::size_t i = 0; i < 12; ++i) {
        dot += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    return dot / std::sqrt(na * nb + 1e-30);
}

std::array<float, 12> meanChroma(const ChromaTrack& t) {
    std::array<float, 12> out{};
    for (const auto& f : t.frames) {
        for (std::size_t i = 0; i < 12; ++i) {
            out[i] += f[i];
        }
    }
    return out;
}

} // namespace

TEST_CASE("chroma: the stored 2048-point spectra cannot tell C3 from C#3; the chroma pass can",
          "[music][music-g][harmony][chroma]") {
    // This is the measurement behind the decision to compute chroma from the audio in a pass of its own: a bin is 23 Hz,
    // the two notes are 7.8 Hz apart, so the analysis's own chromagram reads both as nearly one vector.
    Mono c3, cs3;
    note(c3, 0.0, 8.0, 48.0, 0.3f);
    note(cs3, 0.0, 8.0, 49.0, 0.3f);
    const auto stored = [&](const Mono& m) {
        const auto file = audio::AudioFile::fromInterleaved(m, 1, kRate);
        const auto track = analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{});
        const auto chroma = analysis::chromagram(track);
        std::array<float, 12> sum{};
        for (const auto& f : chroma) {
            for (std::size_t i = 0; i < 12; ++i) {
                sum[i] += f[i];
            }
        }
        return sum;
    };
    const double storedSimilarity = cosine(stored(c3), stored(cs3));
    const double newSimilarity = cosine(meanChroma(chromaOf(c3)), meanChroma(chromaOf(cs3)));
    INFO("stored " << storedSimilarity << ", new " << newSimilarity);
    CHECK(storedSimilarity > 0.8);
    CHECK(newSimilarity < 0.4);
}

TEST_CASE("key: a major progression with a bass is found, with its relative and parallel keys named",
          "[music][music-g][harmony][key]") {
    Mono m;
    progressionMajor(m, 0.0, 40.0, 48); // C
    const auto chroma = chromaOf(m);
    REQUIRE(chroma.frames.size() == 80);
    const auto e = estimateKey(chroma, {0.0, 40.0});
    REQUIRE(e.key.has_value());
    CHECK(e.verdict == "C major");
    CHECK(e.key->tonic == 0);
    CHECK_FALSE(e.key->minor);
    REQUIRE(e.provenance.confidence.has_value());
    CHECK(*e.provenance.confidence > 0.5f);
    CHECK(e.provenance.kind == ValueKind::Estimated);
    CHECK_FALSE(e.provenance.basis.empty());
    const auto alt = [&](const std::string& rel) {
        return std::find_if(e.alternatives.begin(), e.alternatives.end(), [&](const KeyAlternative& a) { return a.relation == rel; });
    };
    REQUIRE(alt("relative") != e.alternatives.end());
    CHECK(alt("relative")->key.name() == "A minor");
    REQUIRE(alt("parallel") != e.alternatives.end());
    CHECK(alt("parallel")->key.name() == "C minor");
}

TEST_CASE("key: a minor progression, and the same song a fifth higher, are found",
          "[music][music-g][harmony][key]") {
    {
        const KeyConfig config;
        Mono a, e;
        progressionMinor(a, 0.0, 40.0, 57); // A minor
        progressionMinor(e, 0.0, 40.0, 52); // E minor
        const auto ka = estimateKey(chromaOf(a), {0.0, 40.0}, config);
        const auto ke = estimateKey(chromaOf(e), {0.0, 40.0}, config);
        REQUIRE(ka.key.has_value());
        REQUIRE(ke.key.has_value());
        CHECK(ka.verdict == "A minor");
        CHECK(ke.verdict == "E minor");
    }
}

TEST_CASE("key: drums do not move it, and drums alone are not a key", "[music][music-g][harmony][key][drums]") {
    Mono m;
    progressionMajor(m, 0.0, 40.0, 50); // D major
    drums(m, 40.0, 124.0, 0.5f);
    const auto withDrums = estimateKey(chromaOf(m), {0.0, 40.0});
    REQUIRE(withDrums.key.has_value());
    CHECK(withDrums.verdict == "D major");

    Mono onlyDrums;
    drums(onlyDrums, 40.0, 124.0, 0.5f);
    const auto none = estimateKey(chromaOf(onlyDrums), {0.0, 40.0});
    INFO("drums alone read as " << none.verdict);
    CHECK_FALSE(none.key.has_value());
    CHECK(none.verdict == "no clear key");
}

TEST_CASE("key: noise and silence are 'no clear key', and say why; a chromatic wash is a key with little confidence",
          "[music][music-g][harmony][key][atonal]") {
    SECTION("every pitch class in turn, equally often") {
        Mono m;
        for (int i = 0; i < 120; ++i) {
            note(m, i * 0.5, 0.5, 48.0 + (i * 5) % 12, 0.1f); // a cycle through the twelve, no key emphasised
        }
        const auto e = estimateKey(chromaOf(m), {0.0, 60.0});
        // There are notes, so there is an answer; how little it means is in the confidence and the listed alternatives.
        REQUIRE(e.key.has_value());
        REQUIRE(e.provenance.confidence.has_value());
        CHECK(*e.provenance.confidence < 0.35f);
        CHECK(e.alternatives.size() >= 2);
    }
    SECTION("white noise") {
        Mono m(kRate * 30);
        std::uint32_t seed = 3;
        for (float& v : m) {
            v = 0.2f * (static_cast<float>(lcg(seed) >> 8) / (1 << 24) * 2.0f - 1.0f);
        }
        CHECK_FALSE(estimateKey(chromaOf(m), {0.0, 30.0}).key.has_value());
    }
    SECTION("silence") {
        Mono m(kRate * 10, 0.0f);
        const auto e = estimateKey(chromaOf(m), {0.0, 10.0});
        CHECK_FALSE(e.key.has_value());
        CHECK(e.provenance.basis.front().find("no pitched sound") != std::string::npos);
    }
}

TEST_CASE("key: each section gets its own, the whole gets the one it spends longer in, and a short one is named",
          "[music][music-g][harmony][key][sections]") {
    Mono m;
    progressionMajor(m, 0.0, 30.0, 48);   // C for 30 s
    progressionMajor(m, 30.0, 20.0, 51);  // E-flat for 20 s
    progressionMajor(m, 50.0, 2.0, 48);   // C again, two seconds
    const auto chroma = chromaOf(m);
    const auto song = songOf(52.0, {section("s1", 0.0, 30.0), section("s2", 30.0, 50.0), section("s3", 50.0, 52.0)});
    const auto keys = findKeys(song, chroma);
    CHECK(keys.whole.verdict == "C major");
    REQUIRE(keys.sections.size() == 2);
    CHECK(keys.sections[0].sectionId == "s1");
    CHECK(keys.sections[0].key.verdict == "C major");
    CHECK(keys.sections[1].sectionId == "s2");
    CHECK(keys.sections[1].key.verdict == "D# major");
    REQUIRE(keys.unavailable.size() == 1);
    CHECK(keys.unavailable[0].what == "sections.s3.key");
}

TEST_CASE("chroma: the tuning of the music is found and removed", "[music][music-g][harmony][tuning]") {
    Mono flat, sharp;
    progressionMajor(flat, 0.0, 40.0, 48);
    progressionMajor(sharp, 0.0, 40.0, 48, 35.0); // 35 cents sharp, a third of the way to C#
    const auto a = chromaOf(flat);
    const auto b = chromaOf(sharp);
    CHECK_THAT(a.tuningCents, WithinAbs(0.0, 21.0));
    CHECK_THAT(b.tuningCents, WithinAbs(35.0, 21.0));
    const auto e = estimateKey(b, {0.0, 40.0});
    REQUIRE(e.key.has_value());
    CHECK(e.verdict == "C major");
    // With the tuning removed, the two read as nearly the same profile.
    CHECK(cosine(meanChroma(a), meanChroma(b)) > 0.95);
}

TEST_CASE("harmony: which stems are heard, and several sources heard as one", "[music][music-g][harmony][stems]") {
    SongInput song;
    const auto stem = [](const std::string& key, audio::SourceRole role, bool track) {
        StemInput s;
        s.key = key;
        s.role = role;
        if (track) {
            s.track = std::make_shared<const analysis::StemTrack>();
        }
        return s;
    };
    SECTION("roles not known: the mix") {
        song.stems = {stem("a", audio::SourceRole::Other, true), stem("b", audio::SourceRole::Other, true)};
        CHECK(harmonicStemKeys(song).empty());
    }
    SECTION("roles known: everything but the drums, and not a stem that failed") {
        song.stems = {stem("kick", audio::SourceRole::Drums, true), stem("bass", audio::SourceRole::Bass, true),
                      stem("pad", audio::SourceRole::Synth, true), stem("gone", audio::SourceRole::Synth, false)};
        const auto keys = harmonicStemKeys(song);
        REQUIRE(keys.size() == 2);
        CHECK(keys[0] == "bass");
        CHECK(keys[1] == "pad");
    }
    SECTION("no stems") { CHECK(harmonicStemKeys(song).empty()); }
    SECTION("a bass and a pad together are the key of both") {
        Mono bass, pad;
        for (double t = 0.0; t < 40.0; t += 2.0) {
            const int roots[4] = {0, 9, 5, 7};
            const int r = roots[static_cast<std::size_t>(t / 2.0) % 4];
            note(bass, t, 2.0, 36.0 + r, 0.2f);
            note(pad, t, 2.0, 60.0 + r, 0.05f);
            note(pad, t, 2.0, 64.0 + r + (r == 9 ? -1 : 0), 0.05f);
            note(pad, t, 2.0, 67.0 + r, 0.05f);
        }
        const auto merged = mergeChroma({chromaOf(bass), chromaOf(pad)}, "stems: bass, pad");
        CHECK(merged.source == "stems: bass, pad");
        const auto e = estimateKey(merged, {0.0, 40.0});
        REQUIRE(e.key.has_value());
        CHECK(e.verdict == "C major");
    }
}

TEST_CASE("chroma: the small track survives the analysis cache and refuses damage", "[music][music-g][harmony][cache]") {
    Mono m;
    progressionMajor(m, 0.0, 20.0, 48);
    const auto track = chromaOf(m);
    const std::string bytes = serialiseChroma(track);
    CHECK(bytes.size() < 4 * 13 * 4 * 50); // a few kilobytes for twenty seconds
    const auto back = deserialiseChroma(bytes);
    REQUIRE(back.has_value());
    CHECK(*back == track);
    CHECK_FALSE(deserialiseChroma(bytes.substr(0, bytes.size() - 5)).has_value());
    CHECK_FALSE(deserialiseChroma(bytes + "x").has_value());
    CHECK_FALSE(deserialiseChroma("").has_value());
    std::string bad = bytes;
    bad[0] = static_cast<char>(bad[0] + 1); // another version
    CHECK_FALSE(deserialiseChroma(bad).has_value());

    const fs::path dir = fs::temp_directory_path() / "avgen-music-g-chroma-cache";
    fs::remove_all(dir);
    analysis::AnalysisCache cache(dir);
    Hash128 key;
    key.lo = 11;
    key.hi = 22;
    CHECK_FALSE(cachedChroma(key, "mix", cache).has_value());
    storeChroma(key, "mix", cache, track);
    const auto stored = cachedChroma(key, "mix", cache);
    REQUIRE(stored.has_value());
    CHECK(*stored == track);
    CHECK_FALSE(cachedChroma(key, "stems: a", cache).has_value()); // what was heard is part of the key
    ChromaConfig other;
    other.octaves = 3;
    CHECK_FALSE(cachedChroma(key, "mix", cache, other).has_value()); // so is the config
    CHECK_FALSE(cachedChroma(Hash128{}, "mix", cache).has_value());  // no key, no cache
    fs::remove_all(dir);
}

TEST_CASE("chroma: nothing to hear gives nothing", "[music][music-g][harmony][chroma]") {
    CHECK(computeChroma(Mono{}, kRate).frames.empty());
    CHECK(computeChroma(Mono(100, 0.1f), kRate).frames.empty());
    CHECK(computeChroma(Mono(kRate, 0.1f), 100).frames.empty()); // a nonsense sample rate
}

// ---- the lab's generated songs -------------------------------------------------------------------------------------

namespace {

const char* labSongs() { return std::getenv("AVGEN_MUSIC_LAB_SONGS"); }

struct LabKey {
    int tonic;
    bool minor;
};

LabKey truthKeyAt(const nlohmann::json& truth, double t) {
    static const std::vector<std::string> names{"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    for (const auto& k : truth["keys"]) {
        if (k["start"].get<double>() <= t && t < k["end"].get<double>()) {
            const auto it = std::find(names.begin(), names.end(), k["tonic"].get<std::string>());
            return {static_cast<int>(it - names.begin()), k["mode"].get<std::string>() == "minor"};
        }
    }
    return {-1, false};
}

} // namespace

TEST_CASE("lab: the generated songs' keys, from the mix, section by section", "[music][music-g][harmony][lab]") {
    if (labSongs() == nullptr) {
        SKIP("AVGEN_MUSIC_LAB_SONGS is not set: the Music Lab's generated songs are not on this machine");
    }
    // g5 changes key at 55.6 s and g8 at 40 s, g7 is G major, g1 is A minor. g2's pad changes key every 20 s (its truth names five).
    for (const char* id : {"g1-house", "g5-ramp", "g7-two-choruses", "g8-traps"}) {
        INFO(id);
        const fs::path dir = fs::path(labSongs()) / id;
        std::ifstream in(dir / "truth.json");
        REQUIRE(in.good());
        const auto truth = nlohmann::json::parse(in);
        auto file = audio::AudioFile::load(dir / truth["audio"]["mix"].get<std::string>());
        REQUIRE(file.has_value());
        const auto chroma = computeChroma(*file);
        std::vector<SectionInput> secs;
        int n = 0;
        for (const auto& k : truth["keys"]) {
            secs.push_back(section("s" + std::to_string(++n), k["start"].get<double>(), k["end"].get<double>()));
        }
        const auto keys = findKeys(songOf(file->durationSeconds(), secs), chroma);
        for (const auto& s : keys.sections) {
            const auto want = truthKeyAt(truth, secs[static_cast<std::size_t>(std::stoi(s.sectionId.substr(1)) - 1)].start + 0.1);
            INFO(s.sectionId << " read as " << s.key.verdict);
            REQUIRE(s.key.key.has_value());
            // The relative key shares every pitch class, so a section may honestly read as it; the true key must then be
            // among the stated alternatives.
            const bool exact = s.key.key->tonic == want.tonic && s.key.key->minor == want.minor;
            const bool listed = std::any_of(s.key.alternatives.begin(), s.key.alternatives.end(),
                                            [&](const KeyAlternative& a) { return a.key.tonic == want.tonic && a.key.minor == want.minor; });
            CHECK((exact || listed));
            // g5 and g8 change key part-way: the section after the change must read the new key itself, not a relative.
            if ((std::string(id) == "g5-ramp" || std::string(id) == "g8-traps") && s.sectionId == "s2") {
                CHECK(exact);
            }
        }
    }
}

TEST_CASE("chroma: progress is reported, and stopping it gives an empty track and not a half-made one",
          "[music][music-g][chroma][progress]") {
    Mono m;
    progressionMajor(m, 0.0, 8.0, 48);
    std::vector<double> seen;
    const ChromaTrack whole = computeChroma(m, kRate, {}, [&](double f) {
        seen.push_back(f);
        return true;
    });
    CHECK_FALSE(whole.frames.empty());
    CHECK(seen.size() >= 2);
    CHECK(std::is_sorted(seen.begin(), seen.end()));
    CHECK(seen.front() >= 0.0);
    CHECK(seen.back() < 1.0);
    // The same answer with no callback at all.
    CHECK(computeChroma(m, kRate) == whole);

    const ChromaTrack stopped = computeChroma(m, kRate, {}, [](double) { return false; });
    CHECK(stopped.frames.empty());
}
