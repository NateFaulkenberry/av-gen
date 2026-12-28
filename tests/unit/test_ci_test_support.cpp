// The CI test jobs run the test binary on a runner that did not build it, with the helpers unpacked from what
// tools/ci/test-support.sh packed. A helper the test targets build but that is not packed is missing there, and every
// case that runs it fails with "No such file or directory" -- never in a local run. The script packs the list
// tests/CMakeLists.txt writes, so a helper is packed when, and only when, it is declared through avgen_test_helper.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>

namespace {

std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("CI packs every helper executable the test targets build", "[ci]") {
    const std::filesystem::path root = AVGEN_SOURCE_DIR;
    const std::string cmake = slurp(root / "tests" / "CMakeLists.txt");
    const std::string script = slurp(root / "tools" / "ci" / "test-support.sh");
    REQUIRE_FALSE(cmake.empty());
    REQUIRE_FALSE(script.empty());
    // The list is written by CMake and read by the script.
    CHECK(cmake.find("test-helpers.txt") != std::string::npos);
    CHECK(script.find("test-helpers.txt") != std::string::npos);
    std::set<std::string> helpers;
    const std::regex exe(R"(add_executable\((avgen_(?:fake_[a-z_]+|attach_helper|gpulock_probe|pref_writer))\b)");
    for (auto it = std::sregex_iterator(cmake.begin(), cmake.end(), exe); it != std::sregex_iterator(); ++it) {
        helpers.insert((*it)[1].str());
    }
    REQUIRE(helpers.size() >= 4);
    for (const std::string& h : helpers) {
        INFO(h << " is built by tests/CMakeLists.txt but not declared through avgen_test_helper, so CI does not pack it");
        CHECK(std::regex_search(cmake, std::regex("avgen_test_helper\\([A-Z_]+ " + h + "\\)")));
    }
}
