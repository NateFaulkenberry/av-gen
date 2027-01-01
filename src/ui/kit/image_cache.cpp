#include "ui/kit/image_cache.hpp"

#include "assets/image.hpp"
#include "assets/video_reader.hpp"

#include <algorithm>
#include <limits>

namespace avgen::ui::kit {

Pixels fitWithin(const std::uint8_t* src, std::uint32_t sw, std::uint32_t sh, std::uint32_t maxW, std::uint32_t maxH) {
    Pixels out;
    if (src == nullptr || sw == 0 || sh == 0 || maxW == 0 || maxH == 0) {
        return out;
    }
    const double scale = std::min({1.0, static_cast<double>(maxW) / sw, static_cast<double>(maxH) / sh});
    out.width = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(sw * scale));
    out.height = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(sh * scale));
    out.rgba.resize(static_cast<std::size_t>(out.width) * out.height * 4);
    for (std::uint32_t y = 0; y < out.height; ++y) {
        const std::uint32_t y0 = static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * sh / out.height);
        const std::uint32_t y1 =
            std::max(y0 + 1, static_cast<std::uint32_t>(static_cast<std::uint64_t>(y + 1) * sh / out.height));
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::uint32_t x0 = static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * sw / out.width);
            const std::uint32_t x1 =
                std::max(x0 + 1, static_cast<std::uint32_t>(static_cast<std::uint64_t>(x + 1) * sw / out.width));
            std::uint64_t sum[4] = {0, 0, 0, 0};
            for (std::uint32_t sy = y0; sy < y1; ++sy) {
                const std::uint8_t* row = src + (static_cast<std::size_t>(sy) * sw + x0) * 4;
                for (std::uint32_t sx = x0; sx < x1; ++sx, row += 4) {
                    sum[0] += row[0];
                    sum[1] += row[1];
                    sum[2] += row[2];
                    sum[3] += row[3];
                }
            }
            const std::uint64_t n = static_cast<std::uint64_t>(y1 - y0) * (x1 - x0);
            std::uint8_t* dst = out.rgba.data() + (static_cast<std::size_t>(y) * out.width + x) * 4;
            for (int c = 0; c < 4; ++c) {
                dst[c] = static_cast<std::uint8_t>((sum[c] + (n / 2)) / n);
            }
        }
    }
    return out;
}

ImageCache::ImageCache(Options options, std::unique_ptr<TextureSink> sink)
    : options_(options), sink_(std::move(sink)) {
    options_.slotWidth = std::max<std::uint32_t>(1, std::min(options_.slotWidth, options_.atlas));
    options_.slotHeight = std::max<std::uint32_t>(1, std::min(options_.slotHeight, options_.atlas));
    slots_.assign(capacity(), std::string{});
    thread_ = std::thread([this] { worker(); });
}

ImageCache::~ImageCache() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

std::size_t ImageCache::capacity() const {
    return static_cast<std::size_t>(options_.atlas / options_.slotWidth) * (options_.atlas / options_.slotHeight);
}

ImageCache::Image ImageCache::get(const std::filesystem::path& file, const std::string& version) {
    Image img;
    if (file.empty()) {
        img.error = "no file";
        return img;
    }
    const std::string key = file.string() + "#" + version;
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        Entry e;
        e.decoding = true;
        e.lastUsed = frame_;
        entries_.emplace(key, e);
        {
            std::lock_guard lock(mutex_);
            queue_.emplace_back(key, file);
        }
        wake_.notify_one();
        img.pending = true;
        return img;
    }
    Entry& e = it->second;
    e.lastUsed = frame_;
    img.sourceWidth = e.sourceWidth;
    img.sourceHeight = e.sourceHeight;
    if (!e.error.empty()) {
        img.error = e.error;
        return img;
    }
    if (e.decoding || e.slot < 0) {
        img.pending = true;
        return img;
    }
    const std::uint32_t columns = options_.atlas / options_.slotWidth;
    const std::uint32_t x = (static_cast<std::uint32_t>(e.slot) % columns) * options_.slotWidth;
    const std::uint32_t y = (static_cast<std::uint32_t>(e.slot) / columns) * options_.slotHeight;
    const float a = static_cast<float>(options_.atlas);
    img.texture = texture_;
    img.u0 = static_cast<float>(x) / a;
    img.v0 = static_cast<float>(y) / a;
    img.u1 = static_cast<float>(x + e.width) / a;
    img.v1 = static_cast<float>(y + e.height) / a;
    img.width = e.width;
    img.height = e.height;
    return img;
}

