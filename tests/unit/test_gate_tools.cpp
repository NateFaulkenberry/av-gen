// ADR-2390: the gate tools' own checks (tools/gate/mainref.py's record keys, comparisons and invalidation, slowest.py).
// A Python test in a private temporary directory: no lock, no GPU, never the real reference cache.

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/wait.h>

namespace fs = std::filesystem;

TEST_CASE("gate tools: the reference record's keys, comparisons and invalidation, and the duration lister",
          "[gate][adr2390]") {
    const fs::path test = fs::path(AVGEN_SOURCE_DIR) / "tests" / "tools" / "test_gate_tools.py";
    REQUIRE(fs::exists(test));
    const std::string line = "PYTHONDONTWRITEBYTECODE=1 python3 -I '" + test.string() + "' >/dev/null 2>&1";
    const int status = std::system(line.c_str());
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("gate tools: the unlocked CPU suite waits for one of two slots and for the load to fall",
          "[gate][cputhrottle][adr2390]") {
    const fs::path test = fs::path(AVGEN_SOURCE_DIR) / "tests" / "tools" / "test_cpu_throttle.sh";
    REQUIRE(fs::exists(test));
    const std::string line = "bash '" + test.string() + "' >/dev/null 2>&1";
    const int status = std::system(line.c_str());
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
