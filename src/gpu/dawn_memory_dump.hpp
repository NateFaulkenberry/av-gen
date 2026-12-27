#pragma once

// ADR-3361: the one call into Dawn that needs a subclass of a Dawn class, kept apart from everything else.
//
// The prebuilt Dawn has no RTTI, so the file that subclasses `dawn::native::MemoryDump` is built without it
// (ADR-1091). A file built that way emits its own copies of the typeinfo of every std exception its headers can
// throw, and the linker then uses those for the whole program: `catch (const std::exception&)` stops catching what
// the C++ library throws. So that file holds the subclass and nothing that could throw, and hands each row to a plain
// function.

#include <webgpu/webgpu.h>

#include <cstdint>
#include <string>

namespace avgen::gpu {

struct DawnDumpSink {
    void* context = nullptr;
    void (*scalar)(void* context, const char* name, const char* key, const char* units, std::uint64_t value) = nullptr;
    void (*string)(void* context, const char* name, const char* key, const std::string& value) = nullptr;
};

void dumpDawnMemory(WGPUDevice device, const DawnDumpSink& sink);

} // namespace avgen::gpu
