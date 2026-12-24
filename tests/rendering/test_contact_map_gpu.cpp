// The contact map (ADR-3230): what the device it is drawn on allows.
#include "gpu/context.hpp"
#include <catch2/catch_test_macros.hpp>
#include <iostream>

using namespace avgen;

// Hidden: a reading, not a check. The number of textures one shader stage may read decides where the contact map binds.
TEST_CASE("the device's limits that the contact map is planned against", "[.][contact-limits][gpu]") {
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    const auto& l = (*ctx)->capabilities().limits;
    std::cout << "sampled textures per stage " << l.maxSampledTexturesPerShaderStage << "\nsamplers per stage "
              << l.maxSamplersPerShaderStage << "\nstorage textures per stage " << l.maxStorageTexturesPerShaderStage
              << "\nstorage buffers per stage " << l.maxStorageBuffersPerShaderStage << "\nuniform buffers per stage "
              << l.maxUniformBuffersPerShaderStage << "\nbindings per group " << l.maxBindingsPerBindGroup
              << "\nbind groups " << l.maxBindGroups << "\ntexture 2D " << l.maxTextureDimension2D << "\ntexture layers "
              << l.maxTextureArrayLayers << "\n";
}
