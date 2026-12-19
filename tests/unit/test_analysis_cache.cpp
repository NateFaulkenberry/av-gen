// ADR-3071: the on-disk audio analysis cache. A hit is the analysis a fresh run gives, field for field; anything the
// analysis depends on -- the audio, a parameter, the analyzer -- changes the key; a damaged entry is a miss.

#include "analysis/analysis_cache.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "core/hash.hpp"
#include "sonic/timbre.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <new>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

fs::path scratch(const char* name) {
    const fs::path dir = testsupport::processTempDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

// Six seconds of stereo with a beat: clicks at 120 bpm, a bass line, noise, a side channel.
audio::AudioFile beatSong(float tweak = 0.0f) {
    constexpr std::uint32_t kRate = 48000;
    const std::size_t frames = kRate * 6;
    const std::vector<float> noise = testsupport::whiteNoise(frames, 1.0f, 11);
    std::vector<float> interleaved(frames * 2);
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double since = std::fmod(t, 0.5);
        const auto click = static_cast<float>(std::exp(-since * 50.0));
        const auto bass = static_cast<float>(0.3 * std::sin(2.0 * std::numbers::pi * (i / (kRate / 2) % 2 ? 55.0 : 82.4) * t));
        interleaved[i * 2] = click * noise[i] * 0.7f + bass + 0.02f * noise[(i * 7) % frames];
        interleaved[i * 2 + 1] = click * noise[i] * 0.4f + bass * 0.9f;
    }
    interleaved[1000] += tweak;
    return audio::AudioFile::fromInterleaved(interleaved, 2, kRate);
}

bool sameConfig(const analysis::AnalyzerConfig& a, const analysis::AnalyzerConfig& b) {
    analysis::ByteWriter x;
    analysis::ByteWriter y;
    analysis::keyAnalyzerConfig(x, a);
    analysis::keyAnalyzerConfig(y, b);
    return x.bytes() == y.bytes();
}

void checkSameTrack(const analysis::AnalysisTrack& got, const analysis::AnalysisTrack& fresh) {
    REQUIRE(got.frames().size() == fresh.frames().size());
    std::size_t differ = 0;
    for (std::size_t i = 0; i < fresh.frames().size(); ++i) {
        differ += got.frames()[i] == fresh.frames()[i] ? 0 : 1;
    }
    CHECK(differ == 0);
    CHECK(got.beats() == fresh.beats());
    CHECK(got.meterEstimate() == fresh.meterEstimate());
    CHECK(sameConfig(got.config(), fresh.config()));
}

void flipByte(const fs::path& file, std::uintmax_t fromEnd) {
    std::fstream f(file, std::ios::binary | std::ios::in | std::ios::out);
    const auto size = fs::file_size(file);
    f.seekg(static_cast<std::streamoff>(size - fromEnd));
    char c = 0;
    f.read(&c, 1);
    c = static_cast<char>(c ^ 0x5A);
    f.seekp(static_cast<std::streamoff>(size - fromEnd));
    f.write(&c, 1);
}

} // namespace

TEST_CASE("the content hash is the same in chunks and whole, and moves with any byte", "[adr3071][hash]") {
    std::vector<std::uint8_t> bytes(3 * (1u << 20) + 13);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::uint8_t>((i * 2654435761u) >> 13);
    }
    const Hash128 whole = fastHash128(bytes);
    CHECK(whole == fastHash128(bytes));
    const fs::path file = scratch("adr3071-hash") / "bytes.bin";
    {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    REQUIRE(fastHash128File(file).has_value());
    CHECK(*fastHash128File(file) == whole);
    auto changed = bytes;
    changed[bytes.size() / 2] ^= 1;
    CHECK_FALSE(fastHash128(changed) == whole);
    // A zero byte more is another length, so another hash.
    auto longer = bytes;
    longer.push_back(0);
    CHECK_FALSE(fastHash128(longer) == whole);
    CHECK_FALSE(fastHash128(bytes, 1) == whole);
    CHECK(whole.hex().size() == 32);
}

