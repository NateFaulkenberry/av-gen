// The video reader (ADR-2730): frame count, frame rate and the frame at an index. The clip player is in
// tests/rendering/test_clip_player.cpp (it lives in the platform library).

#include "assets/image.hpp"
#include "assets/video_reader.hpp"
#include "support/clip_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <fmt/format.h>
#include <unistd.h>

using namespace avgen;

namespace {

std::filesystem::path scratch(const char* name) {
    return std::filesystem::temp_directory_path() / ("avgen-clip-" + std::string(name) + "-" + std::to_string(::getpid()));
}

} // namespace

TEST_CASE("Video reader: frame count, frame rate and the frame at an index", "[video][clip-player][needs-lock]") {
    const auto file = scratch("reader").replace_extension(".mp4");
    REQUIRE(testing::writeClip(file, 64, 64, 12, 24.0));
    auto reader = assets::openVideoReader(file);
    REQUIRE(reader.has_value());
    const assets::VideoStreamInfo& info = (*reader)->info();
    CHECK(info.frames == 12);
    CHECK(info.width == 64);
    CHECK(info.height == 64);
    CHECK(std::abs(info.fps - 24.0) < 0.01);
    CHECK(std::abs(info.durationSeconds - 0.5) < 0.05);
    REQUIRE_FALSE(info.keyframes.empty()); // the first frame always starts a group of pictures
    CHECK(info.keyframes.front() == 0);
    CHECK(std::is_sorted(info.keyframes.begin(), info.keyframes.end()));

    for (const std::uint64_t i : {0, 5, 11, 3, 4, 4, 0, 9}) { // forward, backward, repeated
        auto f = assets::readVideoFrame(**reader, i);
        REQUIRE(f.has_value());
        CHECK(f->index == i);
        CHECK(f->width == 64);
        const std::uint8_t* px = f->rgba.data() + (32 * 64 + 32) * 4;
        INFO("frame " << i << " read as " << int(px[0]) << "," << int(px[1]) << "," << int(px[2]));
        CHECK(testing::isClipColour(px, i));
    }
    // Sequential reads walk the frames in order and end after the last.
    REQUIRE((*reader)->seek(8).has_value());
    assets::VideoFrame frame;
    for (std::uint64_t i = 8; i < 12; ++i) {
        auto f = (*reader)->readNext(frame, false);
        REQUIRE(f.has_value());
        REQUIRE(*f);
        CHECK(frame.index == i);
        CHECK(testing::isClipColour(frame.rgba.data() + (32 * 64 + 32) * 4, i));
    }
    auto end = (*reader)->readNext(frame, false);
    REQUIRE(end.has_value());
    CHECK_FALSE(*end);
    // Dropping the frames nothing refers to: fewer frames, each still its own picture, in order.
    REQUIRE((*reader)->seek(0).has_value());
    std::uint64_t got = 0;
    std::int64_t previous = -1;
    for (;;) {
        auto f = (*reader)->readNext(frame, true);
        REQUIRE(f.has_value());
        if (!*f) {
            break;
        }
        ++got;
        CHECK(static_cast<std::int64_t>(frame.index) > previous);
        previous = static_cast<std::int64_t>(frame.index);
        INFO("frame " << frame.index);
        CHECK(testing::isClipColour(frame.rgba.data() + (32 * 64 + 32) * 4, frame.index));
    }
    CHECK(got >= 1);
    CHECK(got <= 12);
    // A seek past the end is clamped to the last frame.
    auto last = assets::readVideoFrame(**reader, 400);
    REQUIRE(last.has_value());
    CHECK(last->index == 11);
    std::filesystem::remove(file);
}

TEST_CASE("Video reader: a file that is not a video fails with a message", "[video][clip-player]") {
    const auto file = scratch("notvideo").replace_extension(".mp4");
    {
        FILE* f = std::fopen(file.c_str(), "wb");
        REQUIRE(f != nullptr);
        std::fputs("not a video", f);
        std::fclose(f);
    }
    auto reader = assets::openVideoReader(file);
    CHECK_FALSE(reader.has_value());
    CHECK_FALSE(assets::openVideoReader(scratch("missing").replace_extension(".mp4")).has_value());
    std::filesystem::remove(file);
}

