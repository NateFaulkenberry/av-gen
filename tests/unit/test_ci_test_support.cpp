// The CI sanitizer jobs run the test binary on a runner that did not build it, with the helpers unpacked from
// tools/ci/test-support.sh. A helper the test targets build but the script does not pack is missing there, and every case
// that copies it fails with "No such file or directory" -- only under the sanitizers, never in a local run.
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
    std::set<std::string> helpers;
    const std::regex exe(R"(add_executable\((avgen_(?:fake_[a-z_]+|attach_helper|gpulock_probe))\b)");
    for (auto it = std::sregex_iterator(cmake.begin(), cmake.end(), exe); it != std::sregex_iterator(); ++it) {
        helpers.insert((*it)[1].str());
    }
    REQUIRE(helpers.size() >= 4);
    for (const std::string& h : helpers) {
        INFO(h << " is built by tests/CMakeLists.txt but not packed by tools/ci/test-support.sh");
        CHECK(std::regex_search(script, std::regex("\\b" + h + "\\b")));
    }
}
