// ADR-3412: a file handed to the app reaches a window, whether it was dropped on one or opened from Finder.

#include "platform/drop_route.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>

using avgen::platform::dropWindow;

TEST_CASE("A file from Finder names no window and is the main window's", "[platform][package][adr3412]") {
    const std::array<std::uint32_t, 3> live{4, 7, 9};
    CHECK(dropWindow(0, live) == 0);
    CHECK(dropWindow(4, live) == 0);
    CHECK(dropWindow(9, live) == 2);
    CHECK_FALSE(dropWindow(5, live).has_value()); // the window it was dropped on has closed
    CHECK_FALSE(dropWindow(0, {}).has_value());
}
