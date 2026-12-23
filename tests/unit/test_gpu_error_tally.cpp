// ADR-3274: a render fails on the GPU errors it raised, not on the ones its process saw before it began.

#include "gpu/error_tally.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

TEST_CASE("An error from before the work began is not the work's error", "[gpu][errors]") {
    gpu::ErrorTally tally;
    tally.total = 3;
    const gpu::ErrorWindow window(tally);
    CHECK(window.clean());
    CHECK(window.raised() == 0);

    ++tally.total;
    CHECK_FALSE(window.clean());
    CHECK(window.raised() == 1);
}

TEST_CASE("A window frame the GPU did not run does not fail the render beside it", "[gpu][errors]") {
    gpu::ErrorTally tally;
    const gpu::ErrorWindow render(tally);
    ++tally.total;
    ++tally.windowAborts;
    CHECK(render.clean());
    CHECK(tally.total == 1); // the run's count and its exit code still have it

    ++tally.total; // the render's own
    CHECK(render.raised() == 1);
}

TEST_CASE("An error window survives the count being cleared, and one never opened is clean", "[gpu][errors]") {
    gpu::ErrorTally tally;
    tally.total = 5;
    const gpu::ErrorWindow window(tally);
    tally = {};
    CHECK(window.clean());
    CHECK(gpu::ErrorWindow{}.clean());
}

// The device's count is a lifetime total, so a comparison with zero is a verdict on the process. That is right for a
// process's exit code and wrong anywhere else: in Studio the process outlives every render in it.
TEST_CASE("No renderer or render job compares the device's lifetime error count with zero", "[gpu][errors]") {
    // The exit codes of runs whose whole process is the work.
    const std::vector<std::string> exitCodes{"src/app/application.cpp", "src/app/live_profile_run.cpp",
                                             "src/app/hybrid_cli.cpp"};
    const std::regex lifetime(R"(errorCount\(\)\s*(==|!=|>)\s*0\b)");
    const fs::path root(AVGEN_SOURCE_DIR);
    std::vector<std::string> found;
    for (const auto& entry : fs::recursive_directory_iterator(root / "src")) {
        const std::string ext = entry.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".mm") {
            continue;
        }
        const std::string file = entry.path().lexically_relative(root).generic_string();
        if (std::find(exitCodes.begin(), exitCodes.end(), file) != exitCodes.end()) {
            continue;
        }
        std::ifstream in(entry.path());
        std::string line;
        for (int n = 1; std::getline(in, line); ++n) {
            if (std::regex_search(line, lifetime)) {
                found.push_back(file + ":" + std::to_string(n));
            }
        }
    }
    for (const std::string& f : found) {
        UNSCOPED_INFO(f);
    }
    CHECK(found.empty());
}
