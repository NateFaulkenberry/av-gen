#include "footage/reader_install.hpp"

#include "footage/process.hpp"
#include "footage/reader.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>

namespace avgen::footage {

namespace fs = std::filesystem;

struct ReaderInstaller::Impl {
    mutable std::mutex mutex;
    InstallState now;
    std::atomic<bool> stopping{false};
    std::thread thread;

    void end(InstallState::Stage stage, std::string message = {}) {
        const std::lock_guard lock(mutex);
        now.stage = stage;
        now.message = std::move(message);
        if (stage == InstallState::Stage::Done) {
            now.progress = 1.0;
        }
    }
    void say(double progress, const std::string& doing) {
        const std::lock_guard lock(mutex);
        now.progress = std::max(now.progress, progress);
        if (!doing.empty()) {
            now.doing = doing;
        }
    }
    bool begin(const fs::path& folder, bool agreed, const char* doing) {
        {
            const std::lock_guard lock(mutex);
            if (!agreed || folder.empty() || !folder.is_absolute() || now.stage == InstallState::Stage::Running) {
                return false;
            }
            now = InstallState{InstallState::Stage::Running, 0.0, doing, {}, folder};
        }
        if (thread.joinable()) {
            thread.join();
        }
        stopping.store(false);
        return true;
    }
    // The last step of both: the installation is whole, or why not.
    void judge(const fs::path& folder) {
        say(0.97, "checking the files");
        const ReaderCheck c = checkReader(folder, true, [this] { return stopping.load(); });
        if (stopping.load()) {
            end(InstallState::Stage::Stopped);
        } else if (!c.ready) {
            end(InstallState::Stage::Failed, fmt::format("The installation in this folder is not complete: {}.", fmt::join(c.problems, "; ")));
        } else {
            end(InstallState::Stage::Done);
        }
    }
    void work(const fs::path& folder);
};

namespace {

std::uint64_t arrived(const fs::path& folder) {
    std::uint64_t sum = 0;
    std::error_code ec;
    for (const ReaderFile& f : readerFiles()) {
        const fs::path at = folder / (f.body ? "body" : "weights") / f.name;
        for (const fs::path& p : {at, fs::path(at.string() + ".part")}) {
            if (const auto n = fs::file_size(p, ec); !ec) {
                sum += std::min<std::uint64_t>(n, f.bytes);
                break;
            }
        }
    }
    return sum;
}

} // namespace

void ReaderInstaller::Impl::work(const fs::path& folder) {
    using Stage = InstallState::Stage;
    std::error_code ec;
    std::uint64_t whole = 0;
    for (const ReaderFile& f : readerFiles()) {
        whole += f.bytes;
    }
    fs::path near = folder;
    while (!near.empty() && !fs::is_directory(near, ec) && near != near.parent_path()) {
        near = near.parent_path();
    }
    const auto room = fs::space(near, ec);
    const double needed = readerStandIn() ? 0.0 : kInstallGigabytes * 1.3e9 - static_cast<double>(arrived(folder));
    if (ec || static_cast<double>(room.available) < needed) {
        end(Stage::Failed, fmt::format("There is not enough room on this disk: it needs about {:.0f} GB free.", std::ceil(needed / 1e9)));
        return;
    }
    std::string pattern = (fs::temp_directory_path(ec) / "avgen-reader-install-XXXXXX").string();
    if (ec || ::mkdtemp(pattern.data()) == nullptr) {
        end(Stage::Failed, fmt::format("A temporary folder could not be made: {}.", std::strerror(errno)));
        return;
    }
    const fs::path scripts = pattern;
    const auto standIn = readerStandIn();
    std::ofstream(scripts / "install.sh") << (standIn ? standIn->install : installScript());
    std::ofstream(scripts / "licences.txt") << licencesText();
    std::ofstream(scripts / "packages.txt") << packagesText();
    const char* home = std::getenv("HOME");
    const std::string h = home != nullptr ? home : "";
    ai::RunProcesses mark{.mark = ai::newRunMark(), .byEnvironment = true};
    // The folder is an argument of its own, never a part of a command line.
    const std::vector<std::string> argv{"/bin/bash", (scripts / "install.sh").string(), folder.string()};
    const std::vector<std::string> env{"PATH=/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin:" + h + "/.local/bin:" + h + "/.cargo/bin",
                                       "HOME=" + h, "LANG=en_US.UTF-8", "TMPDIR=" + scripts.string(), "GIT_TERMINAL_PROMPT=0", "GIT_CONFIG_GLOBAL=/dev/null",
                                       "AVGEN_FILM_MOTION_APP=1", "AVGEN_FILM_MOTION_LICENCES=agreed", std::string(ai::kRunMarkVariable) + "=" + mark.mark};
    std::atomic<bool> packages{false};
    const Ended e = runProcess(argv, env, scripts, mark, std::chrono::hours{12},
                               [&] {
                                   if (!packages.load() && whole > 0) {
                                       say(0.85 * static_cast<double>(arrived(folder)) / static_cast<double>(whole), {});
                                   }
                                   return stopping.load();
                               },
                               [&](const std::string& line) {
                                   if (line.starts_with("@@ ")) {
                                       packages.store(line.find("Python") != std::string::npos);
                                       say(packages.load() ? 0.87 : 0.0, line.substr(3));
                                   }
                               });
    fs::remove_all(scripts, ec);
    if (e.cancelled) {
        end(Stage::Stopped);
    } else if (!e.error.empty() || e.code != 0) {
        const std::string words = e.error.empty() ? lastWords(e.log) : e.error;
        end(Stage::Failed, words.empty() ? "The installation stopped before it was finished." : words);
    } else {
        judge(folder);
    }
}

ReaderInstaller::ReaderInstaller() : impl_(std::make_unique<Impl>()) {}
ReaderInstaller::~ReaderInstaller() {
    stop();
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
}

void ReaderInstaller::install(const fs::path& folder, bool agreed) {
    if (impl_->begin(folder, agreed, "starting")) {
        impl_->thread = std::thread([this, folder] { impl_->work(folder); });
    }
}

void ReaderInstaller::check(const fs::path& folder, bool agreed) {
    if (impl_->begin(folder, agreed, "checking the files")) {
        impl_->thread = std::thread([this, folder] { impl_->judge(folder); });
    }
}

void ReaderInstaller::stop() { impl_->stopping.store(true); }

InstallState ReaderInstaller::state() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->now;
}

} // namespace avgen::footage
