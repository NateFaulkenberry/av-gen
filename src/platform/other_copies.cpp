#include "platform/other_copies.hpp"

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#endif

namespace avgen::platform {

#if defined(__APPLE__)
namespace {
// `avgen mcp --attach`: it hands messages to a running Studio, and reads and writes nothing itself.
bool isRelay(pid_t pid) {
    std::array<int, 3> name{CTL_KERN, KERN_PROCARGS2, pid};
    std::size_t size = 0;
    if (::sysctl(name.data(), 3, nullptr, &size, nullptr, 0) != 0) {
        return false;
    }
    std::string bytes(size, '\0');
    if (::sysctl(name.data(), 3, bytes.data(), &size, nullptr, 0) != 0 || size < sizeof(int)) {
        return false;
    }
    bytes.resize(size);
    int count = 0;
    std::memcpy(&count, bytes.data(), sizeof(count));
    // The program's path, zeros, then the arguments, each ended by a zero.
    std::size_t at = bytes.find('\0', sizeof(count));
    at = at == std::string::npos ? at : bytes.find_first_not_of('\0', at);
    for (int i = 0; i < count && at < bytes.size(); ++i) {
        const std::size_t end = std::min(bytes.find('\0', at), bytes.size());
        if (std::string_view(bytes).substr(at, end - at) == "--attach") {
            return true;
        }
        at = end + 1;
    }
    return false;
}
} // namespace
#endif

bool otherCopyRunning() {
#if defined(__APPLE__)
    const int bytes = ::proc_listpids(PROC_UID_ONLY, ::getuid(), nullptr, 0);
    if (bytes <= 0) {
        return true;
    }
    std::vector<pid_t> pids(static_cast<std::size_t>(bytes) / sizeof(pid_t) + 64);
    const int got = ::proc_listpids(PROC_UID_ONLY, ::getuid(), pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (got <= 0) {
        return true;
    }
    pids.resize(static_cast<std::size_t>(got) / sizeof(pid_t));
    for (const pid_t pid : pids) {
        std::array<char, PROC_PIDPATHINFO_MAXSIZE> buffer{};
        if (pid == ::getpid() || pid <= 0 || ::proc_pidpath(pid, buffer.data(), buffer.size()) <= 0) {
            continue; // ended since, or not a program
        }
        const std::string_view path(buffer.data());
        if (path.substr(path.rfind('/') + 1) == "avgen" && !isRelay(pid)) {
            return true;
        }
    }
    return false;
#else
    return true;
#endif
}

} // namespace avgen::platform
