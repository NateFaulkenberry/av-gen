#include "assets/image_decode_cache.hpp"

#include "core/hash.hpp"

#include <system_error>

namespace avgen::assets {

Result<scene::TextureData> ImageDecodeCache::fromFile(const std::filesystem::path& file, bool srgb,
                                                      const Decode& decode) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    const auto written = ec ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(file, ec);
    if (ec) {
        return decode(); // the decode reports the missing or unreadable file, as it always has
    }
    const std::string pathKey = file.lexically_normal().string();
    std::string sha;
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = fileHashes_.find(pathKey);
            it != fileHashes_.end() && it->second.size == size && it->second.written == written) {
            sha = it->second.sha256;
        }
    }
    if (sha.empty()) {
        auto hashed = sha256File(file);
        if (!hashed) {
            return decode();
        }
        sha = std::move(*hashed);
        const std::lock_guard lock(mutex_);
        fileHashes_[pathKey] = FileHash{size, written, sha};
    }
    return lookup("file|" + sha + (srgb ? "|srgb" : "|linear"), decode);
}

Result<scene::TextureData> ImageDecodeCache::fromBytes(std::span<const std::uint8_t> bytes, bool srgb,
                                                       const Decode& decode) {
    if (bytes.empty()) {
        return decode();
    }
    return lookup("bytes|" + sha256Hex(bytes) + (srgb ? "|srgb" : "|linear"), decode);
}

Result<scene::TextureData> ImageDecodeCache::lookup(const std::string& key, const Decode& decode) {
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = decoded_.find(key); it != decoded_.end()) {
            ++hits_;
            return *it->second;
        }
    }
    // Decoded outside the lock: two loads racing on one image may both decode it, and both get the same pixels.
    auto decoded = decode();
    if (!decoded) {
        return decoded; // errors are not cached: the next asking file tries again and reports its own failure
    }
    const std::lock_guard lock(mutex_);
    ++decodes_;
    decoded_.emplace(key, std::make_shared<const scene::TextureData>(*decoded));
    return decoded;
}

void ImageDecodeCache::clear() {
    const std::lock_guard lock(mutex_);
    decoded_.clear();
    fileHashes_.clear();
    decodes_ = 0;
    hits_ = 0;
}

std::size_t ImageDecodeCache::size() const {
    const std::lock_guard lock(mutex_);
    return decoded_.size();
}

std::size_t ImageDecodeCache::decodes() const {
    const std::lock_guard lock(mutex_);
    return decodes_;
}

std::size_t ImageDecodeCache::hits() const {
    const std::lock_guard lock(mutex_);
    return hits_;
}

} // namespace avgen::assets