TEST_CASE("Image sequence reader: a frame's name opens its folder; every frame is a keyframe, none is skipped", "[video][clip-player]") {
    const auto dir = scratch("sequence");
    std::filesystem::create_directories(dir);
    for (int i = 0; i < 5; ++i) {
        std::vector<std::uint8_t> px(8 * 4 * 4, 0);
        for (std::size_t k = 0; k < px.size(); k += 4) {
            px[k] = static_cast<std::uint8_t>(40 * i); // frame i is red 40*i
            px[k + 3] = 255;
        }
        REQUIRE(assets::writePng(dir / fmt::format("frame_{:06d}.png", i), 8, 4, px));
    }
    std::ofstream(dir / "avgen-render.json") << R"({"request":{"fps":12.0}})";
    std::ofstream(dir / "other_000001.png") << "not a frame of this sequence";
    CHECK(assets::isSequenceFrame(dir / "frame_000002.png"));
    CHECK_FALSE(assets::isSequenceFrame(dir / "clip.png"));

    auto reader = assets::openClipReader(dir / "frame_000003.png"); // any frame names the sequence
    REQUIRE(reader.has_value());
    const assets::VideoStreamInfo& info = (*reader)->info();
    CHECK(info.frames == 5);
    CHECK(info.width == 8);
    CHECK(info.height == 4);
    CHECK(std::abs(info.fps - 12.0) < 1e-6);
    REQUIRE(info.keyframes.size() == 5);
    CHECK(info.keyframes[4] == 4);

    assets::VideoFrame frame;
    for (const std::uint64_t i : {0, 4, 2, 2, 1}) { // forward, backward, repeated
        REQUIRE((*reader)->seek(i).has_value());
        auto read = (*reader)->readNext(frame, true); // dropDisposable changes nothing: no frame is disposable
        REQUIRE(read.has_value());
        REQUIRE(*read);
        CHECK(frame.index == i);
        CHECK(frame.rgba[0] == 40 * i);
    }
    REQUIRE((*reader)->seek(4).has_value());
    REQUIRE(*(*reader)->readNext(frame, false));
    auto end = (*reader)->readNext(frame, false);
    REQUIRE(end.has_value());
    CHECK_FALSE(*end); // past the last frame
    std::filesystem::remove_all(dir);
}

// ---- the sound track (ADR-3379) ----

namespace {

// The largest sample in [from, to) seconds.
float loudest(const audio::AudioFile& a, double from, double to) {
    float out = 0.0f;
    const auto mono = a.mono();
    for (auto i = static_cast<std::size_t>(from * a.sampleRate()); i < static_cast<std::size_t>(to * a.sampleRate()) && i < mono.size(); ++i) {
        out = std::max(out, std::abs(mono[i]));
    }
    return out;
}

} // namespace

TEST_CASE("Video reader: a clip's sound track is decoded on the picture's timeline", "[video][clip-player][clip-sound][needs-lock]") {
    const auto wav = scratch("tone").replace_extension(".wav");
    const std::atomic<bool> go{false};
    struct Case {
        const char* name;
        double seconds;        // the sound given to the writer
        std::uint32_t rate;
        std::uint32_t channels;
        double offset;         // VideoSettings::audioOffsetSeconds
        const char* codec;
        const char* extension;
        double heardFrom, heardTo; // where the decoded track has the tone
    };
    // Two seconds of picture in every case.
    for (const Case& c : {Case{"stereo 48 kHz", 2.0, 48000, 2, 0.0, "h264", ".mp4", 0.1, 1.9},
                          Case{"mono 44.1 kHz", 2.0, 44100, 1, 0.0, "h264", ".mp4", 0.1, 1.9},
                          Case{"mono 22.05 kHz, kept as PCM", 2.0, 22050, 1, 0.0, "prores422", ".mov", 0.1, 1.9},
                          Case{"an odd rate, kept as PCM", 2.0, 37800, 2, 0.0, "prores422", ".mov", 0.1, 1.9},
                          Case{"shorter than the picture", 0.75, 48000, 2, 0.0, "h264", ".mp4", 0.05, 0.7},
                          Case{"longer than the picture", 5.0, 44100, 2, 0.0, "h264", ".mp4", 0.1, 1.9},
                          Case{"starting late", 2.0, 48000, 2, -0.5, "h264", ".mp4", 0.6, 1.9}}) {
        INFO(c.name);
        const auto file = scratch("sound").replace_extension(c.extension);
        REQUIRE(testing::writeTone(wav, c.seconds, c.rate, c.channels));
        REQUIRE(testing::writeClip(file, 64, 64, 48, 24.0, wav, c.offset, c.codec));
        auto sound = assets::readClipAudio(file, go);
        REQUIRE(sound.has_value());
        CHECK(sound->sampleRate() == c.rate);
        CHECK(sound->channels() == c.channels);
        CHECK(loudest(*sound, c.heardFrom, c.heardTo) > 0.3f);
        CHECK(sound->durationSeconds() < 2.1); // never much past the picture
        if (c.offset < 0.0) {
            CHECK(loudest(*sound, 0.0, 0.45) < 0.05f); // silence until it starts
        } else {
            CHECK(loudest(*sound, 0.0, 0.05) > 0.3f);
        }
        if (c.seconds < 1.0) {
            CHECK(sound->durationSeconds() < 1.0); // it ends where the track ends
        }
        std::filesystem::remove(file);
    }
    std::filesystem::remove(wav);
}

TEST_CASE("Video reader: no sound track, and a decode that is cancelled, are failures", "[video][clip-player][clip-sound][needs-lock]") {
    const auto file = scratch("mute").replace_extension(".mp4");
    REQUIRE(testing::writeClip(file, 64, 64, 12, 24.0));
    CHECK_FALSE(assets::readClipAudio(file, std::atomic<bool>{false}).has_value());
    const auto wav = scratch("cancel").replace_extension(".wav");
    REQUIRE(testing::writeTone(wav, 0.5));
    REQUIRE(testing::writeClip(file, 64, 64, 12, 24.0, wav));
    CHECK_FALSE(assets::readClipAudio(file, std::atomic<bool>{true}).has_value());
    std::filesystem::remove(file);
    std::filesystem::remove(wav);
}
