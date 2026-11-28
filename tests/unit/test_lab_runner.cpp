// ADR-2232: the lab runner's pure helpers, through its own self-test. The one that matters most is the hidden-case
// exclusion: Catch2 runs a hidden case whenever a filter names one of its tags, and a gate that ran an
// `[.investigate]` case read a false exit 42 (coordinator rule, 2026-11-28: every tag filter ends in `~[.]`).

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>

TEST_CASE("lab runner: every tag filter it builds excludes hidden cases", "[labs][runner][adr2232]") {
    const std::filesystem::path runner = std::filesystem::path(AVGEN_SOURCE_DIR) / "tools/labs/run.py";
    const std::string cmd = "python3 \"" + runner.string() + "\" --self-test > /dev/null 2>&1";
    CHECK(std::system(cmd.c_str()) == 0);
}
