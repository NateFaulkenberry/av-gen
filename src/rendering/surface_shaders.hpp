#pragma once

// The GPU side of the surface shaders (ADR-3345): for each shader layer of the stage "surface", its lit module, the
// pipelines the models wearing it need, and its two uniform buffers. A new version builds beside the last good one,
// which keeps drawing until the new one is ready (or fails).

#include "core/error.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "shaders/shader_layers.hpp"
#include "shaders/surface_shader.hpp"

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace avgen::rendering {

class SurfaceShaders {
public:
    static constexpr std::size_t kVariants = 3;      // LitVariant: opaque, opaque two-sided, blended
    static constexpr std::size_t kMaxSurfaces = shaders::kMaxSurfaceShaders;
    using Start = std::function<void(const wgpu::RenderPipelineDescriptor&)>;
    // Makes the descriptor of one variant from the module and starts it. False when it cannot.
    using Builder = std::function<bool(const wgpu::ShaderModule& module, std::size_t variant, const Start& start)>;

    struct Version {
        std::uint64_t version = 0;
        std::uint64_t serial = 0; // unique, so a bind group can be keyed by it
        wgpu::ShaderModule module;
        std::array<wgpu::RenderPipeline, kVariants> pipelines;
        std::array<bool, kVariants> started{};
        int pending = 0;
        std::string error;
        bool reported = false; // its error is in the log
        wgpu::Buffer std;
        wgpu::Buffer inputs;
        std::uint64_t inputsSize = 0;
    };

    SurfaceShaders(gpu::Context& context, gpu::ShaderLibrary& shaders, Builder builder);

    // `used`: layer id -> bits of the variants this frame's models need. Builds what is missing, and writes the uniforms.
    // `wait` holds the frame until every one has landed (renders and captures); a live frame passes false.
    void sync(const shaders::ShaderLayerSet* layers, const std::map<std::uint32_t, std::uint32_t>& used, bool wait);

    // What to draw a model wearing layer `id` with, or null while nothing of it is ready (the plain material then).
    [[nodiscard]] const Version* ready(std::uint32_t id, std::size_t variant) const;
    [[nodiscard]] std::size_t pending() const;
    // The first layer that failed and has no earlier version to fall back on: "name: message", or empty.
    [[nodiscard]] std::string failure() const;
    void reset(); // the engine's own shader files were reloaded

private:
    struct Entry {
        std::string name;
        std::shared_ptr<Version> good;
        std::shared_ptr<Version> next;
    };
    void build(Entry& entry, const shaders::ShaderLayer& layer);
    void startVariants(const std::shared_ptr<Version>& v, const std::string& name, std::uint32_t variants);
    void promote(Entry& entry, std::uint32_t variants);

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    Builder builder_;
    std::string litSource_;
    std::map<std::uint32_t, Entry> entries_;
    std::uint64_t nextSerial_ = 1;
    bool warnedLimit_ = false;
};

} // namespace avgen::rendering