TEST_CASE("a record's bytes do not depend on what its padding held", "[adr3071][analysis]") {
    // The first build wrote padded structs whole: the analyzers' fingerprint took in stack garbage, so every key
    // differed from one process to the next and a reopen in a new process never hit. The same values over memory
    // that held 0x00 and over memory that held 0xFF must write the same bytes.
    const auto bytesOver = [](unsigned char fill) {
        alignas(analysis::CausalOnsets) unsigned char storage[sizeof(analysis::CausalOnsets)];
        std::memset(storage, fill, sizeof storage);
        auto* c = new (storage) analysis::CausalOnsets{};
        c->valid = true;
        c->hit = {true, false};
        c->ratio = {1.5f, 0.25f};
        analysis::ByteWriter w;
        analysis::writeCausalOnsets(w, *c);
        c->~CausalOnsets();
        return w.take();
    };
    const std::string zeros = bytesOver(0x00);
    CHECK(zeros == bytesOver(0xFF));
    CHECK(zeros.size() < sizeof(analysis::CausalOnsets)); // no padding written
    analysis::ByteReader r(zeros);
    analysis::CausalOnsets back;
    REQUIRE(analysis::readCausalOnsets(r, back));
    CHECK(r.done());
    CHECK(back.valid);
    CHECK(back.ratio[0] == 1.5f);
    // A padded type cannot be written as bytes at all: `ByteWriter::pod` rejects it at compile time.
    STATIC_REQUIRE_FALSE(analysis::kPaddingFree<analysis::StemFrame>);
    STATIC_REQUIRE_FALSE(analysis::kPaddingFree<analysis::CausalOnsets>);
    STATIC_REQUIRE(analysis::kPaddingFree<std::array<float, 3>>);
}

TEST_CASE("a cached song analysis is the fresh analysis, and any change to its inputs misses", "[adr3071][analysis]") {
    const fs::path dir = scratch("adr3071-mix");
    analysis::AnalysisCache cache(dir);
    const audio::AudioFile file = beatSong();
    const analysis::AnalyzerConfig config;
    const analysis::BeatTrackerConfig beats;
    const analysis::AnalysisTrack fresh = analysis::AnalysisTrack::analyze(file, config, beats);
    REQUIRE(fresh.frames().size() > 400);
    REQUIRE(fresh.beats().tempoBpm > 0.0f); // the probe has a beat to keep

    const analysis::CachedTrack first = analysis::analyzeTrackCached(file, config, beats, cache);
    CHECK_FALSE(first.hit);
    checkSameTrack(first.track, fresh);
    const analysis::CachedTrack second = analysis::analyzeTrackCached(file, config, beats, cache);
    CHECK(second.hit);
    CHECK(second.key == first.key);
    checkSameTrack(second.track, fresh);
    CHECK(cache.stats().hits == 1);
    CHECK(cache.stats().writes == 1);

    // One sample, one parameter of either analyzer, another beat prior: another key each.
    CHECK_FALSE(analysis::mixKey(beatSong(1e-3f), config, beats) == first.key);
    analysis::AnalyzerConfig scaled = config;
    scaled.onsetThresholdScale += 0.1f;
    CHECK_FALSE(analysis::mixKey(file, scaled, beats) == first.key);
    analysis::AnalyzerConfig renamed = config;
    renamed.bands.front().name += "x";
    CHECK_FALSE(analysis::mixKey(file, renamed, beats) == first.key);
    analysis::BeatTrackerConfig seeded = beats;
    seeded.preferredBpm = 128.0f;
    CHECK_FALSE(analysis::mixKey(file, config, seeded) == first.key);
    const analysis::CachedTrack other = analysis::analyzeTrackCached(file, scaled, beats, cache);
    CHECK_FALSE(other.hit);
    checkSameTrack(other.track, analysis::AnalysisTrack::analyze(file, scaled, beats));
}

