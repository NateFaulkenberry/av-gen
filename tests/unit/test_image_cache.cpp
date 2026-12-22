// ADR-2360: the kit's one image and texture cache, with a recording sink in place of the GPU. What is checked:
//   - the box filter keeps the aspect, never upscales, and averages;
//   - a miss is pending, decodes on the worker, and is uploaded by `pump` into one atlas created once;
//   - the UV rectangle is the slot's corner the thumbnail fills; a version is part of the key;
//   - a file that is not an image fails with the loader's reason and is never retried;
//   - when the pool is full, the least recently drawn image gives up its slot (and decodes again when asked);
//   - with no texture the cache says so instead of drawing.

#include "ui/kit/image_cache.hpp"

#include "assets/image.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::kit;

namespace {

struct Recorder final : TextureSink {
    int creates = 0;
    std::uint32_t width = 0, height = 0;
    std::vector<std::array<std::uint32_t, 4>> writes;
    std::vector<std::uint8_t> lastPixels; // the last write's RGBA, as handed to the GPU
    std::uint64_t id = 77;
    std::uint64_t create(std::uint32_t w, std::uint32_t h) override {
        ++creates;
        width = w;
        height = h;
        return id;
    }
    void write(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgba) override {
        writes.push_back({x, y, w, h});
        lastPixels.assign(rgba, rgba + static_cast<std::size_t>(w) * h * 4);
    }
};

std::filesystem::path pngRgba(const std::string& name, std::uint32_t w, std::uint32_t h, std::array<std::uint8_t, 4> c) {
    const auto dir = std::filesystem::temp_directory_path() / ("avgen-image-cache-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto p = dir / name;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        std::copy(c.begin(), c.end(), rgba.begin() + static_cast<std::ptrdiff_t>(i));
    }
    REQUIRE(assets::writePng(p, w, h, rgba).has_value());
    return p;
}

std::filesystem::path png(const std::string& name, std::uint32_t w, std::uint32_t h, std::uint8_t value) {
    const auto dir = std::filesystem::temp_directory_path() / ("avgen-image-cache-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto p = dir / name;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4, value);
    REQUIRE(assets::writePng(p, w, h, rgba).has_value());
    return p;
}

ImageCache::Image settle(ImageCache& cache, const std::filesystem::path& p, const std::string& v = {}) {
    for (int i = 0; i < 200; ++i) {
        const ImageCache::Image img = cache.get(p, v);
        if (!img.pending) {
            return img;
        }
        cache.waitIdle(std::chrono::milliseconds(50));
        cache.pump();
    }
    return cache.get(p, v);
}

} // namespace

TEST_CASE("The box filter keeps the aspect, never upscales, and averages", "[ui][kit][images]") {
    std::vector<std::uint8_t> src(4 * 2 * 4, 0);
    for (std::size_t i = 0; i < src.size(); i += 8) {
        src[i] = 200; // alternate pixels 200 / 0 in red
    }
    Pixels out = fitWithin(src.data(), 4, 2, 2, 2);
    CHECK(out.width == 2);
    CHECK(out.height == 1);
    CHECK(out.rgba[0] == 100); // the mean of 200 and 0
    out = fitWithin(src.data(), 4, 2, 100, 100);
    CHECK(out.width == 4); // never upscaled
    CHECK(out.height == 2);
    CHECK(fitWithin(nullptr, 4, 2, 2, 2).width == 0);
}

TEST_CASE("A miss decodes on the worker and is uploaded into one atlas by pump", "[ui][kit][images]") {
    auto sink = std::make_unique<Recorder>();
    Recorder* rec = sink.get();
    ImageCache::Options o;
    o.atlas = 256;
    o.slotWidth = 64;
    o.slotHeight = 36;
    ImageCache cache(o, std::move(sink));
    const auto wide = png("wide.png", 640, 360, 128);
    ImageCache::Image img = cache.get(wide, "v1");
    CHECK(img.pending);
    CHECK_FALSE(img.ready());
    img = settle(cache, wide, "v1");
    REQUIRE(img.ready());
    CHECK(img.texture == 77);
    CHECK(img.width == 64);
    CHECK(img.height == 36);
    CHECK(img.sourceWidth == 640);
    CHECK(img.u0 == 0.0f);
    CHECK(img.u1 == 64.0f / 256.0f);
    CHECK(img.v1 == 36.0f / 256.0f);
    CHECK(rec->creates == 1);
    CHECK(rec->width == 256);
    REQUIRE(rec->writes.size() == 1);
    // Another version of the same path is another image, in the next slot; the atlas is not made again.
    img = settle(cache, wide, "v2");
    REQUIRE(img.ready());
    CHECK(img.u0 == 64.0f / 256.0f);
    CHECK(rec->creates == 1);
    CHECK(cache.stats().resident == 2);

    // Not an image: the loader's reason, once.
    const auto bad = wide.parent_path() / "bad.png";
    std::ofstream(bad) << "not a png";
    img = settle(cache, bad);
    CHECK_FALSE(img.ready());
    CHECK_FALSE(img.error.empty());
    CHECK(cache.stats().failed == 1);
    const std::uint64_t decodes = cache.stats().decodes;
    (void)cache.get(bad);
    cache.pump();
    CHECK(cache.stats().decodes == decodes); // never retried
}

TEST_CASE("A full pool reuses the least recently drawn slot", "[ui][kit][images]") {
    ImageCache::Options o;
    o.atlas = 128;
    o.slotWidth = 64;
    o.slotHeight = 128; // two slots
    ImageCache cache(o, std::make_unique<Recorder>());
    REQUIRE(cache.stats().capacity == 2);
    const auto a = png("a.png", 32, 32, 10);
    const auto b = png("b.png", 32, 32, 20);
    const auto c = png("c.png", 32, 32, 30);
    REQUIRE(settle(cache, a).ready());
    REQUIRE(settle(cache, b).ready());
    cache.pump();
    (void)cache.get(b); // b is drawn more recently than a
    cache.pump();
    REQUIRE(settle(cache, c).ready());
    CHECK(cache.stats().evictions == 1);
    CHECK(cache.get(b).ready());
    CHECK(cache.get(a).pending); // a gave up its slot and decodes again
}

TEST_CASE("More images asked for every frame than there are slots do not push each other out", "[ui][kit][images]") {
    ImageCache::Options o;
    o.atlas = 256;
    o.slotWidth = 64;
    o.slotHeight = 64; // sixteen slots
    ImageCache cache(o, std::make_unique<Recorder>());
    const std::size_t capacity = cache.stats().capacity;
    REQUIRE(capacity == 16);
    std::vector<std::filesystem::path> files;
    for (std::size_t i = 0; i < capacity + 8; ++i) {
        files.push_back(png("over" + std::to_string(i) + ".png", 16, 16, static_cast<std::uint8_t>(i * 7)));
    }
    const auto frame = [&] {
        std::vector<bool> ready;
        for (const auto& f : files) {
            ready.push_back(cache.get(f).ready());
        }
        cache.pump();
        return ready;
    };
    // Let everything decode and the pool fill.
    for (int i = 0; i < 60; ++i) {
        (void)frame();
        cache.waitIdle(std::chrono::milliseconds(20));
    }
    const std::vector<bool> settled = frame();
    CHECK(static_cast<std::size_t>(std::count(settled.begin(), settled.end(), true)) == capacity);
    // From here every image keeps its state frame after frame: nothing is evicted, nothing decodes again, nothing flips.
    const auto before = cache.stats();
    for (int i = 0; i < 120; ++i) {
        CHECK(frame() == settled);
    }
    const auto after = cache.stats();
    CHECK(after.evictions == before.evictions);
    CHECK(after.uploads == before.uploads);
    CHECK(after.decodes == before.decodes);
}

TEST_CASE("An image no longer asked for gives its slot to one that is waiting", "[ui][kit][images]") {
    ImageCache::Options o;
    o.atlas = 128;
    o.slotWidth = 64;
    o.slotHeight = 128; // two slots
    ImageCache cache(o, std::make_unique<Recorder>());
    const auto a = png("w-a.png", 16, 16, 10);
    const auto b = png("w-b.png", 16, 16, 20);
    const auto c = png("w-c.png", 16, 16, 30);
    for (int i = 0; i < 40; ++i) {
        (void)cache.get(a);
        (void)cache.get(b);
        (void)cache.get(c);
        cache.pump();
        cache.waitIdle(std::chrono::milliseconds(20));
    }
    CHECK(cache.get(a).ready());
    CHECK(cache.get(b).ready());
    CHECK_FALSE(cache.get(c).ready()); // waits: a and b were drawn last frame
    // Scrolled away from a: c takes its slot, b is untouched.
    for (int i = 0; i < 40; ++i) {
        (void)cache.get(b);
        (void)cache.get(c);
        cache.pump();
        cache.waitIdle(std::chrono::milliseconds(20));
    }
    CHECK(cache.get(b).ready());
    CHECK(cache.get(c).ready());
}

TEST_CASE("With no texture the cache says so instead of drawing", "[ui][kit][images]") {
    auto sink = std::make_unique<Recorder>();
    sink->id = 0;
    ImageCache cache(std::move(sink));
    const ImageCache::Image img = settle(cache, png("n.png", 16, 16, 5));
    CHECK_FALSE(img.ready());
    CHECK(img.error.find("no texture") != std::string::npos);
    CHECK(cache.get("").error == "no file");
}

TEST_CASE("A solid colour comes out of the cache with the file's own RGB, within 1/255", "[ui][kit][images]") {
    // The thumbnail is the file's pixels, downscaled: no colour-space conversion, no premultiplication.
    auto sink = std::make_unique<Recorder>();
    Recorder* rec = sink.get();
    ImageCache cache(std::move(sink));
    for (const std::array<std::uint8_t, 4> c : {std::array<std::uint8_t, 4>{200, 40, 90, 255},
                                                std::array<std::uint8_t, 4>{12, 128, 250, 255},
                                                std::array<std::uint8_t, 4>{180, 180, 180, 255}}) {
        const auto file = pngRgba("solid-" + std::to_string(c[0]) + ".png", 1280, 720, c);
        const ImageCache::Image img = settle(cache, file);
        REQUIRE(img.ready());
        REQUIRE(rec->lastPixels.size() == static_cast<std::size_t>(img.width) * img.height * 4);
        for (std::size_t i = 0; i < rec->lastPixels.size(); i += 4) {
            for (int k = 0; k < 4; ++k) {
                REQUIRE(std::abs(int(rec->lastPixels[i + static_cast<std::size_t>(k)]) - int(c[static_cast<std::size_t>(k)])) <= 1);
            }
        }
    }
}

TEST_CASE("A 1280 px review picture is a small thumbnail in the card cache and whole in the viewer cache",
          "[ui][kit][images][preview-size]") {
    const auto file = pngRgba("review-1280.png", 1280, 720, {90, 120, 200, 255});
    {
        ImageCache cards(std::make_unique<Recorder>()); // the Results cards: 320 x 180 slots
        const ImageCache::Image img = settle(cards, file);
        REQUIRE(img.ready());
        CHECK(img.width <= 320);
        CHECK(img.height <= 180);
    }
    {
        ImageCache::Options viewer; // the result viewer: 1920 x 1080 slots
        viewer.atlas = 4096;
        viewer.slotWidth = 1920;
        viewer.slotHeight = 1080;
        ImageCache cache(viewer, std::make_unique<Recorder>());
        const ImageCache::Image img = settle(cache, file);
        REQUIRE(img.ready());
        CHECK(img.width == 1280);
        CHECK(img.height == 720);
    }
}
