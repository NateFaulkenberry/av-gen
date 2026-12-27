// Built with -fno-rtti (src/CMakeLists.txt). Keep it to the forwarder: see the header (ADR-3361).
#include "gpu/dawn_memory_dump.hpp"

#include <dawn/native/DawnNative.h>

namespace avgen::gpu {

namespace {
class Forwarder final : public dawn::native::MemoryDump {
public:
    explicit Forwarder(const DawnDumpSink& sink) : sink_(sink) {}
    void AddScalar(const char* name, const char* key, const char* units, std::uint64_t value) override {
        sink_.scalar(sink_.context, name, key, units, value);
    }
    void AddString(const char* name, const char* key, const std::string& value) override {
        sink_.string(sink_.context, name, key, value);
    }

private:
    const DawnDumpSink& sink_;
};
} // namespace

void dumpDawnMemory(WGPUDevice device, const DawnDumpSink& sink) {
    Forwarder forwarder(sink);
    dawn::native::DumpMemoryStatistics(device, &forwarder);
}

} // namespace avgen::gpu
