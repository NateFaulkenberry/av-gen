#include "assets/small_copies.hpp"

#include "core/hash.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace avgen::assets {

namespace fs = std::filesystem;

std::string smallCopyName(std::string_view path) { return "pic-" + sha256Hex(path).substr(0, 32) + ".jpg"; }
std::string markedCopyStem(std::string_view clip) { return "mark-" + sha256Hex(clip).substr(0, 32) + "-"; }
std::string markedCopyName(std::string_view clip, double seconds) {
    return fmt::format("{}{}.jpg", markedCopyStem(clip), static_cast<long long>(std::llround(seconds * 1000.0)));
}

std::optional<std::int64_t> markedCopyTime(const fs::path& file) {
    const std::string name = file.stem().string(); // mark-<32 hex>-<milliseconds>
    constexpr std::size_t kAt = 5 + 32 + 1;
    if (!name.starts_with("mark-") || name.size() <= kAt || name[kAt - 1] != '-' || file.extension() != ".jpg") {
        return std::nullopt;
    }
    std::int64_t ms = 0;
    const auto [end, ec] = std::from_chars(name.data() + kAt, name.data() + name.size(), ms);
    return ec == std::errc{} && end == name.data() + name.size() ? std::optional(ms) : std::nullopt;
}

std::vector<std::string> smallCopiesOf(const fs::path& project, const fs::path& file) {
    std::vector<std::string> out;
    const std::string name = file.lexically_normal().lexically_relative(project.lexically_normal()).generic_string();
    if (project.empty() || name.empty() || name.starts_with("..")) {
        return out;
    }
    std::error_code ec;
    const fs::path folder = project / kSmallCopies;
    if (const fs::path small = folder / smallCopyName(name); fs::is_regular_file(small, ec)) {
        out.push_back(small.string());
        return out;
    }
    const std::string mark = markedCopyStem(name);
    std::vector<std::pair<long long, std::string>> marks;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (const std::string n = it->path().filename().string(); n.starts_with(mark)) {
            marks.emplace_back(std::strtoll(n.c_str() + mark.size(), nullptr, 10), it->path().string());
        }
    }
    std::sort(marks.begin(), marks.end());
    for (auto& [ms, path] : marks) {
        out.push_back(std::move(path));
    }
    return out;
}

} // namespace avgen::assets
