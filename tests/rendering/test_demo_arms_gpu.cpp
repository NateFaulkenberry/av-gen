// The acceptance demos (ADR-2520), end to end against the fake Claude: `tools/demo/run-demo.sh --fake both` launches
// Studio four times (c2demo, its reopen, journey, its reopen), windowed, each driving the real UI through the
// `--ui-script c2demo|journey` arm with the fake `claude` playing tests/data/studio/c2-demo.ai-script.json and
// journey.ai-script.json and the fake blender-mcp standing in for Blender. A scratch preferences folder and a scratch
// HOME under the output folder: nothing of the person's is read or written. Every step must PASS or be an honest SKIP;
// the driver exits non-zero on any FAIL or NOT RUN, and run-demo.sh exits non-zero when any launch did.
//
// In the GPU suite because each launch opens a window and renders: it runs inside the GPU lock's hold.

#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

} // namespace

TEST_CASE("the acceptance demos pass end to end against the fake Claude", "[demo-driver][studio][adr2520]") {
#if !defined(AVGEN_SOURCE_DIR) || !defined(AVGEN_BINARY_DIR)
    SKIP("needs the source and build folders (a development build)");
#else
    const fs::path source = AVGEN_SOURCE_DIR;
    const fs::path build = AVGEN_BINARY_DIR;
    if (!fs::exists(build / "tests" / "avgen_fake_claude") || !fs::exists(build / "tests" / "avgen_fake_blender_mcp") ||
        !fs::exists(build / "src" / "avgen")) {
        SKIP("the app and the fakes are not built in " + build.string());
    }
    std::error_code ec;
    const fs::path out = fs::temp_directory_path(ec) / ("avgen-demo-arms-" + std::to_string(::getpid()));
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    const std::string command = "AVGEN_BUILD='" + build.string() + "' '" + (source / "tools/demo/run-demo.sh").string() +
                                "' --fake both '" + out.string() + "' > '" + (out / "run-demo.log").string() + "' 2>&1";
    const int status = std::system(command.c_str());
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    INFO("run-demo.sh log: " << (out / "run-demo.log").string() << "\n" << slurp(out / "run-demo.log"));
    CHECK(rc == 0);
    for (const char* arm : {"c2demo", "journey"}) {
        for (const std::string& file : {std::string(arm) + "-summary.txt", std::string(arm) + "-reopen-summary.txt"}) {
            const fs::path summary = out / arm / file;
            INFO(summary.string());
            REQUIRE(fs::exists(summary));
            const std::string text = slurp(summary);
            CHECK(text.find(" 0 FAIL, 0 NOT RUN") != std::string::npos);
            CHECK(text.find("PASS") != std::string::npos);
        }
    }
    if (rc == 0) {
        fs::remove_all(out, ec); // kept on a failure, for its captures and logs
    }
#endif
}
