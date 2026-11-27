// ADR-2292, ADR-2293: the kit's and the shell's layout decisions, with no ImGui context. The region plan keeps the
// canvas usable at every window size; the status bar drops its least important items first; a toast fades.

#include "ui/kit/kit_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

using namespace avgen::ui::kit;
using Catch::Matchers::WithinAbs;

TEST_CASE("The region plan at 1280, 1440, 1920 and 2560 points", "[ui][kit][regions]") {
    const RegionPlan p1280 = regionPlan(1280, 720);
    CHECK(p1280.sizeClass == SizeClass::Compact);
    CHECK(p1280.leftCollapsed);          // 1280 - 264 - 304 = 712 < 720: the left region goes to its rail
    CHECK_FALSE(p1280.rightCollapsed);
    CHECK(p1280.canvasWidth >= 720.0f);

    const RegionPlan p1440 = regionPlan(1440, 900);
    CHECK(p1440.sizeClass == SizeClass::Compact);
    CHECK_FALSE(p1440.leftCollapsed);
    CHECK(p1440.left == 264.0f);
    CHECK(p1440.right == 304.0f);
    CHECK(p1440.canvasWidth == 872.0f);
    CHECK(p1440.bottom == 270.0f);

    const RegionPlan p1920 = regionPlan(1920, 1080);
    CHECK(p1920.sizeClass == SizeClass::Regular);
    CHECK(p1920.left == 288.0f);
    CHECK(p1920.right == 344.0f);

    const RegionPlan p2560 = regionPlan(2560, 1440);
    CHECK(p2560.sizeClass == SizeClass::Wide);
    CHECK(p2560.right == 380.0f);
    CHECK_THAT(p2560.bottom, WithinAbs(1440 * 0.28, 1e-3));
    // The extra width goes to the canvas, not to wider panels.
    CHECK(p2560.canvasWidth > p1920.canvasWidth);

    // A workspace with no canvas keeps its regions.
    CHECK_FALSE(regionPlan(1280, 720, false).leftCollapsed);
    // The dock fractions never leave a docked region unusably thin, nor wider than 45%.
    const RegionFractions f = regionFractions(p1280, 1280, 720);
    CHECK(f.left * 1280 >= 219.0f);
    CHECK(f.left <= 0.45f);
    CHECK(f.bottom >= 0.15f);
}

TEST_CASE("The status bar drops its least important items first", "[ui][kit][status]") {
    const std::vector<StatusItemSize> items = {{1, 100}, {2, 120}, {7, 60}, {3, 80}, {5, 40, false}};
    auto shown = fitStatusItems(items, 1000, 8);
    CHECK(shown == std::vector<bool>{true, true, true, true, false}); // an absent item takes no room
    shown = fitStatusItems(items, 320, 8);
    CHECK(shown == std::vector<bool>{true, true, false, true, false}); // 100 + 120 + 80 + spacing fit; 60 drops
    shown = fitStatusItems(items, 50, 8);
    CHECK(shown == std::vector<bool>{false, false, false, false, false}); // never a minor item over a major one
}

TEST_CASE("A toast fades in and out over 120 ms and is otherwise still", "[ui][kit][toast]") {
    CHECK(toastAlpha(0, 6000) == 0.0f);
    CHECK_THAT(toastAlpha(60, 6000), WithinAbs(0.5, 1e-6));
    CHECK(toastAlpha(3000, 6000) == 1.0f);
    CHECK_THAT(toastAlpha(5940, 6000), WithinAbs(0.5, 1e-6));
    CHECK(toastAlpha(6000, 6000) == 0.0f);
}


TEST_CASE("One app-modal at a time, and none over Perform", "[ui][kit][modal]") {
    ModalPolicy m;
    CHECK(m.request("unsaved"));
    CHECK(m.request("unsaved")); // the open one keeps asking each frame
    CHECK_FALSE(m.request("open-failed")); // waits its turn
    m.release("open-failed");              // not the open one: nothing happens
    CHECK(m.active() == "unsaved");
    m.release("unsaved");
    CHECK(m.request("open-failed"));
    m.release("open-failed");
    m.setPerform(true);
    CHECK_FALSE(m.request("unsaved")); // the caller shows a toast instead
    CHECK_FALSE(m.any());
}
