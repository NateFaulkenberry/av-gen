// ADR-3200 package G: the standard loudness measure.
//
// The reference signals are the ones EBU Tech 3341 (meters) and Tech 3342 (range) describe, synthesised here: a 1 kHz
// sine, stereo, at a stated level. Each case states the number the standard gives and the tolerance it allows.

#include "analysis/analysis_cache.hpp"
#include "music/loudness.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <numbers>
#include <vector>

using namespace avgen;
using namespace avgen::music;
using Catch::Matchers::WithinAbs;

namespace {

constexpr std::uint32_t kRate = 48000;

// Appends `seconds` of a sine whose PEAK is `peakDbfs`, on each of `channels`.
void tone(std::vector<float>& out, std::uint32_t channels, double seconds, double peakDbfs, double hz = 1000.0,
          double phase = 0.0, std::uint32_t rate = kRate) {
    const double amp = std::pow(10.0, peakDbfs / 20.0);
    const auto n = static_cast<std::size_t>(seconds * rate);
    const std::size_t first = out.size() / channels;
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(first + i) / rate;
        const auto v = static_cast<float>(amp * std::sin(2.0 * std::numbers::pi * hz * t + phase));
        for (std::uint32_t c = 0; c < channels; ++c) {
            out.push_back(v);
        }
    }
}

} // namespace

TEST_CASE("loudness: a 1 kHz stereo sine at -23 dBFS reads -23.0 LUFS (Tech 3341 case 1)", "[music][music-g][loudness]") {
    std::vector<float> pcm;
    tone(pcm, 2, 20.0, -23.0);
    const auto r = measureLoudness(pcm, 2, kRate);
    REQUIRE(r.has_value());
    REQUIRE(r->integratedLufs.has_value());
    CHECK_THAT(*r->integratedLufs, WithinAbs(-23.0, 0.1));
    REQUIRE(r->shortTermMaxLufs.has_value());
    CHECK_THAT(*r->shortTermMaxLufs, WithinAbs(-23.0, 0.1));
    CHECK(r->provenance.kind == ValueKind::Measured);
    CHECK_THAT(r->durationSeconds, WithinAbs(20.0, 1e-6));
}

TEST_CASE("loudness: the same sine at -33 dBFS reads -33.0 LUFS (Tech 3341 case 2)", "[music][music-g][loudness]") {
    std::vector<float> pcm;
    tone(pcm, 2, 20.0, -33.0);
    const auto r = measureLoudness(pcm, 2, kRate);
    REQUIRE(r.has_value());
    REQUIRE(r->integratedLufs.has_value());
    CHECK_THAT(*r->integratedLufs, WithinAbs(-33.0, 0.1));
}

TEST_CASE("loudness: a quiet passage either side of a loud one is gated away (Tech 3341 case 3 and 4)",
          "[music][music-g][loudness]") {
    SECTION("relative gate: 10 s at -36, 60 s at -23, 10 s at -36 reads -23.0") {
        // The quiet ends are more than 10 LU under the whole's ungated mean (-24.2), so the gate drops them.
        std::vector<float> pcm;
        tone(pcm, 2, 10.0, -36.0);
        tone(pcm, 2, 60.0, -23.0);
        tone(pcm, 2, 10.0, -36.0);
        const auto r = measureLoudness(pcm, 2, kRate);
        REQUIRE(r.has_value());
        REQUIRE(r->integratedLufs.has_value());
        CHECK_THAT(*r->integratedLufs, WithinAbs(-23.0, 0.1));
        // The short-term maximum is the loud passage's, not the whole's.
        REQUIRE(r->shortTermMaxLufs.has_value());
        CHECK_THAT(*r->shortTermMaxLufs, WithinAbs(-23.0, 0.2));
    }
    SECTION("absolute gate: 20 s at -72.5, 20 s at -62.5, 20 s at -72.5 reads -62.5") {
        std::vector<float> pcm;
        tone(pcm, 2, 20.0, -72.5);
        tone(pcm, 2, 20.0, -62.5);
        tone(pcm, 2, 20.0, -72.5);
        const auto r = measureLoudness(pcm, 2, kRate);
        REQUIRE(r.has_value());
        REQUIRE(r->integratedLufs.has_value());
        CHECK_THAT(*r->integratedLufs, WithinAbs(-62.5, 0.1));
    }
}

TEST_CASE("loudness: 20 s at -20 then 20 s at -30 has a range of 10 LU (Tech 3342 case 1)",
          "[music][music-g][loudness][range]") {
    std::vector<float> pcm;
    tone(pcm, 2, 20.0, -20.0);
    tone(pcm, 2, 20.0, -30.0);
    const auto r = measureLoudness(pcm, 2, kRate);
    REQUIRE(r.has_value());
    REQUIRE(r->rangeLu.has_value());
    CHECK_THAT(*r->rangeLu, WithinAbs(10.0, 1.0)); // the standard allows 1 LU
    // A steady tone has no range at all.
    std::vector<float> steady;
    tone(steady, 2, 20.0, -23.0);
    const auto s = measureLoudness(steady, 2, kRate);
    REQUIRE(s.has_value());
    REQUIRE(s->rangeLu.has_value());
    CHECK(*s->rangeLu < 0.2);
}