TEST_CASE("a damaged analysis cache entry is a miss, and the analysis runs", "[adr3071][analysis]") {
    const fs::path dir = scratch("adr3071-damage");
    analysis::AnalysisCache cache(dir);
    const audio::AudioFile file = beatSong();
    const analysis::AnalysisTrack fresh = analysis::AnalysisTrack::analyze(file, {}, {});
    const analysis::CachedTrack first = analysis::analyzeTrackCached(file, {}, {}, cache);
    const fs::path entry = cache.entryPath("mix", first.key);
    REQUIRE(fs::exists(entry));

    flipByte(entry, 100); // inside the payload: the checksum disagrees
    const analysis::CachedTrack corrupt = analysis::analyzeTrackCached(file, {}, {}, cache);
    CHECK_FALSE(corrupt.hit);
    CHECK(cache.stats().rejected == 1);
    checkSameTrack(corrupt.track, fresh);

    // The miss rewrote it; a truncated copy is a miss as well.
    fs::resize_file(entry, fs::file_size(entry) / 2);
    const analysis::CachedTrack cut = analysis::analyzeTrackCached(file, {}, {}, cache);
    CHECK_FALSE(cut.hit);
    checkSameTrack(cut.track, fresh);
    CHECK(analysis::analyzeTrackCached(file, {}, {}, cache).hit);
}

TEST_CASE("a cached stem analysis is the fresh one with its file facts, keyed on the file's bytes", "[adr3071][stems]") {
    const fs::path dir = scratch("adr3071-stem");
    analysis::AnalysisCache cache(dir / "cache");
    const fs::path wav = dir / "kick.wav";
    REQUIRE(beatSong().writeWav(wav).has_value());
    analysis::StemAnalysisConfig config;
    config.hits = true;

    audio::StemFileFacts freshFacts;
    auto fresh = analysis::StemTrack::analyzeFile(wav, config, freshFacts);
    REQUIRE(fresh.has_value());

    bool hit = true;
    audio::StemFileFacts firstFacts;
    auto first = analysis::analyzeStemFileCached(wav, config, firstFacts, cache, &hit);
    REQUIRE(first.has_value());
    CHECK_FALSE(hit);
    audio::StemFileFacts facts;
    auto second = analysis::analyzeStemFileCached(wav, config, facts, cache, &hit);
    REQUIRE(second.has_value());
    CHECK(hit);
    CHECK(second->frames() == fresh->frames());
    CHECK(second->durationSeconds() == fresh->durationSeconds());
    CHECK(second->hopSeconds() == fresh->hopSeconds());
    CHECK(second->sampleRate() == fresh->sampleRate());
    CHECK(second->hits() == fresh->hits());
    CHECK(facts.sampleRate == freshFacts.sampleRate);
    CHECK(facts.channels == freshFacts.channels);
    CHECK(facts.frames == freshFacts.frames);
    CHECK(facts.peak == freshFacts.peak);
    CHECK(facts.nonFinite == freshFacts.nonFinite);
    CHECK(facts.silent == freshFacts.silent);
    CHECK(facts.format == freshFacts.format);
    CHECK(facts.probe == freshFacts.probe);

    // A trim and another tier are other analyses; another file's bytes is another key.
    const auto key = analysis::stemKey(wav, config);
    REQUIRE(key.has_value());
    analysis::StemAnalysisConfig trimmed = config;
    trimmed.gainDb = -3.0f;
    CHECK_FALSE(*analysis::stemKey(wav, trimmed) == *key);
    analysis::StemAnalysisConfig untiered = config;
    untiered.hits = false;
    CHECK_FALSE(*analysis::stemKey(wav, untiered) == *key);
    REQUIRE(beatSong(1e-3f).writeWav(wav).has_value());
    CHECK_FALSE(*analysis::stemKey(wav, config) == *key);
    auto edited = analysis::analyzeStemFileCached(wav, config, facts, cache, &hit);
    REQUIRE(edited.has_value());
    CHECK_FALSE(hit);
}

