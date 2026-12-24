// ADR-3274: what a render that is too large, or that macOS stopped, tells its caller. No GPU.

#include "app/render_settings.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdio>
#include <string>

using namespace avgen::app;

namespace {
RenderSettings sized(std::uint32_t w, std::uint32_t h, float supersample) {
    RenderSettings s;
    s.width = w;
    s.height = h;
    s.supersample = supersample;
    return s;
}
constexpr std::uint64_t kGiB = 1024ull * 1024ull * 1024ull;
bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
} // namespace

TEST_CASE("Sizes a Mac can hold are never refused", "[render][refusal][adr3274]") {
    CHECK_FALSE(refuseRenderSize(sized(1920, 1080, 2.0f), 16384, 16 * kGiB));
    CHECK_FALSE(refuseRenderSize(sized(3840, 2160, 2.0f), 16384, 16 * kGiB)); // what macOS stopped: slower now, not refused
    CHECK_FALSE(refuseRenderSize(sized(7680, 4320, 1.0f), 16384, 16 * kGiB));
    CHECK_FALSE(refuseRenderSize(sized(7680, 4320, 2.0f), 16384, 64 * kGiB));
    CHECK_FALSE(refuseRenderSize(sized(3840, 2160, 1.0f), 0, 0)); // nothing known: nothing refused
}

TEST_CASE("A refused size names both sizes and one that works", "[render][refusal][adr3274]") {
    const auto texture = refuseRenderSize(sized(12000, 6750, 2.0f), 16384, 64 * kGiB);
    REQUIRE(texture);
    CHECK(texture->kind == RenderRefusal::Kind::TooLarge);
    CHECK(has(texture->message, "12000x6750"));
    CHECK(has(texture->message, "24000x13500"));
    CHECK(has(texture->message, "supersample 2"));
    CHECK(has(texture->message, "16384"));
    CHECK(has(texture->hint, "12000x6750 with the project's render supersample at 1"));

    const auto memory = refuseRenderSize(sized(7680, 4320, 2.0f), 16384, 16 * kGiB);
    REQUIRE(memory);
    CHECK(has(memory->message, "15360x8640"));
    CHECK(has(memory->hint, "7680x4320"));

    // no supersample to take away: a smaller size, which is itself accepted
    const auto plain = refuseRenderSize(sized(20000, 10000, 1.0f), 16384, 64 * kGiB);
    REQUIRE(plain);
    std::uint32_t w = 0, h = 0;
    REQUIRE(std::sscanf(plain->hint.c_str(), "render at %ux%u", &w, &h) == 2);
    CHECK(w % 2 == 0);
    CHECK(h % 2 == 0);
    CHECK_FALSE(refuseRenderSize(sized(w, h, 1.0f), 16384, 64 * kGiB));
}

TEST_CASE("A stopped render suggests less work, the supersample first", "[render][refusal][adr3274]") {
    CHECK(describeRenderSize(sized(3840, 2160, 1.0f)) == "3840x2160");
    CHECK(describeRenderSize(sized(3840, 2160, 2.0f)) == "3840x2160 (drawn at 7680x4320, supersample 2)");
    CHECK(suggestLighterRender(sized(3840, 2160, 2.0f)) == "render at 3840x2160 with the project's render supersample at 1");
    CHECK(suggestLighterRender(sized(3840, 2160, 1.0f)) == "render at 1920x1080 or smaller");
}
