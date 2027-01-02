// ADR-3459: when the projection's opening lets the scene in, and what the musician is told meanwhile.
#include "app/show_opening.hpp"
#include "core/logo.hpp"
#include "core/opening_art.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace avgen;
using app::ShowOpening;
using Phase = ShowOpening::Phase;

namespace {
// A show at 60 frames a second.
struct Show {
    ShowOpening opening;
    ShowOpening::Facts facts{.now = 100.0, .begun = 40, .ended = 40, .missing = 0, .frameMs = 12.0};
    int sceneStarts = 0;
    double startedAt = -1.0;

    explicit Show(bool logo = true) { opening.begin(facts, logo); }
    void frame(double seconds = 1.0 / 60.0) {
        facts.now += seconds;
        opening.update(facts);
        if (opening.takeSceneStarts()) {
            ++sceneStarts;
            startedAt = facts.now - 100.0;
        }
    }
    void run(double seconds) {
        for (const double end = facts.now + seconds; facts.now < end;) {
            frame();
        }
    }
};
} // namespace

TEST_CASE("a scene that is ready waits for the whole logo", "[opening]") {
    Show s;
    s.run(3.9);
    CHECK(s.opening.phase() == Phase::Preparing);
    s.run(0.2);
    REQUIRE(s.opening.phase() == Phase::Arriving);
    CHECK(s.opening.logoGoesAt() - 100.0 == Catch::Approx(4.0).margin(0.03));
    CHECK(s.opening.sceneComesAt() - s.opening.logoGoesAt() == Catch::Approx(0.5));
    CHECK(s.sceneStarts == 0);
    s.run(3.0);
    CHECK(s.sceneStarts == 1); // once
    CHECK(s.startedAt == Catch::Approx(4.5).margin(0.05));
    CHECK_FALSE(s.opening.running());
    CHECK(s.opening.view().text.empty());
}

TEST_CASE("without the logo the scene comes as soon as it is ready", "[opening]") {
    Show s(false);
    s.run(0.5);
    CHECK(s.opening.phase() == Phase::Preparing); // never at once: nothing is known yet
    s.run(1.5);
    CHECK(s.sceneStarts == 1);
    CHECK(s.opening.sceneComesAt() == s.opening.logoGoesAt());
}

TEST_CASE("the scene does not come while something is being built, and the count is real", "[opening]") {
    Show s;
    s.facts.begun = 43;
    s.facts.missing = 10; // three begun, seven not yet
    s.run(20.0);
    CHECK(s.opening.phase() == Phase::Preparing);
    CHECK(s.opening.view().text == "Preparing, 0 of 10");
    s.facts.begun = 48;
    s.facts.ended = 44;
    s.facts.missing = 6;
    s.frame();
    CHECK(s.opening.view().text == "Preparing, 4 of 10");
    s.facts.begun = s.facts.ended = 50;
    s.facts.missing = 0;
    s.run(0.9);
    CHECK(s.opening.phase() == Phase::Preparing); // a new one may still be asked for
    s.run(0.6);
    CHECK(s.opening.phase() == Phase::Arriving);
    CHECK_FALSE(s.opening.view().warning);
}

TEST_CASE("uneven frames hold the scene back for ten seconds at most", "[opening]") {
    Show s;
    int n = 0;
    while (s.opening.phase() == Phase::Preparing && s.facts.now < 200.0) {
        s.facts.frameMs = 10.0 + 10.0 * (++n / 20 % 5); // the middle keeps moving
        s.frame();
    }
    CHECK(s.facts.now - 100.0 == Catch::Approx(ShowOpening::kUnevenLimit).margin(0.1));
    CHECK(s.opening.view().text == "Started, not running evenly yet");
    CHECK(s.opening.view().warning);
    s.facts.frameMs = 30.0; // heavy, but even
    s.run(5.0);
    CHECK(s.opening.view().text.empty()); // caught up: nothing more to say
    CHECK(s.sceneStarts == 1);
}

TEST_CASE("a heavy scene with even frames is ready", "[opening]") {
    Show s;
    s.facts.frameMs = 45.0;
    s.run(4.1);
    CHECK(s.opening.phase() == Phase::Arriving);
    CHECK_FALSE(s.opening.view().warning);
}

TEST_CASE("nothing being built and nothing changing ends the wait after thirty seconds", "[opening]") {
    Show s;
    s.facts.missing = 3;
    s.run(29.0);
    CHECK(s.opening.phase() == Phase::Preparing);
    s.run(2.0);
    CHECK(s.opening.phase() == Phase::Arriving);
    CHECK(s.opening.view().text == "Started, 3 not loaded yet");
    s.facts.missing = 1;
    s.run(5.0);
    CHECK_FALSE(s.opening.running());
    CHECK(s.opening.view().text == "Started, 1 not loaded yet"); // it goes on saying so
    s.facts.missing = 0;
    s.run(3.0);
    CHECK(s.opening.view().text.empty());
}

