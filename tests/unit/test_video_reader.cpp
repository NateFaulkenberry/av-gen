// The video reader (ADR-2730): frame count, frame rate and the frame at an index. The clip player is in
// tests/rendering/test_clip_player.cpp (it lives in the platform library).

#include "assets/video_reader.hpp"
#include "support/clip_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdio>
#include <filesystem>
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
    for (std::uint64_t i = 8; i < 12; ++i) {
        auto f = (*reader)->readNext();
        REQUIRE(f.has_value());
        REQUIRE(f->has_value());
        CHECK((*f)->index == i);
    }
    auto end = (*reader)->readNext();
    REQUIRE(end.has_value());
    CHECK_FALSE(end->has_value());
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