TEST_CASE("loudness: true peak sees between the samples; mono counts on both speakers", "[music][music-g][loudness]") {
    SECTION("a sine at a quarter of the sample rate, 45 degrees in, has samples at 0.707 of a 0 dBFS peak") {
        std::vector<float> pcm;
        tone(pcm, 2, 5.0, 0.0, kRate / 4.0, std::numbers::pi / 4.0);
        float samplePeak = 0.0f;
        for (const float v : pcm) {
            samplePeak = std::max(samplePeak, std::fabs(v));
        }
        REQUIRE(samplePeak < 0.71f); // the sample peak is -3 dBFS ...
        const auto r = measureLoudness(pcm, 2, kRate);
        REQUIRE(r.has_value());
        REQUIRE(r->truePeakDbtp.has_value());
        CHECK_THAT(*r->truePeakDbtp, WithinAbs(0.0, 0.3)); // ... the true peak is the wave's own
    }
    SECTION("one channel reads the same as the same signal on two") {
        std::vector<float> mono, stereo;
        tone(mono, 1, 10.0, -23.0);
        tone(stereo, 2, 10.0, -23.0);
        const auto a = measureLoudness(mono, 1, kRate);
        const auto b = measureLoudness(stereo, 2, kRate);
        REQUIRE((a.has_value() && b.has_value()));
        CHECK_THAT(*a->integratedLufs, WithinAbs(*b->integratedLufs, 0.05));
    }
}

TEST_CASE("loudness: what cannot be measured is absent and named, never 0", "[music][music-g][loudness]") {
    SECTION("silence") {
        const std::vector<float> pcm(2 * kRate * 5, 0.0f);
        const auto r = measureLoudness(pcm, 2, kRate);
        REQUIRE(r.has_value());
        CHECK_FALSE(r->integratedLufs.has_value());
        CHECK_FALSE(r->truePeakDbtp.has_value());
        CHECK_FALSE(r->unavailable.empty());
    }
    SECTION("two seconds is long enough for an integrated value and too short for short-term and range") {
        std::vector<float> pcm;
        tone(pcm, 2, 2.0, -23.0);
        const auto r = measureLoudness(pcm, 2, kRate);
        REQUIRE(r.has_value());
        CHECK(r->integratedLufs.has_value());
        CHECK_FALSE(r->shortTermMaxLufs.has_value());
        CHECK_FALSE(r->rangeLu.has_value());
    }
    SECTION("refusals say what was wrong") {
        const std::vector<float> pcm(100, 0.1f);
        CHECK_FALSE(measureLoudness({}, 2, kRate).has_value());
        CHECK_FALSE(measureLoudness(pcm, 0, kRate).has_value());
        CHECK_FALSE(measureLoudness(pcm, 7, kRate).has_value());
        CHECK_FALSE(measureLoudness(pcm, 2, 0).has_value());
    }
    SECTION("a stop request ends the work") {
        std::vector<float> pcm;
        tone(pcm, 2, 20.0, -23.0);
        const auto r = measureLoudness(pcm, 2, kRate, [](double) { return false; });
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("cancelled") != std::string::npos);
    }
}

TEST_CASE("loudness: the cached form returns the same numbers, and a damaged or other-version entry is a miss",
          "[music][music-g][loudness][cache]") {
    std::vector<float> pcm;
    tone(pcm, 2, 5.0, -23.0);
    const auto r = measureLoudness(pcm, 2, kRate);
    REQUIRE(r.has_value());
    const std::string bytes = serialiseLoudness(*r);
    const auto back = deserialiseLoudness(bytes);
    REQUIRE(back.has_value());
    CHECK(back->integratedLufs == r->integratedLufs);
    CHECK(back->shortTermMaxLufs == r->shortTermMaxLufs);
    CHECK(back->rangeLu == r->rangeLu);
    CHECK(back->truePeakDbtp == r->truePeakDbtp);
    CHECK(back->durationSeconds == r->durationSeconds);
    CHECK(back->provenance.source == r->provenance.source);
    CHECK(back->unavailable.size() == r->unavailable.size());

    // A short clip has absent values; they stay absent, never 0.
    std::vector<float> shortPcm;
    tone(shortPcm, 2, 2.0, -23.0);
    const auto s = measureLoudness(shortPcm, 2, kRate);
    REQUIRE(s.has_value());
    const auto sBack = deserialiseLoudness(serialiseLoudness(*s));
    REQUIRE(sBack.has_value());
    CHECK_FALSE(sBack->rangeLu.has_value());
    CHECK(sBack->unavailable.size() == s->unavailable.size());

    CHECK_FALSE(deserialiseLoudness(bytes.substr(0, bytes.size() - 3)).has_value());
    std::string other = bytes;
    other[0] = static_cast<char>(other[0] + 1); // another version
    CHECK_FALSE(deserialiseLoudness(other).has_value());
    CHECK_FALSE(deserialiseLoudness(bytes + "x").has_value());
}

TEST_CASE("loudness: the cache keys on the song and the library, and no key means no cache",
          "[music][music-g][loudness][cache]") {
    const auto dir = std::filesystem::temp_directory_path() / ("avgen-loudness-cache-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    analysis::AnalysisCache cache(dir);
    std::vector<float> pcm;
    tone(pcm, 2, 5.0, -23.0);
    const auto r = measureLoudness(pcm, 2, kRate);
    REQUIRE(r.has_value());
    Hash128 a;
    a.lo = 11;
    a.hi = 22;
    Hash128 b = a;
    b.lo = 12;
    CHECK(loudnessCacheKey(a) != loudnessCacheKey(b));
    CHECK_FALSE(cachedLoudness(a, cache).has_value());
    storeLoudness(a, cache, *r);
    const auto stored = cachedLoudness(a, cache);
    REQUIRE(stored.has_value());
    CHECK(stored->integratedLufs == r->integratedLufs);
    CHECK_FALSE(cachedLoudness(b, cache).has_value());
    storeLoudness(Hash128{}, cache, *r);
    CHECK_FALSE(cachedLoudness(Hash128{}, cache).has_value());
    std::filesystem::remove_all(dir);
}
