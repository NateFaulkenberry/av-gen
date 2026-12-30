#include "rendering/surface_shaders.hpp"

#include "core/log.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/resource_stats.hpp"
#include "shaders/shader_safety.hpp"
#include "shaders/surface_shader.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

namespace avgen::rendering {

SurfaceShaders::SurfaceShaders(gpu::Context& context, gpu::ShaderLibrary& shaders, Builder builder)
    : context_(context), shaders_(shaders), builder_(std::move(builder)) {}

void SurfaceShaders::reset() {
    entries_.clear();
    litSource_.clear();
}

void SurfaceShaders::build(Entry& entry, const shaders::ShaderLayer& layer) {
    auto v = std::make_shared<Version>();
    v->version = layer.version;
    v->serial = nextSerial_++;
    entry.next = v;
    const auto uniform = [&](std::uint64_t size, const char* label) {
        wgpu::BufferDescriptor d{};
        d.label = label;
        d.size = size;
        d.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        return context_.device().CreateBuffer(&d);
    };
    v->inputsSize = layer.layout.size;
    v->std = uniform(sizeof(shaders::StdUniforms), "surface-shader-std");
    v->inputs = uniform(v->inputsSize, "surface-shader-inputs");
    if (litSource_.empty()) {
        litSource_ = shaders_.loadSource("pbr.wgsl").value_or(std::string());
    }
    auto source = shaders::spliceSurfaceIntoLitShader(litSource_, layer.parsed.description, layer.parsed.body);
    if (!source) {
        v->error = source.error().message;
        return;
    }
    auto module = shaders_.compile(*source, "surface:" + layer.name);
    if (!module) {
        const auto found = shaders::mapCompilerMessages(module.error().message, *source, layer.parsed);
        v->error = found.empty() ? module.error().message
                   : found.front().line == 0
                       ? found.front().message
                       : fmt::format("line {}: {}", found.front().line, found.front().message);
        return;
    }
    v->module = *module;
}

void SurfaceShaders::startVariants(const std::shared_ptr<Version>& v, const std::string& name, std::uint32_t variants) {
    if (!v->module || !v->error.empty()) {
        return;
    }
    for (std::size_t i = 0; i < kVariants; ++i) {
        if ((variants & (1u << i)) == 0u || v->started[i]) {
            continue;
        }
        v->started[i] = true;
        const std::string label = "surface shader '" + name + "'";
        const bool ok = builder_(v->module, i, [&](const wgpu::RenderPipelineDescriptor& d) {
            gpu::notePipelineStart(label);
            ++v->pending;
            static_cast<void>(gpu::pipelineCountersNoteAsync());
            const auto began = std::chrono::steady_clock::now();
            context_.device().CreateRenderPipelineAsync(
                &d, wgpu::CallbackMode::AllowProcessEvents,
                [v, i, label, began, device = context_.device()](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline,
                                                                  wgpu::StringView message) {
                    --v->pending;
                    if (status != wgpu::CreatePipelineAsyncStatus::Success || !pipeline) {
                        v->error = gpu::Context::toString(message);
                        return;
                    }
                    gpu::retainPipeline(device, pipeline);
                    v->pipelines[i] = std::move(pipeline);
                    log::info("{}: ready after {:.1f} ms", label,
                              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
                });
        });
        if (!ok) {
            v->error = "its pipeline could not be described";
            return;
        }
    }
}

void SurfaceShaders::promote(Entry& entry, std::uint32_t variants) {
    if (!entry.next || entry.next->pending > 0) {
        return;
    }
    if (!entry.next->error.empty()) {
        return; // the last good version, if any, keeps drawing
    }
    for (std::size_t i = 0; i < kVariants; ++i) {
        if ((variants & (1u << i)) != 0u && !entry.next->pipelines[i]) {
            return;
        }
    }
    entry.good = std::move(entry.next);
    entry.next.reset();
}

void SurfaceShaders::sync(const shaders::ShaderLayerSet* layers, const std::map<std::uint32_t, std::uint32_t>& used, bool wait) {
    std::map<std::uint32_t, const shaders::ShaderLayer*> present;
    if (layers != nullptr) {
        for (const auto& layer : layers->layers()) {
            if (layer->stage == shaders::LayerStage::Surface) {
                present[layer->id] = layer.get();
            }
        }
    }
    std::erase_if(entries_, [&](const auto& e) { return !present.contains(e.first); });
    for (const auto& [id, layer] : present) {
        const auto u = used.find(id);
        if (u == used.end()) {
            continue; // on nothing that draws; built the first frame it is
        }
        if (!entries_.contains(id) && entries_.size() >= kMaxSurfaces) {
            if (!warnedLimit_) {
                log::warn("more than {} surface shaders in one scene; '{}' and any after it draw the model's own material",
                          kMaxSurfaces, layer->name);
                warnedLimit_ = true;
            }
            continue;
        }
        Entry& entry = entries_[id];
        entry.name = layer->name;
        const std::uint64_t have = entry.next ? entry.next->version : entry.good ? entry.good->version : 0;
        if (have != layer->version) {
            build(entry, *layer);
        }
        for (const auto& v : {entry.next, entry.good}) {
            if (v) {
                startVariants(v, entry.name, u->second);
            }
        }
        if (wait) {
            // A render draws the surface or stops: a frame drawn plain because a compile was slow would make the picture
            // depend on the machine.
            while ((entry.next && entry.next->pending > 0) || (entry.good && entry.good->pending > 0)) {
                context_.processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        promote(entry, u->second);
        if (entry.next && !entry.next->error.empty() && !entry.next->reported) {
            entry.next->reported = true;
            log::error("surface shader '{}': {}; {}", layer->name, entry.next->error,
                       entry.good ? "its last good version stays" : "the model keeps its own material");
        }
        // The version that matches the layer takes this frame's values; an older one keeps the last it was given.
        for (const auto& v : {entry.next, entry.good}) {
            if (v && v->version == layer->version && v->error.empty()) {
                std::vector<std::uint8_t> bytes = layer->packedInputs;
                bytes.resize(v->inputsSize, 0);
                gpu::writeBuffer(context_.queue(), v->inputs, 0, bytes.data(), bytes.size());
            }
            if (v && v->std) {
                gpu::writeBuffer(context_.queue(), v->std, 0, &layer->std, sizeof(layer->std));
            }
        }
    }
}

const SurfaceShaders::Version* SurfaceShaders::ready(std::uint32_t id, std::size_t variant) const {
    const auto it = entries_.find(id);
    return it != entries_.end() && it->second.good && it->second.good->pipelines[variant] ? it->second.good.get() : nullptr;
}

std::size_t SurfaceShaders::pending() const {
    return static_cast<std::size_t>(std::count_if(entries_.begin(), entries_.end(), [](const auto& e) {
        return (e.second.next && e.second.next->pending > 0) || (e.second.good && e.second.good->pending > 0);
    }));
}

std::string SurfaceShaders::failure() const {
    for (const auto& [id, e] : entries_) {
        for (const auto& v : {e.good, e.next}) {
            if (v && !v->error.empty() && (v == e.good || !e.good)) {
                return e.name + ": " + v->error;
            }
        }
    }
    return {};
}

} // namespace avgen::rendering
