#include "platform/opening_layer.hpp"

#ifndef __APPLE__

#include <chrono>

namespace avgen::platform {

struct OpeningLayer::Impl {};
std::unique_ptr<OpeningLayer> OpeningLayer::create(void*, bool, double) { return nullptr; }
OpeningLayer::OpeningLayer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OpeningLayer::~OpeningLayer() = default;
void OpeningLayer::resize(std::uint32_t, std::uint32_t) {}
void OpeningLayer::arrive(double, double) {}
double OpeningLayer::now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
OpeningLayer::Counts OpeningLayer::counts() const { return {}; }

} // namespace avgen::platform

#endif
