// ADR-2701: a sequence render that exits 5 (the GPU did not run its commands) is started again with --resume.
// The "render" here is /bin/sh: its script writes a frame, fails with 5 the first time and succeeds the second.

#include "app/render_supervisor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen::app;
namespace fs = std::filesystem;

namespace {

std::optional<int> runScript(const std::string& script, const fs::path& frames, bool noSupervise = false) {
    SupervisedRun options;
    options.render = frames;
    options.noSupervise = noSupervise;
    std::string sh = "/bin/sh", c = "-c", s = script;
    std::vector<char*> argv{sh.data(), c.data(), s.data()};
    unsetenv("AVGEN_SUPERVISED");
    setenv("AVGEN_GPU_RESTART_PAUSE", "0", 1);
    const auto code = superviseSequenceRender(options, static_cast<int>(argv.size()), argv.data());
    unsetenv("AVGEN_SUPERVISED");
    return code;
}

} // namespace

TEST_CASE("a render that exits 5 is run again with --resume until it finishes", "[supervisor][adr2701]") {
    const fs::path dir = fs::temp_directory_path() / "avgen_supervisor_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path frames = dir / "frames";
    fs::create_directories(frames);
    // $0 is "--resume" on the second run
    const std::string script = "if [ \"$0\" = --resume ]; then touch " + (frames / "f1").string() + "; exit 0; fi; touch " +
                               (frames / "f0").string() + "; exit 5";
    const auto code = runScript(script, frames);
    REQUIRE(code.has_value());
    CHECK(*code == 0);
    CHECK(fs::exists(frames / "f1"));
    fs::remove_all(dir);
}

TEST_CASE("a render that fails another way is not run again, and one that makes no progress gives up", "[supervisor][adr2701]") {
    const fs::path dir = fs::temp_directory_path() / "avgen_supervisor_test2";
    fs::remove_all(dir);
    fs::create_directories(dir / "frames");
    CHECK(runScript("exit 7", dir / "frames") == 7);
    CHECK(runScript("exit 5", dir / "frames") == 5); // eight exits of 5 with nothing new on disk
    CHECK_FALSE(runScript("exit 5", dir / "frames", true).has_value()); // --no-supervise: the caller renders itself
    fs::remove_all(dir);
}