TEST_CASE("cached timbre is the fresh timbre, under the song's own key", "[adr3071][sonic][timbre]") {
    const fs::path dir = scratch("adr3071-timbre");
    analysis::AnalysisCache cache(dir);
    const audio::AudioFile file = beatSong();
    const analysis::CachedTrack track = analysis::analyzeTrackCached(file, {}, {}, cache);
    const std::vector<sonic::TimbreFeatures> fresh = sonic::analyzeTimbre(track.track);
    bool hit = true;
    const auto first = sonic::analyzeTimbreCached(track.track, track.key, {}, cache, &hit);
    CHECK_FALSE(hit);
    const auto second = sonic::analyzeTimbreCached(track.track, track.key, {}, cache, &hit);
    CHECK(hit);
    REQUIRE(second.size() == fresh.size());
    CHECK(second == first); // field for field (a memcmp would compare the struct's padding too)
    CHECK(second == fresh);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < fresh.size(); ++i) {
        differ += second[i].loudnessDb == fresh[i].loudnessDb && second[i].f0Hz == fresh[i].f0Hz &&
                          second[i].dissonance == fresh[i].dissonance && second[i].causal == fresh[i].causal
                      ? 0
                      : 1;
    }
    CHECK(differ == 0);
    sonic::TimbreConfig other;
    other.maxPeaks = 24;
    sonic::analyzeTimbreCached(track.track, track.key, other, cache, &hit);
    CHECK_FALSE(hit);
}

TEST_CASE("an analysis cache that is off analyses and writes nothing; a full one forgets its oldest", "[adr3071]") {
    analysis::AnalysisCache off{fs::path()};
    CHECK_FALSE(off.enabled());
    const analysis::CachedTrack t = analysis::analyzeTrackCached(beatSong(), {}, {}, off);
    CHECK_FALSE(t.hit);
    CHECK(t.key == Hash128{});

    const fs::path dir = scratch("adr3071-trim");
    analysis::AnalysisCache small(dir, 3000);
    const std::string payload(1000, 'x');
    for (std::uint64_t i = 1; i <= 5; ++i) {
        small.write("t", Hash128{i, 0}, payload);
        fs::last_write_time(small.entryPath("t", Hash128{i, 0}),
                            fs::file_time_type::clock::now() - std::chrono::hours(10 - static_cast<int>(i)));
    }
    small.write("t", Hash128{6, 0}, payload);
    CHECK_FALSE(fs::exists(small.entryPath("t", Hash128{1, 0})));
    CHECK(fs::exists(small.entryPath("t", Hash128{6, 0})));
    std::uintmax_t total = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        total += e.file_size();
    }
    CHECK(total <= 3000);
}

TEST_CASE("an engine that opens the same song and stems again reads their analysis, and it is the same",
          "[adr3071][engine][stems]") {
    const fs::path dir = scratch("adr3071-engine");
    REQUIRE(beatSong().writeWav(dir / "mix.wav").has_value());
    REQUIRE(beatSong(0.25f).writeWav(dir / "drums.wav").has_value());
    const auto open = [&](app::Engine& engine) {
        REQUIRE(engine.loadAudio(dir / "mix.wav").has_value());
        audio::StemSource stem;
        stem.file = dir / "drums.wav";
        stem.label = "drums";
        engine.setStems({stem});
    };
    app::Engine first{app::EngineMode::Offline};
    open(first);
    app::Engine second{app::EngineMode::Offline};
    open(second);
    REQUIRE(first.trackShared() != nullptr);
    REQUIRE(second.trackShared() != nullptr);
    checkSameTrack(*second.trackShared(), *first.trackShared());
    REQUIRE(first.stems().size() == 1);
    REQUIRE(second.stems().size() == 1);
    CHECK_FALSE(first.stems().front().fromCache);
    CHECK(second.stems().front().fromCache);
    REQUIRE(second.stems().front().track != nullptr);
    CHECK(second.stems().front().track->frames() == first.stems().front().track->frames());
    CHECK(*second.stems().front().probe == *first.stems().front().probe);
}
