#include "gpu/resource_stats.hpp"

#include <dawn/native/DawnNative.h>

#include "gpu/dawn_memory_dump.hpp"
#include "gpu/pipeline_compile.hpp"

#include <algorithm>
#include <atomic>
#include <map>

namespace avgen::gpu {

namespace {
std::atomic<std::uint64_t> gRenderPipelines{0};
std::atomic<std::uint64_t> gComputePipelines{0};
std::atomic<std::uint64_t> gShaderModules{0};

// Collects Dawn's per-object dump: one entry per object name ("<prefix>/texture_<id>", ...), its size and strings.
struct Collector {
    struct Entry {
        std::uint64_t bytes = 0;
        std::map<std::string, std::string, std::less<>> strings;
    };
    std::map<std::string, Entry, std::less<>> entries;

    DawnDumpSink sink() {
        return {this,
                [](void* self, const char* name, const char* key, const char* units, std::uint64_t value) {
                    if (std::string_view(key) == dawn::native::MemoryDump::kNameSize &&
                        std::string_view(units) == dawn::native::MemoryDump::kUnitsBytes) {
                        static_cast<Collector*>(self)->entries[name].bytes += value;
                    }
                },
                [](void* self, const char* name, const char* key, const std::string& value) {
                    static_cast<Collector*>(self)->entries[name].strings[key] = value;
                }};
    }
};
} // namespace

PipelineCounters pipelineCounters() {
    return {gRenderPipelines.load(std::memory_order_relaxed), gComputePipelines.load(std::memory_order_relaxed),
            gShaderModules.load(std::memory_order_relaxed)};
}

void noteShaderModuleCreated() { gShaderModules.fetch_add(1, std::memory_order_relaxed); }

std::uint64_t pipelineCountersNoteAsync() { return gRenderPipelines.fetch_add(1, std::memory_order_relaxed) + 1; }

wgpu::RenderPipeline createRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc) {
    gRenderPipelines.fetch_add(1, std::memory_order_relaxed);
    return compileRenderPipeline(device, desc); // ADR-1562: on Dawn's workers, the waiting thread responsive
}

std::uint64_t pipelineCountersNoteAsyncCompute() {
    return gComputePipelines.fetch_add(1, std::memory_order_relaxed) + 1;
}

wgpu::ComputePipeline createComputePipeline(const wgpu::Device& device, const wgpu::ComputePipelineDescriptor* desc) {
    gComputePipelines.fetch_add(1, std::memory_order_relaxed);
    return compileComputePipeline(device, desc);
}

MemoryReport memoryReport(const wgpu::Device& device, std::size_t largestCount) {
    MemoryReport r;
    if (!device) {
        return r;
    }
    const dawn::native::MemoryUsageInfo info = dawn::native::ComputeEstimatedMemoryUsageInfo(device.Get());
    r.available = true;
    r.totalBytes = info.totalUsage;
    r.textureBytes = info.texturesUsage;
    r.depthStencilBytes = info.depthStencilTexturesUsage;
    r.bufferBytes = info.buffersUsage;
    Collector dump;
    dumpDawnMemory(device.Get(), dump.sink());
    for (const auto& [name, entry] : dump.entries) {
        const bool texture = name.find("texture") != std::string::npos;
        const bool buffer = name.find("buffer") != std::string::npos;
        if (texture) {
            ++r.textures;
            std::string detail;
            std::string label;
            bool attachment = false;
            for (const auto& [key, value] : entry.strings) {
                if (key == "label") {
                    label = value;
                } else {
                    detail += (detail.empty() ? "" : " ") + key + "=" + value;
                    if (key == "usage" && value.find("RenderAttachment") != std::string::npos) {
                        attachment = true;
                    }
                }
            }
            if (attachment) {
                r.renderTargetBytes += entry.bytes;
            }
            r.largest.push_back({label.empty() ? name : label, entry.bytes, detail});
        } else if (buffer) {
            ++r.buffers;
        }
    }
    std::stable_sort(r.largest.begin(), r.largest.end(), [](const auto& a, const auto& b) { return a.bytes > b.bytes; });
    if (r.largest.size() > largestCount) {
        r.largest.resize(largestCount);
    }
    return r;
}

} // namespace avgen::gpu
