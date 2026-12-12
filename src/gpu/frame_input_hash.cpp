#include "gpu/frame_input_hash.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

namespace avgen::gpu::frameinput {

namespace {

struct Site {
    std::uint64_t uploads = 0;
    std::uint64_t bytes = 0;
    std::uint64_t sum = 0; // order-independent: uploads may come from more than one thread
};

struct State {
    std::mutex mutex;
    std::FILE* out = nullptr;
    bool open = false;
    std::uint64_t frame = 0;
    std::map<std::string, Site> sites;

    ~State() { flush(); if (out) std::fclose(out); }

    void flush() {
        if (!out || !open) {
            return;
        }
        std::fprintf(out, "{\"frame\":%llu,\"sites\":{", static_cast<unsigned long long>(frame));
        bool first = true;
        for (const auto& [name, s] : sites) {
            std::fprintf(out, "%s\"%s\":\"%llu:%llu:%016llx\"", first ? "" : ",", name.c_str(),
                         static_cast<unsigned long long>(s.uploads), static_cast<unsigned long long>(s.bytes),
                         static_cast<unsigned long long>(s.sum));
            first = false;
        }
        std::fprintf(out, "}}\n");
        std::fflush(out);
        sites.clear();
        open = false;
    }
};

State& state() {
    static State s;
    return s;
}

std::uint64_t fnv(const void* data, std::size_t size, std::uint64_t h) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}

} // namespace

bool enabled() {
    static const bool on = [] {
        const char* path = std::getenv("AVGEN_FRAME_INPUT_HASH");
        if (path == nullptr || *path == '\0') {
            return false;
        }
        state().out = std::fopen(path, "w");
        return state().out != nullptr;
    }();
    return on;
}

void beginFrame(std::uint64_t renderIndex) {
    if (!enabled()) {
        return;
    }
    State& s = state();
    const std::lock_guard lock(s.mutex);
    s.flush();
    s.frame = renderIndex;
    s.open = true;
}

void record(std::source_location where, std::uint64_t offset, const void* data, std::size_t size) {
    State& s = state();
    std::uint64_t h = 14695981039346656037ull;
    h = fnv(&offset, sizeof offset, h);
    h = fnv(&size, sizeof size, h);
    if (data != nullptr) {
        h = fnv(data, size, h);
    }
    std::string name = where.file_name();
    if (const auto slash = name.rfind('/'); slash != std::string::npos) {
        name = name.substr(slash + 1);
    }
    name += ":" + std::to_string(where.line());
    const std::lock_guard lock(s.mutex);
    Site& site = s.sites[name];
    ++site.uploads;
    site.bytes += size;
    site.sum += h;
}

} // namespace avgen::gpu::frameinput