TEST_CASE("one long build is not a wait without progress", "[opening]") {
    SECTION("beside the frames") {
        Show s;
        s.facts.begun = 41;
        s.run(60.0);
        CHECK(s.opening.phase() == Phase::Preparing);
        s.facts.ended = 41;
        s.run(2.0);
        CHECK(s.opening.phase() == Phase::Arriving);
        CHECK_FALSE(s.opening.view().warning);
    }
    SECTION("holding the frame up") {
        Show s;
        s.facts.missing = 1;
        s.run(20.0);
        s.facts.begun = s.facts.ended = 41; // begun and ended inside one frame of forty seconds
        s.frame(40.0);
        CHECK(s.opening.phase() == Phase::Preparing);
        s.facts.missing = 0;
        s.run(2.0);
        CHECK(s.opening.phase() == Phase::Arriving);
        CHECK_FALSE(s.opening.view().warning);
    }
    SECTION("a frame that takes long says nothing about a build that is stuck") {
        Show s;
        s.facts.missing = 1;
        s.run(5.0);
        s.frame(40.0);
        CHECK(s.opening.phase() == Phase::Preparing);
        s.facts.begun = 41; // it was on its way
        s.frame();
        CHECK(s.opening.phase() == Phase::Preparing);
    }
    SECTION("but it ends somewhere") {
        Show s;
        s.facts.begun = 41;
        s.run(ShowOpening::kOneBuildLimit + 1.0);
        CHECK(s.opening.phase() == Phase::Arriving);
        CHECK(s.opening.view().text == "Started, 1 not loaded yet");
    }
}

TEST_CASE("three minutes is the end of any wait", "[opening]") {
    Show s;
    while (s.opening.phase() == Phase::Preparing && s.facts.now < 400.0) {
        ++s.facts.begun; // always one more
        s.facts.ended = s.facts.begun - 1;
        s.run(1.0);
    }
    CHECK(s.facts.now - 100.0 == Catch::Approx(ShowOpening::kWholeLimit).margin(1.5));
    CHECK(s.opening.view().warning);
}

TEST_CASE("stopping at any moment leaves nothing behind", "[opening]") {
    for (const double at : {0.1, 2.0, 4.2, 5.0, 6.0}) {
        Show s;
        s.run(at);
        const int before = s.sceneStarts;
        CHECK(s.opening.holds() == (before == 0)); // until the scene begins to come, and never after
        s.opening.stop();
        CHECK_FALSE(s.opening.running());
        CHECK_FALSE(s.opening.holds());
        s.run(10.0);
        CHECK(s.sceneStarts == before);
        CHECK(s.opening.view().text.empty());
    }
}

TEST_CASE("the logo's fade and the scene's", "[opening]") {
    CHECK(core::openingLogoKeep(-1.0) == 1.0);
    CHECK(core::openingLogoKeep(0.8) == Catch::Approx(0.0).margin(1e-9));
    CHECK(core::openingSceneShown(-1.0) == 0.0);
    CHECK(core::openingSceneShown(1.0) == Catch::Approx(0.5));
    CHECK(core::openingSceneShown(9.0) == 1.0);
}

TEST_CASE("the logo is whole blocks, centred, at any size of screen", "[opening]") {
    for (const auto& [w, h] : {std::pair{1920, 1080}, {3840, 2160}, {1280, 800}, {1080, 1920}, {2560, 1080}, {100, 60}}) {
        core::OpeningArt art(w, h);
        const auto box = art.box();
        CHECK(art.block() == std::min(w / 80, h / 45));
        CHECK(box.x >= 0);
        CHECK(box.y >= 0);
        CHECK(box.x + box.width <= w);
        CHECK(box.y + box.height <= h);
        CHECK(std::abs(2 * box.x + box.width - w) <= 2 * art.block() + 4);
        std::vector<std::uint32_t> p(static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height));
        art.draw(3.2, 1.0, p.data(), box.width);
        // The first block of the A's top row: empty, then lit, in the logo's first colours.
        const int pad = 2 * art.block();
        const auto at = [&](int x, int y) { return p[static_cast<std::size_t>(y * box.width + x)]; };
        const auto lit = at(pad + art.block() + art.block() / 2, pad + art.block() / 2);
        CHECK((lit & 0xffu) > 200u);        // blue
        CHECK((lit >> 16 & 0xffu) < 40u);   // hardly any red
        art.draw(0.3, 1.0, p.data(), box.width);
        CHECK(std::all_of(p.begin(), p.end(), [](std::uint32_t c) { return c == 0xff000000u; }));
        art.draw(3.2, 0.0, p.data(), box.width);
        CHECK(std::all_of(p.begin(), p.end(), [](std::uint32_t c) { return c == 0xff000000u; }));
    }
    core::OpeningArt tiny(20, 10); // smaller than the logo: black, and no write out of bounds
    CHECK(tiny.box().width == 0);
    tiny.draw(3.0, 1.0, nullptr, 0);
}

TEST_CASE("the logo's loop has no seam", "[opening]") {
    core::OpeningArt art(1280, 720);
    const auto n = static_cast<std::size_t>(art.box().width) * static_cast<std::size_t>(art.box().height);
    std::vector<std::uint32_t> a(n), b(n);
    art.draw(5.0, 1.0, a.data(), art.box().width);
    art.draw(13.0, 1.0, b.data(), art.box().width);
    int worst = 0;
    for (std::size_t i = 0; i < n; ++i) {
        for (int s = 0; s < 24; s += 8) {
            worst = std::max(worst, std::abs(static_cast<int>(a[i] >> s & 255u) - static_cast<int>(b[i] >> s & 255u)));
        }
    }
    CHECK(worst <= 1);
}
