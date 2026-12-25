// Sounds laid under a song (ADR-3241): how loud they are, and that the song is left alone.

#include "audio/under_track.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cmath>
#include <functional>
#include <vector>

using namespace avgen;
using Catch::Matchers::WithinAbs;

namespace {

constexpr std::uint32_t kRate = 8000;

std::vector<float> tone(double seconds, float amplitude, float hz = 400.0f) {
    std::vector<float> out(static_cast<std::size_t>(seconds * kRate));
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = amplitude * std::sin(6.2831853f * hz * static_cast<float>(i) / kRate);
    }
    return out;
}
// A stereo song whose level follows `amplitude`.
audio::AudioFile song(double seconds, const std::function<float(double)>& amplitude) {
    std::vector<float> out;
    for (std::size_t i = 0; i < static_cast<std::size_t>(seconds * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const float s = amplitude(t) * std::sin(6.2831853f * 100.0f * static_cast<float>(t));
        out.insert(out.end(), {s, s});
    }
    return audio::AudioFile::fromInterleaved(std::move(out), 2, kRate);
}
float db(std::span<const float> v) {
    double sum = 0.0;
    for (const float s : v) {
        sum += static_cast<double>(s) * s;
    }
    return static_cast<float>(10.0 * std::log10(sum / static_cast<double>(v.size()) + 1e-20));
}
// The level of a track's 50 ms from `at`.
float levelAt(const std::vector<float>& track, double at) {
    return db(std::span<const float>(track).subspan(static_cast<std::size_t>(at * kRate), kRate / 20));
}
std::vector<float> trackOf(const audio::AudioFile& s, const std::vector<double>& starts, double seconds = 0.2) {
    audio::UnderTrack t(kRate, s.frameCount(), audio::SongLevel(s));
    for (const double at : starts) {
        t.add(at, tone(seconds, 1.0f));
    }
    return std::move(t).take();
}

} // namespace

TEST_CASE("A sound is 12 dB under the song around its start", "[audio][under][adr3241]") {
    for (const float amplitude : {0.9f, 0.3f, 0.05f}) {
        const auto s = song(6.0, [&](double) { return amplitude; });
        const float own = 20.0f * std::log10(amplitude / std::sqrt(2.0f));
        CHECK_THAT(levelAt(trackOf(s, {3.0}), 3.05), WithinAbs(own - 12.0f, 0.3));
    }
}

TEST_CASE("In a silent bar a sound keeps a steady quiet level", "[audio][under][adr3241]") {
    const auto s = song(16.0, [](double t) { return t > 6.0 && t < 10.0 ? 0.0f : 0.5f; });
    const auto track = trackOf(s, {3.0, 7.0, 7.5, 8.0, 8.5});
    const float loud = levelAt(track, 3.05);
    for (const double at : {7.0, 7.5, 8.0, 8.5}) {
        CHECK_THAT(levelAt(track, at + 0.05), WithinAbs(loud - 15.0f, 0.4)); // the floor, not nothing
    }
}

TEST_CASE("Through a fade-out sounds come down with the song and then stay", "[audio][under][adr3241]") {
    const auto s = song(24.0, [](double t) { return t < 8.0 ? 0.5f : 0.5f * static_cast<float>(std::pow(10.0, -(t - 8.0) * 5.0 / 20.0)); });
    std::vector<double> starts;
    for (double at = 6.0; at < 23.0; at += 0.5) {
        starts.push_back(at);
    }
    const auto track = trackOf(s, starts);
    float before = levelAt(track, starts.front() + 0.05);
    const float first = before;
    for (const double at : starts) {
        const float now = levelAt(track, at + 0.05);
        INFO("at " << at << ": " << now << " after " << before);
        CHECK(now <= before + 0.3f);        // never up
        CHECK(before - now < 4.0f);         // and never a jump down
        before = now;
    }
    CHECK(first - before > 12.0f);
    CHECK(first - before < 19.0f); // the floor holds it, 15 dB under the whole song, which is 3 dB under its loud part
}

