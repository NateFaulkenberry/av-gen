// The stem-set check against made-up audio whose true offsets are known (ADR-1632, ADR-3205). Everything here is
// generated; no file is read. A probe at 4 kHz is the signal itself (factor 1).

#include "audio/stem_source.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <deque>
#include <random>
#include <string>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kRate = 4000;
constexpr double kPi = 3.14159265358979323846;

using Signal = std::vector<float>;

std::size_t at(double seconds) {
    return static_cast<std::size_t>(std::llround(seconds * kRate));
}

// Short noise hits on a 120 BPM grid of eighths, each with a chance of being left out and a level of its own.
Signal drums(double seconds, std::uint32_t seed) {
    std::mt19937 rng(seed);
    Signal out(at(seconds), 0.0f);
    for (double t = 0.0; t < seconds; t += 0.25) {
        const bool plays = rng() % 100 < 60;
        const float level = 0.2f + 0.6f * static_cast<float>(rng() % 1000) / 1000.0f;
        for (std::size_t k = 0; plays && k < at(0.08) && at(t) + k < out.size(); ++k) {
            const float n = static_cast<float>(rng() % 2001) / 1000.0f - 1.0f;
            out[at(t) + k] += level * n * std::exp(-static_cast<float>(k) / 90.0f);
        }
    }
    return out;
}

// Held notes of changing pitch and length with gaps between them.
Signal notes(double seconds, std::uint32_t seed, double low, double high) {
    std::mt19937 rng(seed);
    Signal out(at(seconds), 0.0f);
    double t = 0.0;
    while (t < seconds) {
        const double length = 0.25 * (1 + rng() % 5);
        const double hz = low + (high - low) * (rng() % 1000) / 1000.0;
        for (std::size_t k = 0; k < at(length * 0.8) && at(t) + k < out.size(); ++k) {
            out[at(t) + k] += 0.3f * static_cast<float>(std::sin(2.0 * kPi * hz * static_cast<double>(k) / kRate));
        }
        t += length;
    }
    return out;
}

// `s` as a file that starts `head` seconds before the mix does (negative: after it).
Signal withHead(const Signal& s, double head) {
    Signal out(at(std::max(head, 0.0)), 0.0f);
    out.insert(out.end(), s.begin() + static_cast<std::ptrdiff_t>(at(std::max(-head, 0.0))), s.end());
    return out;
}

struct Song {
    std::vector<Signal> parts;
    Signal mix;
};

Song song(double seconds, std::uint32_t seed) {
    Song s;
    s.parts = {drums(seconds, seed), notes(seconds, seed + 1, 45.0, 110.0), notes(seconds, seed + 2, 220.0, 900.0)};
    s.mix.assign(at(seconds), 0.0f);
    const float gains[] = {0.9f, 0.7f, 0.5f};
    for (std::size_t p = 0; p < s.parts.size(); ++p) {
        for (std::size_t k = 0; k < s.mix.size(); ++k) {
            s.mix[k] += gains[p] * s.parts[p][k];
        }
    }
    return s;
}

struct Rig {
    std::deque<audio::StemSource> sources;
    std::deque<audio::StemReport> reports;
    std::deque<Signal> probes;
    std::vector<audio::StemSetMember> members;

    void add(const std::string& name, Signal probe, double offset = 0.0) {
        audio::StemSource source;
        source.key = name;
        source.label = name;
        source.file = name + ".wav";
        source.offsetSeconds = offset;
        audio::StemReport report;
        report.decoded = true;
        report.sampleRate = kRate;
        report.channels = 2;
        sources.push_back(source);
        reports.push_back(report);
        probes.push_back(std::move(probe));
        members.push_back({&sources.back(), &reports.back(), probes.back()});
    }
    [[nodiscard]] audio::StemSetCheck check(const Signal& mix) const {
        return audio::checkStemSet(members, {.sampleRate = kRate, .channels = 2, .probe = mix});
    }
};

std::string warnings(const audio::StemSetCheck& c) {
    std::string out;
    for (const auto& list : c.perStem) {
        for (const auto& d : list) {
            if (d.severity == audio::StemSeverity::Warning) out += d.message + "\n";
        }
    }
    for (const auto& d : c.set) {
        if (d.severity == audio::StemSeverity::Warning) out += d.message + "\n";
    }
    return out;
}

bool offersNothing(const audio::StemSetCheck& c) {
    for (const double lag : c.lagSeconds) {
        if (lag != 0.0) return false;
    }
    return true;
}

} // namespace

TEST_CASE("stem offsets: stems that share a head start of seconds are found, either way", "[stems][stem-offsets]") {
    const Song s = song(60.0, 11);
    for (const double head : {1.89, -3.0, 7.25}) {
        INFO("the stems start " << head << " s before the mix");
        Rig rig;
        rig.add("drums", withHead(s.parts[0], head));
        rig.add("bass", withHead(s.parts[1], head));
        rig.add("synth", withHead(s.parts[2], head));
        const auto c = rig.check(s.mix);
        INFO(warnings(c));
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(c.lagSeconds[i] == Catch::Approx(-head).margin(0.001));
        }
        CHECK(warnings(c).find("start together") != std::string::npos); // one finding for the set, not three
        // At the offset it names, nothing is left to say.
        for (auto& source : rig.sources) source.offsetSeconds = -head;
        const auto fixed = rig.check(s.mix);
        CHECK(warnings(fixed).empty());
        CHECK(offersNothing(fixed));
        if (head > 0.0) CHECK(fixed.residualDb < -20.0); // (stems that start late leave the mix's first seconds)
    }
}

