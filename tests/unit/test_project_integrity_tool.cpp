// tools/check_project_integrity.py reads every JSON file under examples/. A file that is not a project (a list, or an
// object whose `assets` is a list, like the kit manifests) used to make it crash instead of being passed over.
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include <sys/wait.h>

namespace fs = std::filesystem;
using nlohmann::json;

namespace {
struct Run {
    int exitCode = -1;
    std::string output;
};

Run runTool(const fs::path& root) {
    const fs::path script = fs::path(AVGEN_SOURCE_DIR) / "tools/check_project_integrity.py";
    const std::string cmd = "python3 \"" + script.string() + "\" \"" + root.string() + "\" 2>&1";
    Run run;
    FILE* pipe = popen(cmd.c_str(), "r"); // NOLINT
    REQUIRE(pipe != nullptr);
    char buffer[512];
    while (std::fgets(buffer, sizeof buffer, pipe) != nullptr) {
        run.output += buffer;
    }
    const int status = pclose(pipe);
    run.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return run;
}

void write(const fs::path& path, const json& doc) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << doc.dump(1);
}
} // namespace

TEST_CASE("the project integrity check passes over files under tests/fixtures/ that are not projects",
          "[tools][integrity]") {
    const fs::path root = fs::temp_directory_path() / ("avgen_integrity_" + std::to_string(::getpid()));
    fs::remove_all(root);
    write(root / "tests/fixtures/lists/a-list.json", json::array({1, 2, 3}));
    write(root / "tests/fixtures/kit/kit_manifest.json",
          {{"kit", "x"}, {"assets", json::array({{{"asset", "a.glb"}, {"tris", 10}}})}});
    write(root / "tests/fixtures/p/project.json", {{"format", "avgen-project"}, {"assets", {{"scene", {{"path", "p.scene.json"}}}}}});
    const Run clean = runTool(root);
    INFO(clean.output);
    CHECK(clean.output.find("Traceback") == std::string::npos);
    CHECK(clean.exitCode == 0);
    CHECK(clean.output.find("0 problem(s)") != std::string::npos);

    // and it still finds what it is for: a parameter that names an effect the project does not have
    write(root / "tests/fixtures/p/project.json",
          {{"format", "avgen-project"}, {"effects", json::array()}, {"parameters", {{"fx/ghost/amount", 1.0}}}});
    const Run orphan = runTool(root);
    INFO(orphan.output);
    CHECK(orphan.exitCode == 1);
    CHECK(orphan.output.find("name no effect") != std::string::npos);
    fs::remove_all(root);
}
