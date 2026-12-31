#include "app/updates/going_back.hpp"

#include "app/updates/updates.hpp"
#include "core/log.hpp"
#include "ui/shell/whats_new.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include <cerrno>
#include <cstring>
#ifdef __APPLE__
#include <copyfile.h>
#include <spawn.h>
#include <sys/clonefile.h>
#include <sys/wait.h>
#endif

#ifdef __APPLE__
extern char** environ;
#endif

namespace avgen::app::updates {

namespace fs = std::filesystem;

namespace {

fs::path keptApp(const fs::path& kept) { return kept / "previous" / "AV Gen.app"; }

std::string readText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(in), {}};
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

void writeText(const fs::path& file, const std::string& text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

#ifdef __APPLE__
// Runs a program of macOS and waits for it. Its exit status, or -1.
int run(std::vector<std::string> args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (std::string& a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (::posix_spawn(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0) {
        return -1;
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

} // namespace

fs::path keptFolder() {
    const char* home = std::getenv("HOME");
    return home != nullptr && *home != '\0' ? fs::path(home) / ".avgen-install" : fs::path();
}

std::string versionOfApp(const fs::path& app) {
    const auto doc = nlohmann::json::parse(readText(app / "Contents/Resources/VERSION.json"), nullptr, false);
    const std::string version = doc.is_object() && doc.contains("engine") && doc["engine"].is_string() ? doc["engine"].get<std::string>() : "";
    return ui::shell::compareVersions(version, version) ? version : std::string();
}

Result<void> keepApp(const std::string& appFolder, const fs::path& kept) {
#ifdef __APPLE__
    if (appFolder.empty() || kept.empty()) {
        return fail("no app or no home folder");
    }
    std::error_code ec;
    const fs::path half = kept / "previous.half";
    fs::remove_all(half, ec);
    fs::create_directories(half, ec);
    const fs::path to = half / "AV Gen.app";
    // Both keep the signature whole. The second is for a home folder on another disk.
    if (::clonefile(appFolder.c_str(), to.c_str(), 0) != 0 &&
        ::copyfile(appFolder.c_str(), to.c_str(), nullptr, COPYFILE_ALL | COPYFILE_RECURSIVE) != 0) {
        const std::string why = std::strerror(errno);
        fs::remove_all(half, ec);
        return fail("{}", why);
    }
    fs::remove_all(kept / "previous", ec);
    fs::rename(half, kept / "previous", ec);
    if (ec) {
        return fail("{}", ec.message());
    }
    return {};
#else
    (void)appFolder;
    (void)kept;
    return fail("only on macOS");
#endif
}

int noteStart(const fs::path& kept, const std::string& version) {
    // "0.3.142 1": the version, and its starts since the last that came through.
    const std::string before = readText(kept / "starting");
    int failed = 0;
    if (before.starts_with(version + " ")) {
        failed = std::max(0, std::atoi(before.c_str() + version.size() + 1));
    }
    writeText(kept / "starting", version + " " + std::to_string(failed + 1) + "\n");
    return failed;
}

void startedWell(const fs::path& kept) {
    std::error_code ec;
    fs::remove(kept / "starting", ec);
}

std::string heldBack(const fs::path& kept) { return readText(kept / "held-back"); }

Result<void> goBack(const std::string& appFolder, const fs::path& kept, const std::string& version) {
#ifdef __APPLE__
    const fs::path old = keptApp(kept);
    if (versionOfApp(old).empty()) {
        return fail("no version is kept");
    }
    if (run({"/usr/bin/codesign", "--verify", "--deep", "--strict", old.string()}) != 0) {
        return fail("the kept version is damaged");
    }
    // One step on the disk: there is a whole app at every moment.
    if (::renamex_np(old.c_str(), appFolder.c_str(), RENAME_SWAP) != 0) {
        return fail("{}", std::strerror(errno));
    }
    writeText(kept / "held-back", version + "\n");
    startedWell(kept);
    return {};
#else
    (void)appFolder;
    (void)kept;
    (void)version;
    return fail("only on macOS");
#endif
}

std::string savedByNewer(const nlohmann::json& project, const std::string& version) {
    // Without the whole history a build cannot count its own number (cmake/GitRevision.cmake), so it cannot be compared.
    if (!project.is_object() || version.ends_with("+shallow") || version.ends_with("+nogit")) {
        return {};
    }
    const auto app = project.find("app");
    if (app == project.end() || !app->is_object()) {
        return {};
    }
    const auto by = app->find("version");
    if (by == app->end() || !by->is_string()) {
        return {};
    }
    const std::string saved = by->get<std::string>();
    return ui::shell::compareVersions(version, saved) == -1 ? saved : std::string();
}

} // namespace avgen::app::updates
