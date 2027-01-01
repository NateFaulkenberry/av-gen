#include "comp/picture_layer.hpp"
#include "core/file_fence.hpp"

#include "assets/image.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <span>

namespace avgen::comp {

namespace {

std::uint32_t big32(std::span<const std::uint8_t> b, std::size_t at) {
    return (std::uint32_t{b[at]} << 24) | (std::uint32_t{b[at + 1]} << 16) | (std::uint32_t{b[at + 2]} << 8) | b[at + 3];
}

// What the decoder leaves unsaid about a file: it reads no colour profile, and keeps 8 bits of 16.
std::vector<std::string> notesOf(std::span<const std::uint8_t> bytes, const std::string& container) {
    std::vector<std::string> out;
    std::string profile;
    if (container == "png") {
        if (bytes.size() > 24 && bytes[24] == 16) {
            out.emplace_back("the file has 16 bits a channel; it is drawn with 8");
        }
        for (std::size_t at = 8; at + 12 <= bytes.size();) {
            const std::size_t length = big32(bytes, at);
            const std::string type(bytes.begin() + static_cast<std::ptrdiff_t>(at + 4), bytes.begin() + static_cast<std::ptrdiff_t>(at + 8));
            if (type == "IDAT" || length > bytes.size() - at - 12) {
                break;
            }
            if (type == "iCCP") {
                for (std::size_t i = at + 8; i < at + 8 + length && bytes[i] != 0; ++i) {
                    profile += bytes[i] >= 32 && bytes[i] < 127 ? static_cast<char>(bytes[i]) : '?';
                }
            } else if (type == "cICP" && length >= 1 && bytes[at + 8] != 1) { // 1 is sRGB's own primaries
                profile = bytes[at + 8] == 12 ? "Display P3" : "a wide-colour profile";
                break; // it stands before iCCP
            }
            at += length + 12;
        }
    } else if (container == "jpeg") {
        constexpr std::string_view kTag = "ICC_PROFILE";
        const auto end = bytes.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(bytes.size(), 1u << 20));
        if (const auto it = std::search(bytes.begin(), end, kTag.begin(), kTag.end()); it != end) {
            constexpr std::string_view kStandard = "sRGB";
            const auto last = bytes.end() - it > 4096 ? it + 4096 : bytes.end();
            if (std::search(it, last, kStandard.begin(), kStandard.end()) == last) {
                profile = "a colour profile";
            }
        }
    }
    if (!profile.empty() && profile.find("sRGB") == std::string::npos) {
        out.push_back(fmt::format("the file's colours are in {}, which is not read: they are drawn as sRGB and may look less "
                                  "saturated. Export it as sRGB for exact colours",
                                  profile));
    }
    return out;
}

// `from` made smaller, each new pixel the mean of the area it covers.
std::vector<std::uint8_t> smaller(const std::vector<std::uint8_t>& from, std::uint32_t w, std::uint32_t h, std::uint32_t toW, std::uint32_t toH) {
    struct Span {
        std::uint32_t first = 0;
        std::array<float, 4> weight{};
    };
    const auto spans = [](std::uint32_t n, std::uint32_t to) {
        std::vector<Span> out(to);
        const double step = static_cast<double>(n) / to; // 2 to 3
        for (std::uint32_t i = 0; i < to; ++i) {
            const double a = i * step;
            const double b = a + step;
            out[i].first = static_cast<std::uint32_t>(a);
            for (std::uint32_t k = 0; k < 4; ++k) {
                const double lo = std::max<double>(a, out[i].first + k);
                const double hi = std::min<double>({b, static_cast<double>(out[i].first + k + 1), static_cast<double>(n)});
                out[i].weight[k] = static_cast<float>(std::max(0.0, hi - lo) / step);
            }
        }
        return out;
    };
    const std::vector<Span> xs = spans(w, toW);
    const std::vector<Span> ys = spans(h, toH);
    std::vector<std::uint8_t> out(std::size_t{toW} * toH * 4);
    for (std::uint32_t y = 0; y < toH; ++y) {
        for (std::uint32_t x = 0; x < toW; ++x) {
            std::array<float, 4> sum{};
            for (std::uint32_t j = 0; j < 4; ++j) {
                if (ys[y].weight[j] <= 0.0f) {
                    continue;
                }
                for (std::uint32_t i = 0; i < 4; ++i) {
                    if (xs[x].weight[i] <= 0.0f) {
                        continue;
                    }
                    const std::uint8_t* p = &from[(std::size_t{ys[y].first + j} * w + xs[x].first + i) * 4];
                    const float weight = ys[y].weight[j] * xs[x].weight[i];
                    for (std::size_t c = 0; c < 4; ++c) {
                        sum[c] += weight * static_cast<float>(p[c]);
                    }
                }
            }
            for (std::size_t c = 0; c < 4; ++c) {
                out[(std::size_t{y} * toW + x) * 4 + c] = static_cast<std::uint8_t>(std::clamp(sum[c] + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    return out;
}

Result<std::shared_ptr<const Picture>> decode(const std::filesystem::path& file) {
    if (auto may = fence::admit(file); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    std::ifstream in(file, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (!in.good() && !in.eof()) {
        return fail("the file cannot be read");
    }
    const std::string container = assets::sniffImageContainer(bytes);
    if (container != "png" && container != "jpeg") {
        return fail("the file is not a PNG or JPEG picture");
    }
    auto image = assets::loadImageFromMemory(bytes, true, file.filename().string());
    if (!image) {
        return fail("the picture cannot be read: {}", image.error().message);
    }
    auto out = std::make_shared<Picture>();
    out->fileWidth = image->width;
    out->fileHeight = image->height;
    out->notes = notesOf(bytes, container);
    std::uint32_t w = image->width;
    std::uint32_t h = image->height;
    std::vector<std::uint8_t> level = std::move(image->data);
    for (std::size_t i = 0; i + 3 < level.size(); i += 4) { // alpha first, so that no pixel nobody sees bleeds into an edge
        const std::uint32_t a = level[i + 3];
        for (std::size_t c = 0; c < 3; ++c) {
            level[i + c] = static_cast<std::uint8_t>((level[i + c] * a + 127) / 255);
        }
    }
    while (std::max(w, h) > Picture::kMaxSide) {
        const std::uint32_t toW = std::max(1u, w / 2);
        const std::uint32_t toH = std::max(1u, h / 2);
        level = smaller(level, w, h, toW, toH);
        w = toW;
        h = toH;
    }
    if (w != out->fileWidth || h != out->fileHeight) {
        out->notes.push_back(fmt::format("the file is {} by {} pixels; it is drawn from a copy of {} by {}", out->fileWidth, out->fileHeight, w, h));
    }
    out->width = w;
    out->height = h;
    out->levels.push_back(std::move(level));
    while (w > 1 || h > 1) {
        const std::uint32_t toW = std::max(1u, w / 2);
        const std::uint32_t toH = std::max(1u, h / 2);
        out->levels.push_back(smaller(out->levels.back(), w, h, toW, toH));
        w = toW;
        h = toH;
    }
    return std::shared_ptr<const Picture>(std::move(out));
}

} // namespace

Result<std::shared_ptr<const Picture>> loadPicture(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) {
        return fail("the file is missing");
    }
    struct Held {
        std::uintmax_t bytes = 0;
        std::filesystem::file_time_type written;
        std::weak_ptr<const Picture> picture;
    };
    static std::mutex mutex;
    static std::map<std::string, Held> held;
    const std::string key = std::filesystem::absolute(file, ec).lexically_normal().string();
    const auto bytes = std::filesystem::file_size(file, ec);
    const auto written = std::filesystem::last_write_time(file, ec);
    const std::lock_guard lock(mutex);
    std::erase_if(held, [](const auto& h) { return h.second.picture.expired(); });
    if (const auto it = held.find(key); it != held.end() && it->second.bytes == bytes && it->second.written == written) {
        if (auto picture = it->second.picture.lock()) {
            return picture;
        }
    }
    auto made = decode(file);
    if (made) {
        held[key] = Held{bytes, written, *made};
    }
    return made;
}

PictureLayer::PictureLayer() { name = "Picture"; }

std::unique_ptr<Layer> PictureLayer::clone() const {
    auto copy = std::make_unique<PictureLayer>();
    copyCommonTo(*copy);
    copy->size = size;
    copy->file_ = file_;
    copy->picture_ = picture_;
    copy->problem_ = problem_;
    return copy;
}

void PictureLayer::setFile(std::filesystem::path file) {
    file_ = std::move(file);
    picture_.reset();
    problem_.clear();
    markGeometryDirty();
}

void PictureLayer::load() {
    if (picture_ != nullptr) {
        return;
    }
    if (file_.empty()) {
        problem_ = "no file is chosen";
        return;
    }
    auto made = loadPicture(file_);
    if (!made) {
        problem_ = made.error().message;
        return;
    }
    picture_ = std::move(*made);
    problem_.clear();
    markGeometryDirty();
}

glm::vec2 PictureLayer::boxLocal() const {
    const float height = sizeParam_ != nullptr ? sizeParam_->value() : size;
    const float aspect = picture_ != nullptr ? static_cast<float>(picture_->fileWidth) / static_cast<float>(picture_->fileHeight) : 1.0f;
    return {height * aspect, height};
}

void PictureLayer::attachKind(params::ParameterSet& set) { sizeParam_ = &addFloat(set, "size", size, 0.0f, 8.0f); }

void PictureLayer::pushAuthoredKind() {
    if (sizeParam_ != nullptr) {
        sizeParam_->setBase(size);
    }
}

void PictureLayer::pullAuthoredKind() {
    if (sizeParam_ != nullptr) {
        size = sizeParam_->base();
    }
}

void PictureLayer::collectPaths(std::vector<std::string>& out) const { out.push_back(parameterPath("size")); }

std::uint32_t PictureLayer::buildGeometry(std::vector<LayerVertex>& vertices, std::vector<LayerRun>& runs,
                                          std::uint32_t firstItem, GlyphAtlas&) {
    if (picture_ == nullptr) {
        return 0;
    }
    constexpr float lo = -kMargin;
    constexpr float hi = 1.0f + kMargin;
    const auto vertex = [&](float x, float y) { return LayerVertex{{x, y}, {x, 1.0f - y}, firstItem}; };
    runs.push_back({.firstVertex = static_cast<std::uint32_t>(vertices.size()), .vertexCount = 6, .item = firstItem});
    for (const LayerVertex& v : {vertex(lo, lo), vertex(hi, lo), vertex(hi, hi), vertex(lo, lo), vertex(hi, hi), vertex(lo, hi)}) {
        vertices.push_back(v);
    }
    return 1;
}

void PictureLayer::buildItems(const Frame& frame, double, LayerItem* items) const {
    const glm::vec2 box = boxLocal();
    fillTransform(frame, items[0]);
    items[0].xform1.z = box.x * 0.5f;
    items[0].xform1.w = box.y * 0.5f;
    glm::vec4 tint = resolvedColor();
    tint.a *= std::clamp(resolvedOpacity(), 0.0f, 1.0f);
    items[0].color = tint;
}

void PictureLayer::writeJson(nlohmann::json& j) const {
    j["file"] = file_.generic_string();
    j["size"] = size;
}

// `file` as a path, or as a project's reference to a file ({path, size, sha256}).
Result<void> PictureLayer::readJson(const nlohmann::json& j) {
    size = j.value("size", size);
    const auto it = j.find("file");
    if (it == j.end()) {
        return {};
    }
    std::filesystem::path wanted;
    if (it->is_string()) {
        wanted = it->get<std::string>();
    } else if (it->is_object() && it->contains("path") && (*it)["path"].is_string()) {
        wanted = (*it)["path"].get<std::string>();
    } else {
        return fail("a picture layer's file must be a path");
    }
    if (wanted != file_) {
        setFile(std::move(wanted));
    }
    return {};
}

} // namespace avgen::comp
