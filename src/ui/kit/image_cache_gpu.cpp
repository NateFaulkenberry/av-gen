#include "ui/kit/image_cache_gpu.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"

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

} // namespace

std::unique_ptr<TextureSink> makeGpuTextureSink(gpu::Context& context) {
    return std::make_unique<GpuTextureSink>(context);
}

} // namespace avgen::ui::kit
