// GPU half of the OutputManager: windows, swapchains and presentation.
#include "app/output_manager.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/surface.hpp"
#include "platform/opening_layer.hpp"
#include "platform/window.hpp"
#include "rendering/output_mapper.hpp"

#include <chrono>

namespace avgen::app {

struct OutputRuntime {
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<gpu::Surface> surface; // declared after the window: destroyed first
    std::unique_ptr<platform::OpeningLayer> opening;
};

std::uint32_t Output::pixelWidth() const { return runtime ? runtime->surface->width() : 0; }

std::optional<std::vector<platform::PresentTimes::Shown>> Output::takeShownTimes() const {
    platform::PresentTimes* times = runtime ? runtime->window->presentTimes() : nullptr;
    return times != nullptr ? std::optional(times->take()) : std::nullopt;
}

platform::Window* Output::window() const { return runtime ? runtime->window.get() : nullptr; }

platform::OpeningLayer* Output::opening() const { return runtime ? runtime->opening.get() : nullptr; }

void Output::setOpening(std::unique_ptr<platform::OpeningLayer> layer) {
    if (runtime) {
        runtime->opening = std::move(layer);
    }
}

std::uint32_t Output::pixelHeight() const { return runtime ? runtime->surface->height() : 0; }

Result<void> OutputManager::makeMapper(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    if (!mapper_) {
        mapper_ = std::make_shared<rendering::OutputMapper>(context, shaders);
    }
    return mapper_->initialised() ? Result<void>{} : mapper_->init();
}

Result<void> OutputManager::prepare(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    if (auto r = makeMapper(context, shaders); !r) {
        return r;
    }
    mapper_->prepare();
    return {};
}

std::size_t OutputManager::pipelinesPending() const { return mapper_ ? mapper_->pending() : 0; }

Result<void> OutputManager::open(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    if (auto r = makeMapper(context, shaders); !r) {
        return r;
    }
    Result<void> first{};
    for (auto& o : outputs_) {
        if (!o->desc.enabled || o->open()) {
            continue;
        }
        const auto& d = o->desc;
        platform::WindowDesc wd;
        wd.title = "avgen output: " + d.name;
        wd.width = d.width;
        wd.height = d.height;
        wd.resizable = !d.fullscreen;
        wd.displayIndex = d.display;
        wd.fullscreen = d.fullscreen;
        wd.borderless = d.borderless;
        wd.alwaysOnTop = d.alwaysOnTop;
        auto runtime = std::make_shared<OutputRuntime>();
        auto window = platform::Window::create(wd);
        if (!window) {
            o->lastError = window.error().message;
            log::error("output '{}': {}", d.name, o->lastError);
            if (first) {
                first = std::unexpected(window.error());
            }
            continue;
        }
        runtime->window = std::move(*window);
        auto surface = gpu::Surface::create(context, runtime->window->metalLayer(), runtime->window->pixelWidth(),
                                            runtime->window->pixelHeight());
        if (!surface) {
            o->lastError = surface.error().message;
            log::error("output '{}': {}", d.name, o->lastError);
            if (first) {
                first = std::unexpected(surface.error());
            }
            continue;
        }
        runtime->surface = std::move(*surface);
        o->runtime = std::move(runtime);
        o->lastError.clear();
        log::info("output '{}' open: {}x{} px on display {}", d.name, o->pixelWidth(), o->pixelHeight(),
                  o->runtime->window->displayIndex());
    }
    return first;
}

void OutputManager::closeAll() {
    for (auto& o : outputs_) {
        o->runtime.reset();
    }
}

void OutputManager::closeProjectOutputs() {
    for (auto& o : outputs_) {
        if (!o->projection) {
            o->runtime.reset();
        }
    }
}

void OutputManager::pumpEvents(bool pumpQueue) {
    // Only pump when nobody else did: the shared SDL queue is drained once per frame, and the
    // window that pumps it is the one that routes events to the UI.
    if (pumpQueue) {
        platform::Window::pumpEvents(nullptr);
    }
    for (auto& o : outputs_) {
        if (!o->open()) {
            continue;
        }
        auto& rt = *o->runtime;
        const auto events = rt.window->takeEvents();
        if (rt.window->wantsClose() || (o->projection && events.escape)) {
            log::info("output '{}' closed by the user", o->desc.name);
            o->runtime.reset();
            o->desc.enabled = false;
            continue;
        }
        if (events.resized) {
            rt.surface->configure(rt.window->pixelWidth(), rt.window->pixelHeight());
        }
    }
}

Result<void> OutputManager::presentAll(gpu::Context& context, const wgpu::Texture& finalTexture, std::uint32_t width,
                                       std::uint32_t height, const wgpu::Texture* opening) {
    if (!mapper_ || !mapper_->initialised()) {
        return openCount() == 0 ? Result<void>{} : fail("OutputManager::presentAll before open");
    }
    if (!finalTexture || width == 0 || height == 0) {
        return fail("OutputManager::presentAll: empty final texture");
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.label = "final-frame-view";
    viewDesc.dimension = wgpu::TextureViewDimension::e2D;
    viewDesc.mipLevelCount = 1;
    viewDesc.arrayLayerCount = 1;
    const wgpu::TextureView sourceView = finalTexture.CreateView(&viewDesc);
    const wgpu::TextureView openingView = opening != nullptr ? opening->CreateView(&viewDesc) : sourceView;

    Result<void> first{};
    for (auto& o : outputs_) {
        if (!o->open()) {
            continue;
        }
        auto& rt = *o->runtime;
        if (rt.window->minimised() || !rt.surface->configured()) {
            continue;
        }
        // ADR-3459: still being made since the start; waiting for it here stood the whole window still behind a scene's
        // compiles (7.5 s). The window stays as it is until it is there.
        if (!mapper_->ready(rt.surface->format(), o->desc.mapping)) {
            continue;
        }
        // ADR-1089: a slow output is presented to less often rather than allowed to hold the loop.
        if (!o->pacer.due()) {
            continue;
        }
        const auto acquireStart = std::chrono::steady_clock::now();
        auto target = rt.surface->acquire();
        o->pacer.acquired(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquireStart).count());
        if (!target) {
            o->lastError = target.error().message;
            if (first) {
                first = std::unexpected(target.error());
            }
            continue;
        }
        wgpu::CommandEncoder encoder = context.device().CreateCommandEncoder();
        if (auto r = mapper_->draw(encoder, rt.opening ? sourceView : openingView, *target, rt.surface->width(), rt.surface->height(),
                                   o->desc.mapping, rt.surface->format());
            !r) {
            o->lastError = r.error().message;
            if (first) {
                first = r;
            }
            continue;
        }
        wgpu::CommandBuffer commands = encoder.Finish();
        context.queue().Submit(1, &commands);
        rt.surface->present();
        ++o->framesPresented;
        o->lastError.clear();
    }
    return first;
}

} // namespace avgen::app
