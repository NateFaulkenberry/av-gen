// See open_for_write.hpp.

#include "api/open_for_write.hpp"

#include <fmt/format.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::api {

namespace fs = std::filesystem;

namespace {

mode_t currentUmask() {
    const mode_t m = ::umask(0);
    ::umask(m);
    return m;
}

// The exclusive temp, `fill` writing into its descriptor, then the rename.
template <typename Fill>
Result<void> publish(const fs::path& target, Fill&& fill) {
    if (target.empty() || target.filename().empty()) {
        return fail("no file named to write");
    }
    const fs::path dir = target.parent_path().empty() ? fs::path(".") : target.parent_path();
    const std::string pattern = (dir / ("." + target.filename().string() + ".XXXXXX")).string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data()); // O_CREAT|O_EXCL: never an existing file, never a link
    if (fd < 0) {
        return fail("cannot write '{}': {}", target.string(), std::strerror(errno));
    }
    const fs::path temp(name.data());
    const auto abandon = [&](const std::string& why) -> Result<void> {
        ::close(fd);
        std::error_code ec;
        fs::remove(temp, ec);
        return fail("cannot write '{}': {}", target.string(), why);
    };
    if (::fchmod(fd, static_cast<mode_t>(0666 & ~currentUmask())) != 0) {
        return abandon(std::strerror(errno));
    }
    const auto writeAll = [fd](const char* p, std::size_t n) -> bool {
        while (n > 0) {
            const ssize_t w = ::write(fd, p, n);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            p += w;
            n -= static_cast<std::size_t>(w);
        }
        return true;
    };
    if (auto r = fill(writeAll); !r) {
        return abandon(r.error().message);
    }
    if (::close(fd) != 0) {
        std::error_code ec;
        fs::remove(temp, ec);
        return fail("could not finish writing '{}': {}", target.string(), std::strerror(errno));
    }
    // rename(2) replaces whatever stands at `target` -- a link included -- and never follows it.
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        const int err = errno;
        std::error_code ec;
        fs::remove(temp, ec);
        return fail("cannot write '{}': {}", target.string(), std::strerror(err));
    }
    return {};
}

} // namespace

Result<void> writeFileAtomic(const fs::path& target, std::string_view bytes) {
    return publish(target, [&](const auto& writeAll) -> Result<void> {
        if (!writeAll(bytes.data(), bytes.size())) {
            return fail("{}", std::strerror(errno));
        }
        return {};
    });
}

Result<fs::path> stageFileFlushed(const fs::path& target, std::string_view bytes) {
    const fs::path dir = target.parent_path().empty() ? fs::path(".") : target.parent_path();
    const std::string pattern = (dir / ("." + target.filename().string() + ".XXXXXX")).string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data()); // as publish(): never an existing file, never a link
    if (fd < 0) {
        return fail("cannot write '{}': {}", target.string(), std::strerror(errno));
    }
    const fs::path temp(name.data());
    bool ok = ::fchmod(fd, static_cast<mode_t>(0666 & ~currentUmask())) == 0;
    const char* p = bytes.data();
    for (std::size_t n = bytes.size(); ok && n > 0;) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            ok = errno == EINTR;
            continue;
        }
        p += w;
        n -= static_cast<std::size_t>(w);
    }
#ifdef F_FULLFSYNC
    // Some file systems (a network share) have no full flush: the ordinary one is what they offer.
    ok = ok && (::fcntl(fd, F_FULLFSYNC) == 0 || ((errno == ENOTSUP || errno == ENOTTY || errno == EINVAL) && ::fsync(fd) == 0));
#else
    ok = ok && ::fsync(fd) == 0;
#endif
    const std::string why = ok ? std::string() : std::strerror(errno);
    const bool closed = ::close(fd) == 0;
    if (!ok || !closed) {
        std::error_code ec;
        fs::remove(temp, ec);
        return fail("cannot write '{}': {}", target.string(), ok ? std::strerror(errno) : why.c_str());
    }
    return temp;
}

Result<void> copyFileAtomic(const fs::path& from, const fs::path& target) {
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        return fail("cannot read '{}'", from.string());
    }
    return publish(target, [&](const auto& writeAll) -> Result<void> {
        std::vector<char> buf(1 << 20);
        while (in) {
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const auto got = static_cast<std::size_t>(in.gcount());
            if (got > 0 && !writeAll(buf.data(), got)) {
                return fail("{}", std::strerror(errno));
            }
        }
        if (in.bad()) {
            return fail("cannot read '{}'", from.string());
        }
        return {};
    });
}

} // namespace avgen::api
