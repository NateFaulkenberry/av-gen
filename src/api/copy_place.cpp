#include "api/copy_place.hpp"

#include "core/hash.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>

namespace avgen::api {

namespace fs = std::filesystem;

bool occupied(const fs::path& p) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
}

bool sameBytes(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (!fs::is_regular_file(a, ec) || !fs::is_regular_file(b, ec) || fs::file_size(a, ec) != fs::file_size(b, ec)) {
        return false;
    }
    const auto ha = sha256File(a);
    const auto hb = sha256File(b);
    return ha && hb && *ha == *hb;
}

fs::path placeForCopy(const fs::path& dir, const fs::path& source, std::vector<fs::path> beside, const PlannedFile& planned) {
    std::string ext = source.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".gltf" && beside.empty()) {
        beside.push_back(source.filename()); // ADR-2396: a .gltf has a folder of its own either way
    }
    // How many folders up the files it names start.
    std::ptrdiff_t up = 0;
    for (const fs::path& rel : beside) {
        up = std::max(up, std::distance(rel.begin(), std::find_if(rel.begin(), rel.end(), [](const fs::path& part) { return part != ".."; })));
    }
    fs::path inside;
    for (fs::path at = source.parent_path(); up > 0; --up, at = at.parent_path()) {
        inside = inside.empty() ? at.filename() : at.filename() / inside;
    }
    const auto fits = [&](const fs::path& file, const fs::path& at) {
        if (const fs::path coming = planned ? planned(at) : fs::path{}; !coming.empty()) {
            return sameBytes(coming, file);
        }
        return !occupied(at) || sameBytes(file, at);
    };
    for (int n = 1;; ++n) {
        const std::string suffix = n == 1 ? std::string{} : fmt::format("-{}", n);
        if (beside.empty()) {
            const auto at = dir / (source.stem().string() + suffix + source.extension().string());
            if (fits(source, at)) {
                return at;
            }
            continue;
        }
        const auto folder = (dir / (source.stem().string() + suffix) / inside).lexically_normal();
        if (fits(source, folder / source.filename()) && std::all_of(beside.begin(), beside.end(), [&](const fs::path& rel) {
                return fits(source.parent_path() / rel, (folder / rel).lexically_normal());
            })) {
            return folder / source.filename();
        }
    }
}

} // namespace avgen::api
