#include "core/frame_laps.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <thread>

using avgen::core::FrameLaps;

TEST_CASE("a slow frame's laps add up to the frame, and a wait is told from work", "[core][frame-laps]") {
    FrameLaps laps;
    laps.beginAt(1000.0, 50.0);
    laps.lapAt("frame cap", 1030.0, 50.0);
    laps.lapAt("interface", 1030.5, 50.5);
    laps.lapAt("submit", 1047.0, 50.6);
    laps.lapAt("bookkeeping", 1050.0, 53.6);
    CHECK(laps.describe() == "50.0 ms, the thread ran 3.6: frame cap 30.0 (ran 0.0), submit 16.5 (ran 0.1), "
                             "bookkeeping 3.0 (ran 3.0), the rest 0.5 (ran 0.5)");
    laps.beginAt(0.0, 0.0);
    laps.lapAt("frame cap", 0.5, 0.0);
    CHECK(laps.describe() == "0.5 ms, the thread ran 0.0: the rest 0.5 (ran 0.0)");
}

TEST_CASE("laps cost nothing until asked for, and a sleep does not count as running", "[core][frame-laps]") {
    FrameLaps laps;
    laps.begin(false);
    laps.lap("nothing");
    CHECK(laps.describe() == "0.0 ms, the thread ran 0.0: the rest 0.0 (ran 0.0)");
    laps.begin(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    laps.lap("sleep");
    const std::string said = laps.describe();
    const auto at = said.find("sleep ");
    REQUIRE(at != std::string::npos);
    CHECK(std::atof(said.c_str() + at + 6) >= 30.0);
    CHECK(std::atof(said.c_str() + said.find("(ran ", at) + 5) < 10.0);
}