int ImageCache::freeSlot() {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].empty()) {
            return static_cast<int>(i);
        }
    }
    // Full: the least recently drawn image gives up its slot, unless it was drawn this frame or the one before (`pump` runs
    // before a frame draws, so "last frame" is the whole visible set). When more images are asked for every frame than
    // there are slots, the extras wait; evicting what was just drawn would swap the same images in and out forever.
    int victim = -1;
    std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const auto e = entries_.find(slots_[i]);
        if (e != entries_.end() && e->second.lastUsed < oldest && e->second.lastUsed + 1 < frame_) {
            oldest = e->second.lastUsed;
            victim = static_cast<int>(i);
        }
    }
    if (victim >= 0) {
        entries_.erase(slots_[static_cast<std::size_t>(victim)]); // asked for again, it decodes again
        slots_[static_cast<std::size_t>(victim)].clear();
        ++counters_.evictions;
    }
    return victim;
}

void ImageCache::pump() {
    ++frame_;
    std::deque<Decoded> done;
    {
        std::lock_guard lock(mutex_);
        const std::size_t n = std::min(done_.size(), options_.uploadsPerFrame);
        for (std::size_t i = 0; i < n; ++i) {
            done.push_back(std::move(done_.front()));
            done_.pop_front();
        }
    }
    for (Decoded& d : done) {
        auto it = entries_.find(d.key);
        if (it == entries_.end()) {
            continue; // cleared while it decoded
        }
        Entry& e = it->second;
        e.decoding = false;
        e.sourceWidth = d.sourceWidth;
        e.sourceHeight = d.sourceHeight;
        if (!d.error.empty()) {
            e.error = d.error;
            ++counters_.failed;
            continue;
        }
        if (!textureTried_) {
            textureTried_ = true;
            texture_ = sink_ ? sink_->create(options_.atlas, options_.atlas) : 0;
        }
        if (texture_ == 0) {
            e.error = "no texture for images in this session";
            continue;
        }
        const int slot = freeSlot();
        if (slot < 0) {
            // Every slot was drawn this frame: try again next frame.
            e.decoding = true;
            std::lock_guard lock(mutex_);
            done_.push_back(std::move(d));
            continue;
        }
        const std::uint32_t columns = options_.atlas / options_.slotWidth;
        const std::uint32_t x = (static_cast<std::uint32_t>(slot) % columns) * options_.slotWidth;
        const std::uint32_t y = (static_cast<std::uint32_t>(slot) / columns) * options_.slotHeight;
        sink_->write(x, y, d.pixels.width, d.pixels.height, d.pixels.rgba.data());
        slots_[static_cast<std::size_t>(slot)] = d.key;
        e.slot = slot;
        e.width = d.pixels.width;
        e.height = d.pixels.height;
        ++counters_.uploads;
    }
}

void ImageCache::clear() {
    entries_.clear();
    std::fill(slots_.begin(), slots_.end(), std::string{});
    std::lock_guard lock(mutex_);
    queue_.clear();
    done_.clear();
}

LoadedPicture loadPicture(const std::filesystem::path& file, std::uint32_t maxW, std::uint32_t maxH) {
    LoadedPicture out;
    if (assets::isVideoFile(file)) {
        auto reader = assets::openVideoReader(file);
        if (!reader) {
            out.error = reader.error().message;
        } else if (auto frame = assets::readVideoFrame(**reader, (*reader)->info().frames / 3); !frame) {
            out.error = frame.error().message;
        } else {
            out.sourceWidth = frame->width;
            out.sourceHeight = frame->height;
            out.pixels = fitWithin(frame->rgba.data(), frame->width, frame->height, maxW, maxH);
        }
        return out;
    }
    auto image = assets::loadImage(file, true);
    if (!image) {
        out.error = image.error().message;
    } else if (image->bytesPerPixel() != 4 || !image->valid()) {
        out.error = "not an 8-bit image";
    } else {
        out.sourceWidth = image->width;
        out.sourceHeight = image->height;
        out.pixels = fitWithin(image->data.data(), image->width, image->height, maxW, maxH);
    }
    return out;
}

ImageCache::Stats ImageCache::stats() const {
    Stats s = counters_;
    s.capacity = slots_.size();
    s.resident = static_cast<std::size_t>(std::count_if(slots_.begin(), slots_.end(),
                                                        [](const std::string& k) { return !k.empty(); }));
    for (const auto& [key, e] : entries_) {
        if (e.decoding) {
            ++s.decoding;
        }
    }
    std::lock_guard lock(mutex_);
    s.decodes = decodes_;
    return s;
}

bool ImageCache::waitIdle(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return idle_.wait_for(lock, timeout, [this] { return queue_.empty() && busy_ == 0; });
}

void ImageCache::worker() {
    for (;;) {
        std::pair<std::string, std::filesystem::path> job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) {
                return;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            ++busy_;
        }
        Decoded d;
        d.key = std::move(job.first);
        LoadedPicture loaded = loadPicture(job.second, options_.slotWidth, options_.slotHeight);
        d.pixels = std::move(loaded.pixels);
        d.sourceWidth = loaded.sourceWidth;
        d.sourceHeight = loaded.sourceHeight;
        d.error = std::move(loaded.error);
        {
            std::lock_guard lock(mutex_);
            done_.push_back(std::move(d));
            ++decodes_;
            --busy_;
        }
        idle_.notify_all();
    }
}

} // namespace avgen::ui::kit
