// The Draft city batch (shaders/procedural_batch.wgsl) reads every object slot as one storage array of
// {ObjectUniforms, padding}; the padding must take the struct to exactly the slot stride, or every slot after the first is
// read from the wrong bytes. Checked from the shader's text, so it needs no GPU: growing ObjectUniforms without moving
// the padding fails here rather than as a batch whose pipelines never draw.

#include "rendering/scene_renderer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

using namespace avgen;

TEST_CASE("the batch's object slot is ObjectUniforms padded to exactly the slot stride", "[renderer][layout][tree-wind]") {
    std::ifstream in(std::filesystem::path(AVGEN_SHADER_SOURCE_DIR) / "procedural_batch.wgsl");
    REQUIRE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    const std::string src = text.str();
    std::smatch m;
    REQUIRE(std::regex_search(src, m, std::regex(R"(pad:\s*array<vec4<f32>,\s*(\d+)>)")));
    const std::size_t pad = std::stoul(m[1].str()) * 16;
    CHECK(sizeof(rendering::ObjectUniforms) + pad == rendering::SceneRenderer::kObjectStride);
}
