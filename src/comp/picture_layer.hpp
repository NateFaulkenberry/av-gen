#pragma once

// The picture layer (ADR-3410): an image file with transparency over the finished picture, a logo or a wordmark.
//
// It is one quad, as a shape is; what differs is that its pixels come from a texture of its own. The file is decoded here,
// on the CPU, when the layer is given it, so that nothing is read while a frame is drawn: the renderer only uploads what
// is ready. Layers of one file share what was decoded.

#include "comp/layer.hpp"

#include <filesystem>
#include <memory>

namespace avgen::comp {

// A decoded image, ready to upload: 8-bit RGBA in display colours, multiplied by alpha, with every smaller size below it.
struct Picture {
    std::uint32_t width = 0; // of levels[0]
    std::uint32_t height = 0;
    std::vector<std::vector<std::uint8_t>> levels;
    std::uint32_t fileWidth = 0;
    std::uint32_t fileHeight = 0;
    std::vector<std::string> notes; // what of the file was not used as it is, in words
    [[nodiscard]] std::uint32_t levelWidth(std::size_t i) const { return std::max(1u, width >> i); }
    [[nodiscard]] std::uint32_t levelHeight(std::size_t i) const { return std::max(1u, height >> i); }

    // No side of what is drawn is longer; a larger file is drawn from a smaller copy of itself.
    static constexpr std::uint32_t kMaxSide = 8192;
};

// PNG or JPEG. The same unchanged file gives the same object while someone holds it.
[[nodiscard]] Result<std::shared_ptr<const Picture>> loadPicture(const std::filesystem::path& file);

class PictureLayer final : public Layer {
public:
    PictureLayer();

    [[nodiscard]] LayerKind kind() const override { return LayerKind::Picture; }
    [[nodiscard]] std::unique_ptr<Layer> clone() const override;

    float size = 0.3f; // its height as a fraction of the frame's; the width follows the file

    [[nodiscard]] const std::filesystem::path& file() const { return file_; }
    // Another file, not read yet: load() does.
    void setFile(std::filesystem::path file);
    // The same picture in another place.
    void moveFile(std::filesystem::path file) { file_ = std::move(file); }
    // Reads the file unless it is read already. What went wrong is in problem(), and the layer then draws nothing.
    void load();
    [[nodiscard]] const std::string& problem() const { return problem_; }
    [[nodiscard]] std::shared_ptr<const Picture> picture() const override { return picture_; }

    // How far past its box the quad reaches, as a fraction of the box: room for the soft edge.
    static constexpr float kMargin = 0.02f;

    std::uint32_t buildGeometry(std::vector<LayerVertex>& vertices, std::vector<LayerRun>& runs,
                                std::uint32_t firstItem, GlyphAtlas& atlas) override;
    void buildItems(const Frame& frame, double seconds, LayerItem* items) const override;
    [[nodiscard]] float unitScale(const Frame& frame) const override { return frame.unit(); }
    [[nodiscard]] glm::vec2 boxLocal() const override;

protected:
    void attachKind(params::ParameterSet& set) override;
    void detachKind() override { sizeParam_ = nullptr; }
    void pushAuthoredKind() override;
    void pullAuthoredKind() override;
    void collectPaths(std::vector<std::string>& out) const override;
    void writeJson(nlohmann::json& j) const override;
    [[nodiscard]] Result<void> readJson(const nlohmann::json& j) override;

private:
    std::filesystem::path file_;
    std::shared_ptr<const Picture> picture_;
    std::string problem_;
    params::Parameter<float>* sizeParam_ = nullptr;
};

} // namespace avgen::comp
