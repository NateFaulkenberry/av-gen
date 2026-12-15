#include "ui/kit/image_cache_gpu.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace avgen::ui::kit {

namespace {

class GpuTextureSink final : public TextureSink {
public:
    explicit GpuTextureSink(gpu::Context& context) : context_(context) {}

    std::uint64_t create(std::uint32_t width, std::uint32_t height) override {
        wgpu::TextureDescriptor desc{};
        desc.label = "kit-image-cache";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {width, height, 1};
        desc.format = wgpu::TextureFormat::RGBA8Unorm;
        texture_ = context_.device().CreateTexture(&desc);
        if (!texture_) {
            log::warn("image cache: cannot create the {}x{} texture; thumbnails show their kind instead", width,
                      height);
            return 0;
        }
        view_ = texture_.CreateView();
        return reinterpret_cast<std::uint64_t>(view_.Get());
    }

    void write(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
               const std::uint8_t* rgba) override {
        if (!texture_ || width == 0 || height == 0) {
            return;
        }
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = texture_;
        dst.origin = {x, y, 0};
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = width * 4;
        layout.rowsPerImage = height;
        const wgpu::Extent3D extent{width, height, 1};
        context_.queue().WriteTexture(&dst, rgba, static_cast<std::size_t>(width) * height * 4, &layout, &extent);
    }

private:
    gpu::Context& context_;
    wgpu::Texture texture_;
    wgpu::TextureView view_;
};

struct PoolEntry {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    wgpu::Texture texture;
    wgpu::TextureView view;
    bool inUse = false;
};

class PoolImpl final : public GpuTexturePool, public std::enable_shared_from_this<PoolImpl> {
public:
    explicit PoolImpl(gpu::Context& context) : context_(context) {}
    std::unique_ptr<TextureSink> acquire() override;

    gpu::Context& context_;
    std::mutex mutex_;
    std::vector<std::unique_ptr<PoolEntry>> entries_;
};

class PooledSink final : public TextureSink {
public:
    explicit PooledSink(std::shared_ptr<PoolImpl> pool) : pool_(std::move(pool)) {}
    ~PooledSink() override {
        if (entry_ != nullptr) {
            std::lock_guard lock(pool_->mutex_);
            entry_->inUse = false;
        }
    }
    std::uint64_t create(std::uint32_t width, std::uint32_t height) override {
        std::lock_guard lock(pool_->mutex_);
        for (auto& e : pool_->entries_) {
            if (!e->inUse && e->width == width && e->height == height) {
                e->inUse = true;
                entry_ = e.get();
                return reinterpret_cast<std::uint64_t>(entry_->view.Get());
            }
        }
        wgpu::TextureDescriptor desc{};
        desc.label = "kit-clip-player";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {width, height, 1};
        desc.format = wgpu::TextureFormat::RGBA8Unorm;
        auto e = std::make_unique<PoolEntry>();
        e->texture = pool_->context_.device().CreateTexture(&desc);
        if (!e->texture) {
            log::warn("clip player: cannot create the {}x{} texture", width, height);
            return 0;
        }
        e->view = e->texture.CreateView();
        e->width = width;
        e->height = height;
        e->inUse = true;
        entry_ = e.get();
        pool_->entries_.push_back(std::move(e));
        return reinterpret_cast<std::uint64_t>(entry_->view.Get());
    }
    void write(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
               const std::uint8_t* rgba) override {
        if (entry_ == nullptr || width == 0 || height == 0) {
            return;
        }
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = entry_->texture;
        dst.origin = {x, y, 0};
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = width * 4;
        layout.rowsPerImage = height;
        const wgpu::Extent3D extent{width, height, 1};
        pool_->context_.queue().WriteTexture(&dst, rgba, static_cast<std::size_t>(width) * height * 4, &layout, &extent);
    }

private:
    std::shared_ptr<PoolImpl> pool_;
    PoolEntry* entry_ = nullptr;
};

std::unique_ptr<TextureSink> PoolImpl::acquire() { return std::make_unique<PooledSink>(shared_from_this()); }

} // namespace

std::shared_ptr<GpuTexturePool> makeGpuTexturePool(gpu::Context& context) { return std::make_shared<PoolImpl>(context); }

std::unique_ptr<TextureSink> makeGpuTextureSink(gpu::Context& context) {
    return std::make_unique<GpuTextureSink>(context);
}

} // namespace avgen::ui::kit
