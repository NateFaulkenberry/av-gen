#include "assets/studio_files.hpp"

#include "core/hash.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <fmt/chrono.h>
#include <nlohmann/json.hpp>

#include <chrono>

namespace avgen::assets {

namespace fs = std::filesystem;

fs::path madeListPath(const fs::path& project) { return project / ".avgen" / "studio" / "made.jsonl"; }

Result<void> noteStudioFile(const fs::path& project, const fs::path& file) {
    const auto hash = sha256File(file);
    std::error_code ec;
    const auto bytes = fs::file_size(file, ec);
    const std::string name = file.lexically_relative(project).generic_string();
    if (!hash || ec || name.empty() || name.starts_with("..")) {
        return fail("the file could not be noted");
    }
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const std::string line =
        nlohmann::json{{"path", name}, {"bytes", bytes}, {"sha256", *hash}, {"at", fmt::format("{:%Y-%m-%dT%H:%M:%SZ}", fmt::gmtime(std::chrono::system_clock::to_time_t(now)))}}.dump() + "\n";
    const fs::path list = madeListPath(project);
    fs::create_directories(list.parent_path(), ec);
    const int fd = ::open(list.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return fail("the list of Studio's files could not be opened");
    }
    const bool written = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    ::close(fd);
    return written ? Result<void>{} : fail("the list of Studio's files could not be written");
}

} // namespace avgen::assets
