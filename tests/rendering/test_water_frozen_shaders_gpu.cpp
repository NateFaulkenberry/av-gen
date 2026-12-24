// The water tests draw with a frozen copy of the shaders when AVGEN_SHADER_DIR names one. A bench that ignored it read
// the working tree each time it made a renderer, so an edit saved between a test's two renders made them differ
// (docs/testing.md, entry 46).

#include "support/temp_dir.hpp"
#include "support/water_bench.hpp"
#include "support/water_shader_variant.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

using namespace avgen;
using namespace avgen::testsupport;
namespace fs = std::filesystem;

namespace {

// Sets AVGEN_SHADER_DIR for a scope and puts back what the run was started with.
class ShaderDirFor {
public:
    explicit ShaderDirFor(const fs::path& dir) {
        if (const char* was = std::getenv("AVGEN_SHADER_DIR")) {
            was_ = was;
        }
        setenv("AVGEN_SHADER_DIR", dir.c_str(), 1);
    }
    ~ShaderDirFor() {
        if (was_) {
            setenv("AVGEN_SHADER_DIR", was_->c_str(), 1);
        } else {
            unsetenv("AVGEN_SHADER_DIR");
        }
    }
    ShaderDirFor(const ShaderDirFor&) = delete;
    ShaderDirFor& operator=(const ShaderDirFor&) = delete;

private:
    std::optional<std::string> was_;
};

} // namespace

TEST_CASE("the water bench draws with the frozen shader folder a run was given", "[gpu][renderer][water][frozen-shaders]") {
    if (!fs::is_regular_file(qaWaterScene())) {
        SKIP("the water QA scene is not present");
    }
    // The frozen copy's water is one flat colour the live shader cannot draw.
    const fs::path frozen = processTempDir() / "frozen-shaders";
    fs::remove_all(frozen);
    fs::copy(waterShaderDir(), frozen, fs::copy_options::recursive);
    const std::string live = readWaterShaderSource();
    const std::string marked = replaceOnce(live, "out.color = vec4<f32>(color, alpha);",
                                           "out.color = vec4<f32>(7.0, 0.0, 3.0, 1.0);");
    std::ofstream(frozen / "water.wgsl", std::ios::trunc) << marked;

    WaterBench bench = WaterBench::make(128, 88);
    bench.aim({40.0f, 6.0f, -86.0f}, {12.0f, 6.5f, -108.0f});
    bench.hold(12.0);
    const auto flat = [](const gpu::ImageF& img) {
        std::size_t n = 0;
        for (std::size_t p = 0; p < img.rgba.size(); p += 4) {
            n += img.rgba[p] == 7.0f && img.rgba[p + 1] == 0.0f && img.rgba[p + 2] == 3.0f ? 1 : 0;
        }
        return n;
    };
    WaterBench::Arm tree = bench.arm();
    CHECK(flat(bench.render(tree)) == 0);
    {
        const ShaderDirFor given(frozen);
        CHECK(readWaterShaderSource() == marked);
        WaterBench::Arm arm = bench.arm();
        CHECK(flat(bench.render(arm)) > 1000);
    }
    CHECK(readWaterShaderSource() == live);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("every water test takes its shaders from the folder a run was given", "[water][frozen-shaders]") {
    std::size_t read = 0;
    for (const char* folder : {"tests/rendering", "tests/support"}) {
        for (const auto& entry : fs::directory_iterator(fs::path(AVGEN_SOURCE_DIR) / folder)) {
            const std::string name = entry.path().filename().string();
            if (!entry.is_regular_file() || name == "water_shader_variant.hpp" || name == "test_water_frozen_shaders_gpu.cpp") {
                continue; // the first is where the folder is chosen
            }
            std::ifstream in(entry.path());
            std::stringstream text;
            text << in.rdbuf();
            if (name.find("water") == std::string::npos && text.str().find("[water]") == std::string::npos) {
                continue;
            }
            ++read;
            INFO(name << " names the source tree's shaders itself; use waterShaderDir()");
            CHECK(text.str().find("AVGEN_SHADER_SOURCE_DIR") == std::string::npos);
        }
    }
    CHECK(read >= 17);
}