TEST_CASE("stem offsets: a set whose offsets are partly set still finds the one shared start", "[stems][stem-offsets]") {
    const Song s = song(60.0, 11);
    Rig rig;
    rig.add("drums", withHead(s.parts[0], 1.89), -0.439); // someone took a wrong suggestion for one stem
    rig.add("bass", withHead(s.parts[1], 1.89));
    rig.add("synth", withHead(s.parts[2], 1.89));
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(c.lagSeconds[0] == Catch::Approx(-1.89 + 0.439).margin(0.001));
    CHECK(c.lagSeconds[1] == Catch::Approx(-1.89).margin(0.001));
}

TEST_CASE("stem offsets: aligned stems and a silent one are left alone", "[stems][stem-offsets]") {
    const Song s = song(60.0, 23);
    Rig rig;
    rig.add("drums", s.parts[0]);
    rig.add("bass", s.parts[1]);
    rig.add("synth", s.parts[2]);
    rig.add("silent", Signal(s.mix.size(), 0.0f));
    const auto c = rig.check(s.mix);
    CHECK(warnings(c).empty());
    CHECK(offersNothing(c));
}

TEST_CASE("stem offsets: a silent stem shares the start its set has", "[stems][stem-offsets]") {
    const Song s = song(60.0, 23);
    Rig rig;
    rig.add("drums", withHead(s.parts[0], 1.89));
    rig.add("bass", withHead(s.parts[1], 1.89));
    rig.add("silent", Signal(s.mix.size(), 0.0f));
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(c.lagSeconds[0] == Catch::Approx(-1.89).margin(0.001));
    CHECK(c.lagSeconds[2] == Catch::Approx(-1.89).margin(0.001));
}

TEST_CASE("stem offsets: a loop that fits in many places is said to be unsure, and nothing is offered",
          "[stems][stem-offsets]") {
    // One bar of 2 s, thirty times over: every bar fits as well as the next.
    const Signal bar = drums(2.0, 5);
    Signal loop;
    for (int k = 0; k < 30; ++k) loop.insert(loop.end(), bar.begin(), bar.end());
    Rig rig;
    rig.add("loop", withHead(loop, 0.7));
    const auto c = rig.check(loop);
    INFO(warnings(c));
    CHECK(offersNothing(c));
    CHECK(warnings(c).find("not sure") != std::string::npos);
    // At its own place the same loop is fine as it is.
    Rig aligned;
    aligned.add("loop", loop);
    CHECK(warnings(aligned.check(loop)).empty());
}

TEST_CASE("stem offsets: stems of another song are said not to fit, and nothing is offered", "[stems][stem-offsets]") {
    const Song s = song(60.0, 31);
    const Song other = song(60.0, 977);
    Rig rig;
    rig.add("drums", other.parts[0]);
    rig.add("bass", other.parts[1]);
    rig.add("synth", other.parts[2]);
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(offersNothing(c));
    CHECK(warnings(c).find("added together") != std::string::npos);
}

TEST_CASE("stem offsets: one stem that disagrees with the others is a warning, not an answer", "[stems][stem-offsets]") {
    const Song s = song(60.0, 47);
    Rig rig;
    rig.add("drums", withHead(s.parts[0], 1.89));
    rig.add("bass", withHead(s.parts[1], 1.89));
    rig.add("synth", withHead(s.parts[2], 4.5)); // exported from somewhere else
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(warnings(c).find("disagrees with the others") != std::string::npos);
}

TEST_CASE("stem offsets: a set with one loud stem of another song names that stem", "[stems][stem-offsets]") {
    const Song s = song(60.0, 47);
    Rig rig;
    rig.add("drums", s.parts[0]);
    rig.add("bass", s.parts[1]);
    rig.add("synth", notes(60.0, 5150, 220.0, 900.0));
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(offersNothing(c));
    // The mix is not this set's sum any more, so the set alone cannot say it cleanly; it must not say it is all well.
    REQUIRE_FALSE(c.perStem[2].empty());
    CHECK(c.perStem[0].empty());
    CHECK(c.perStem[1].empty());
}

TEST_CASE("stem offsets: in a plain mix, one stem 40 ms off its set is named", "[stems][stem-offsets]") {
    const Song s = song(60.0, 59);
    Rig rig;
    rig.add("drums", s.parts[0]);
    rig.add("bass", s.parts[1]);
    rig.add("synth", withHead(s.parts[2], 0.04));
    const auto c = rig.check(s.mix);
    INFO(warnings(c));
    CHECK(warnings(c).find("'synth'") != std::string::npos);
    CHECK(warnings(c).find("disagrees with the others") != std::string::npos);
    CHECK_FALSE(c.sharedOffer);
    CHECK_FALSE(c.offer[2]);
}

TEST_CASE("stem offsets: the loudest stem out of place does not take the others with it", "[stems][stem-offsets]") {
    const Song s = song(60.0, 61);
    Rig rig;
    rig.add("drums", s.parts[0]);
    Signal loud = withHead(s.parts[1], 0.25);
    Signal mix = s.mix;
    for (std::size_t k = 0; k < mix.size(); ++k) mix[k] += 3.0f * s.parts[1][k];
    for (float& v : loud) v *= 4.0f;
    rig.add("bass", loud);
    rig.add("synth", s.parts[2]);
    const auto c = rig.check(mix);
    INFO(warnings(c));
    CHECK(warnings(c).find("'bass'") != std::string::npos);
    CHECK_FALSE(c.sharedOffer);
    CHECK(c.lagSeconds[0] == 0.0);
    CHECK(c.lagSeconds[2] == 0.0);
}