TEST_CASE("With no song, or a silent one, sounds have a set level", "[audio][under][adr3241]") {
    audio::UnderTrack alone(kRate, kRate * 2);
    alone.add(0.5, tone(0.2, 0.01f)); // whatever level it was made at
    CHECK_THAT(levelAt(std::move(alone).take(), 0.55), WithinAbs(-30.0f, 0.3));
    CHECK_THAT(levelAt(trackOf(song(2.0, [](double) { return 0.0f; }), {0.5}), 0.55), WithinAbs(-30.0f, 0.3));
}

TEST_CASE("A sound's level is settled as it starts", "[audio][under][adr3241]") {
    // The song stops under a sound that is still going; the sound rings on as it was.
    const auto s = song(6.0, [](double t) { return t < 3.6 ? 0.5f : 0.0f; });
    const auto track = trackOf(s, {3.0}, 2.0);
    CHECK_THAT(levelAt(track, 3.2), WithinAbs(levelAt(track, 4.6), 0.1));
}

TEST_CASE("Sounds together are each lower, and one that is cut short fades", "[audio][under][adr3241]") {
    const auto s = song(6.0, [](double) { return 0.5f; });
    const float one = levelAt(trackOf(s, {3.0}), 3.05);
    // Six at the same moment and in step, which adds up the most: still under the song.
    const float six = levelAt(trackOf(s, std::vector<double>(6, 3.0)), 3.05);
    CHECK(six - one < 11.5f); // 12 is as loud as the song
    // As they are, not in step: each its own pitch.
    audio::UnderTrack mixed(kRate, s.frameCount(), audio::SongLevel(s));
    for (int i = 0; i < 6; ++i) {
        mixed.add(3.0, tone(0.2, 1.0f, 300.0f + 80.0f * static_cast<float>(i)));
    }
    CHECK(levelAt(std::move(mixed).take(), 3.05) - one < 4.5f);
    // Another group does not lower this one.
    audio::UnderTrack two(kRate, s.frameCount(), audio::SongLevel(s));
    two.add(2.95, tone(0.05, 1.0f), 0.0f, 0.0, 1);
    two.add(2.98, tone(0.01, 1.0f), 0.0f, 0.0, 1);
    two.add(2.99, tone(0.2, 1.0f), 0.0f, 0.0, 0);
    CHECK_THAT(levelAt(std::move(two).take(), 3.05), WithinAbs(one, 0.1));
    audio::UnderTrack t(kRate, s.frameCount(), audio::SongLevel(s));
    t.add(1.0, tone(1.0, 1.0f), 0.0f, 1.5);
    const auto track = std::move(t).take();
    CHECK(levelAt(track, 1.35) > -40.0f);
    CHECK(levelAt(track, 1.5) < -100.0f);
    const auto steepest = [&](double from, double to) {
        float step = 0.0f;
        for (auto i = static_cast<std::size_t>(from * kRate); i < static_cast<std::size_t>(to * kRate); ++i) {
            step = std::max(step, std::abs(track[i] - track[i - 1]));
        }
        return step;
    };
    CHECK(steepest(1.44, 1.6) <= 1.001f * steepest(1.1, 1.3)); // no click: nothing steeper than the tone itself
}

TEST_CASE("The song's own samples are never changed to make room", "[audio][under][adr3241]") {
    CHECK(audio::addUnder(0.5f, 0.1f) == 0.6f);
    CHECK(audio::addUnder(0.95f, 0.1f) == 1.0f);   // the sound gives way
    CHECK(audio::addUnder(1.2f, 0.1f) == 1.2f);    // a song already over is left as it is
    CHECK(audio::addUnder(-1.2f, -0.1f) == -1.2f);
    const auto s = song(1.0, [](double) { return 0.5f; });
    const auto same = audio::withUnder(&s, std::vector<float>(s.frameCount(), 0.0f), kRate);
    CHECK(std::vector<float>(same.interleaved().begin(), same.interleaved().end()) ==
          std::vector<float>(s.interleaved().begin(), s.interleaved().end()));
}
