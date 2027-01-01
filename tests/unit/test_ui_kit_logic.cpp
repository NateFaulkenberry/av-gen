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

TEST_CASE("A dialog opened from a dialog is nested over it, and closes with it", "[ui][kit][modal][adr2661]") {
    ModalPolicy m;
    int drawn = 0;
    CHECK_FALSE(m.nest("settings", [&] { ++drawn; })); // nothing open: the caller draws Settings as a window
    CHECK_FALSE(m.anyNested());
    REQUIRE(m.request("project-sheet"));
    CHECK(m.nest("settings", [&] { ++drawn; }));
    CHECK(m.nest("settings", [&] { drawn += 10; })); // asked again each frame: replaced, not doubled
    CHECK(m.nested("settings"));
    m.drawNested();
    CHECK(drawn == 10);
    CHECK_FALSE(m.request("settings")); // nesting is not the open modal: the sheet still owns the app
    CHECK(m.active() == "project-sheet");
    m.unnest("settings");
    CHECK_FALSE(m.nested("settings"));
    CHECK(m.nest("settings", [&] { ++drawn; }));
    m.release("project-sheet"); // the open dialog closes: what was over it goes too
    CHECK_FALSE(m.anyNested());
    CHECK_FALSE(m.nest("project-sheet", [] {})); // nothing open
    REQUIRE(m.request("project-sheet"));
    CHECK_FALSE(m.nest("project-sheet", [] {})); // never over itself
}

TEST_CASE("Dialog buttons: the one that does it rightmost, Cancel beside it, auxiliary on the left edge", "[ui][kit][dialog][adr2663][adr3453]") {
    using R = ButtonRole;
    const std::vector<R> roles = {R::Primary, R::Cancel, R::Auxiliary, R::Secondary};
    CHECK(footerOrder(roles) == std::vector<std::size_t>{2, 3, 1, 0});
    CHECK(footerOrder({R::Cancel, R::Primary}) == std::vector<std::size_t>{0, 1});
    CHECK(footerOrder({R::Primary, R::Cancel}) == std::vector<std::size_t>{1, 0});
    CHECK(footerOrder({R::Destructive, R::Cancel}) == std::vector<std::size_t>{1, 0}); // a red button is where Save would be

    // 400 pt wide, 8 pt gaps, 88 pt minimum: Don't Save (aux, 100) | ... Other (88) Cancel (88) Save (88)
    const FooterPlacement p = footerLayout(roles, {40.0f, 50.0f, 100.0f, 70.0f}, 400.0f, 8.0f, 88.0f);
    CHECK(p.width == std::vector<float>{88.0f, 88.0f, 100.0f, 88.0f});
    CHECK(p.x[2] == 0.0f);                          // auxiliary: the left edge
    CHECK(p.x[0] + p.width[0] == 400.0f);           // primary: flush right
    CHECK(p.x[1] + p.width[1] + 8.0f == p.x[0]);    // Cancel just left of it
    CHECK(p.x[3] + p.width[3] + 8.0f == p.x[1]);    // the other left of Cancel
    // Too narrow: everything packs from the left, in order, never overlapping.
    const FooterPlacement tight = footerLayout(roles, {40.0f, 50.0f, 100.0f, 70.0f}, 200.0f, 8.0f, 88.0f);
    CHECK(tight.x[2] == 0.0f);
    CHECK(tight.x[3] == 108.0f);
    CHECK(tight.x[1] == 204.0f);
    CHECK(tight.x[0] == 300.0f);
}

// ---- responsive form rows (ADR-2672) ----------------------------------------------------------------------------------

TEST_CASE("A form row is side by side while it has room, and stacks the label above the field when narrow",
          "[ui][kit][layout][adr2672]") {
    using avgen::ui::kit::formRowLayout;
    // Room for the 96 pt column, 8 pt spacing and 120 pt of control: side by side, the control fills the rest.
    const auto wide = formRowLayout(400.0f, 96.0f, 50.0f, -1.0f, 120.0f, 8.0f);
    CHECK_FALSE(wide.stacked);
    CHECK(wide.controlX == 104.0f);
    CHECK(wide.controlWidth == 296.0f);
    CHECK_FALSE(wide.labelClipped);
    // A fixed-width control keeps its width while it fits, and never exceeds its room.
    CHECK(formRowLayout(400.0f, 96.0f, 50.0f, 160.0f, 120.0f, 8.0f).controlWidth == 160.0f);
    CHECK(formRowLayout(250.0f, 96.0f, 50.0f, 160.0f, 120.0f, 8.0f).controlWidth == 146.0f);
    // Below -1: the rest of the row but for that much, where a button follows it.
    CHECK(formRowLayout(400.0f, 96.0f, 50.0f, -60.0f, 120.0f, 8.0f).controlWidth == 236.0f);
    CHECK(formRowLayout(250.0f, 96.0f, 50.0f, -400.0f, 120.0f, 8.0f).controlWidth == 1.0f);
    // Just under the threshold (96 + 8 + 120 = 224): stacked, the control at the row's left, full width.
    const auto narrow = formRowLayout(223.0f, 96.0f, 50.0f, -1.0f, 120.0f, 8.0f);
    CHECK(narrow.stacked);
    CHECK(narrow.controlX == 0.0f);
    CHECK(narrow.controlWidth == 223.0f);
    CHECK(narrow.labelWidth == 223.0f);
    CHECK(formRowLayout(223.0f, 96.0f, 50.0f, 160.0f, 120.0f, 8.0f).controlWidth == 160.0f);
    // A label longer than its column is clipped side by side, and not once stacked with room for it.
    CHECK(formRowLayout(400.0f, 96.0f, 130.0f, -1.0f, 120.0f, 8.0f).labelClipped);
    CHECK_FALSE(formRowLayout(200.0f, 96.0f, 130.0f, -1.0f, 120.0f, 8.0f).labelClipped);
    // Degenerate widths never produce a zero or negative control.
    CHECK(formRowLayout(0.0f, 96.0f, 50.0f, -1.0f, 120.0f, 8.0f).controlWidth >= 1.0f);
}

TEST_CASE("Text too long for its room is cut with dots at a character boundary", "[ui][kit][layout][adr2672]") {
    using avgen::ui::kit::ellipsize;
    const auto measure = [](std::string_view s) {
        float w = 0.0f;
        for (std::size_t i = 0; i < s.size(); ++i) {
            if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
                w += 10.0f; // ten points a character
            }
        }
        return w;
    };
    CHECK(ellipsize("short", 100.0f, measure) == "short");
    CHECK(ellipsize("a long render title", 100.0f, measure) == "a long...");
    // Never inside a UTF-8 character: "é" is two bytes.
    CHECK(ellipsize("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 50.0f, measure) == "\xc3\xa9\xc3\xa9...");
    CHECK(measure(ellipsize("abcdefghijklmnop", 75.0f, measure)) <= 75.0f);
    CHECK(ellipsize("abcdef", 20.0f, measure) == "...");
}

TEST_CASE("An item goes on the same line only when it fits before the edge", "[ui][kit][layout][adr2672]") {
    using avgen::ui::kit::fitsOnLine;
    CHECK(fitsOnLine(100.0f, 8.0f, 92.0f, 200.0f));
    CHECK_FALSE(fitsOnLine(100.0f, 8.0f, 93.0f, 200.0f));
}
