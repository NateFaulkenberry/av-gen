#include "app/updates/updates.hpp"

#include <algorithm>
#include <filesystem>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/mount.h>
#endif

namespace avgen::app::updates {

std::string appFolderOf(const std::string& executable) {
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::canonical(executable, ec);
    if (ec) {
        return {};
    }
    const std::filesystem::path contents = real.parent_path().parent_path();
    if (real.parent_path().filename() != "MacOS" || contents.filename() != "Contents" || contents.parent_path().extension() != ".app") {
        return {};
    }
    return contents.parent_path().string();
}

Place findPlace(const std::string& version, const std::string& appFolder, bool haveInstaller, const std::string& publicKey) {
    if (!haveInstaller || appFolder.empty() || version.find('+') != std::string::npos) {
        return Place::BuiltHere;
    }
    if (publicKey.empty()) {
        return Place::NotSetUp;
    }
#ifdef __APPLE__
    struct statfs disk {};
    // Gatekeeper runs an app opened in Downloads from a read-only place of its own; a disk image is read-only too.
    if (appFolder.find("/AppTranslocation/") != std::string::npos ||
        (::statfs(appFolder.c_str(), &disk) == 0 && (disk.f_flags & MNT_RDONLY) != 0)) {
        return Place::Move;
    }
#endif
    // Stricter than needed on purpose: with these three Sparkle never has a reason to ask for a password.
    struct stat info {};
    const std::string parent = std::filesystem::path(appFolder).parent_path().string();
    if (::stat(appFolder.c_str(), &info) != 0 || info.st_uid != ::geteuid() || ::access(appFolder.c_str(), W_OK) != 0 ||
        ::access(parent.c_str(), W_OK) != 0) {
        return Place::NotAllowed;
    }
    return Place::Ready;
}

bool otherCopiesRun(const std::string& appFolder) {
#ifdef __APPLE__
    if (appFolder.empty()) {
        return false;
    }
    std::vector<pid_t> pids(static_cast<std::size_t>(std::max(0, ::proc_listallpids(nullptr, 0))) + 64);
    const int count = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    pids.resize(static_cast<std::size_t>(std::max(0, count)));
    const pid_t self = ::getpid();
    const auto parentOf = [](pid_t pid) -> pid_t {
        proc_bsdshortinfo info{};
        return ::proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info)
                   ? static_cast<pid_t>(info.pbsi_ppid)
                   : 0;
    };
    for (const pid_t pid : pids) {
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (pid <= 0 || pid == self || ::proc_pidpath(pid, path, sizeof path) <= 0) {
            continue;
        }
        const std::string_view program(path);
        if (!program.starts_with(appFolder + "/Contents/") || program.starts_with(appFolder + "/Contents/Frameworks/")) {
            continue; // not ours, or Sparkle's own helpers
        }
        // What this copy started (the assistant's connection, the music helper) ends with it.
        pid_t up = pid;
        for (int steps = 0; up > 1 && up != self && steps < 32; ++steps) {
            up = parentOf(up);
        }
        if (up != self) {
            return true;
        }
    }
#else
    (void)appFolder;
#endif
    return false;
}

} // namespace avgen::app::updates
