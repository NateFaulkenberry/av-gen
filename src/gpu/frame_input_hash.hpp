#pragma once

// A diagnostic for a frame that differs between two otherwise identical offline renders: with AVGEN_FRAME_INPUT_HASH=<path>
// set, every buffer the renderer uploads through gpu::writeBuffer is hashed at the point it is handed to the queue, and one
// JSON line per render call lists, per upload site (file:line), how many uploads were made and an order-independent hash of
// their offsets, sizes and bytes. Two runs of the same range then compare line by line: a frame whose image differs and
// whose site hash differs names the upload that carried the different input; an image difference with every site equal
// points past the CPU inputs (a GPU-side state, or an upload this does not cover).
//
// Off by default and free when off: `enabled()` is one cached load, and writeBuffer is then exactly Queue::WriteBuffer. Not
// covered: textures written with WriteTexture, buffers filled through MappedAtCreation, and what the GPU computes.

#include <webgpu/webgpu_cpp.h>

#include <cstddef>
#include <cstdint>
#include <source_location>

namespace avgen::gpu {

namespace frameinput {

[[nodiscard]] bool enabled();                                              // AVGEN_FRAME_INPUT_HASH is set (read once)
void beginFrame(std::uint64_t renderIndex);                                // closes the previous line, starts this render call
void record(std::source_location where, std::uint64_t offset, const void* data, std::size_t size);

} // namespace frameinput

// Queue::WriteBuffer, hashed when the diagnostic is on.
inline void writeBuffer(const wgpu::Queue& queue, const wgpu::Buffer& buffer, std::uint64_t offset, const void* data,
                        std::size_t size, std::source_location where = std::source_location::current()) {
    if (frameinput::enabled()) {
        frameinput::record(where, offset, data, size);
    }
    queue.WriteBuffer(buffer, offset, data, size);
}

} // namespace avgen::gpu
