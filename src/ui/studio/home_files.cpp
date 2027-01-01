#include "ui/studio/home_files.hpp"

#include "assets/image.hpp"
#include "core/log.hpp"
#include "ui/kit/image_cache.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <system_error>
#include <utility>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

namespace {
constexpr auto kLookAgain = std::chrono::seconds(2);

std::string nameFor(const fs::path& project) {
    std::uint64_t h = 1469598103934665603ULL; // FNV-1a
    for (const char c : app::RecentFiles::normalise(project).generic_string()) {
        h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
    }
    return fmt::format("{:016x}.png", h);
}
} // namespace

HomeFiles::HomeFiles(fs::path folder) : folder_(std::move(folder)), thread_([this] { worker(); }) {}

HomeFiles::~HomeFiles() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

fs::path HomeFiles::fileFor(const fs::path& project) const { return folder_ / nameFor(project); }

app::RecentPresence HomeFiles::presence(const app::RecentEntry& entry) {
    asked_.insert(entry.path);
    const std::lock_guard lock(look_->mutex);
    const auto it = look_->seen.find(entry.path);
    return it == look_->seen.end() ? app::RecentPresence::Present : it->second;
}

void HomeFiles::pump() {
    if (asked_.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    {
        const std::lock_guard lock(look_->mutex);
        const bool news = std::ranges::any_of(asked_, [this](const fs::path& p) { return !look_->seen.contains(p); });
        if (look_->running || (!news && now - lookedAt_ < kLookAgain)) {
            return;
        }
        look_->running = true;
    }
    lookedAt_ = now;
    std::thread([look = look_, paths = std::exchange(asked_, {})] {
        for (const fs::path& path : paths) {
            const app::RecentPresence is = app::RecentFiles::presence(app::RecentEntry{path, {}});
            const std::lock_guard lock(look->mutex);
            look->seen[path] = is;
        }
        const std::lock_guard lock(look->mutex);
        look->running = false;
    }).detach();
}

void HomeFiles::add(std::function<void()> job) {
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(job));
    }
    wake_.notify_all();
}

void HomeFiles::say(const fs::path& project, bool there) {
    const std::lock_guard lock(mutex_);
    pictures_[project] = Picture{there, ++made_};
}

std::optional<HomeFiles::Shown> HomeFiles::picture(const fs::path& project) {
    const fs::path path = app::RecentFiles::normalise(project);
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = pictures_.find(path); it != pictures_.end()) {
            return it->second.there ? std::optional<Shown>(Shown{fileFor(path), std::to_string(it->second.made)}) : std::nullopt;
        }
        pictures_[path] = Picture{}; // asked once
    }
    add([this, path] {
        std::error_code ec;
        if (fs::is_regular_file(fileFor(path), ec)) {
            say(path, true);
        }
    });
    return std::nullopt;
}

void HomeFiles::keep(const fs::path& project, const fs::path& result, const std::string& version) {
    const fs::path path = app::RecentFiles::normalise(project);
    if (path.empty() || result.empty()) {
        return;
    }
    const std::string from = result.string() + "\n" + version;
    if (std::string& last = kept_[path]; last == from) {
        return;
    } else {
        last = from;
    }
    add([this, path, result] {
        const kit::LoadedPicture loaded = kit::loadPicture(result, kWidth, kHeight);
        if (!loaded.error.empty() || loaded.pixels.rgba.empty()) {
            log::info("no picture of '{}' for Home: {}", path.filename().string(), loaded.error);
            return; // the one it has stays
        }
        std::error_code ec;
        fs::create_directories(folder_, ec);
        const fs::path file = fileFor(path);
        const fs::path part = file.string() + ".part";
        if (const auto r = assets::writePng(part, loaded.pixels.width, loaded.pixels.height, loaded.pixels.rgba); !r) {
            log::warn("Home's picture: {}", r.error().message);
            fs::remove(part, ec);
            return;
        }
        fs::rename(part, file, ec); // never half a picture
        if (ec) {
            log::warn("Home's picture: {}", ec.message());
            fs::remove(part, ec);
            return;
        }
        say(path, true);
    });
}

void HomeFiles::moved(const fs::path& from, const fs::path& to) {
    const fs::path a = app::RecentFiles::normalise(from);
    const fs::path b = app::RecentFiles::normalise(to);
    if (a == b) {
        return;
    }
    if (const auto it = kept_.find(a); it != kept_.end()) {
        kept_[b] = it->second;
        kept_.erase(a);
    }
    add([this, a, b] {
        std::error_code ec;
        fs::rename(fileFor(a), fileFor(b), ec);
        say(a, false);
        say(b, fs::is_regular_file(fileFor(b), ec));
    });
}

void HomeFiles::removed(const fs::path& project) {
    const fs::path path = app::RecentFiles::normalise(project);
    kept_.erase(path);
    add([this, path] {
        std::error_code ec;
        fs::remove(fileFor(path), ec);
        say(path, false);
    });
}

void HomeFiles::tidy(const std::vector<fs::path>& projects) {
    add([this, projects] {
        std::set<fs::path> wanted;
        for (const fs::path& p : projects) {
            wanted.insert(nameFor(p));
        }
        std::error_code ec;
        std::vector<fs::path> gone;
        for (fs::directory_iterator it(folder_, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path name = it->path().filename();
            const std::string stem = name.stem().string();
            const bool ours = name.extension() == ".png" && stem.size() == 16 && stem.find_first_not_of("0123456789abcdef") == std::string::npos;
            if (ours && !wanted.contains(name)) {
                gone.push_back(it->path());
            }
        }
        for (const fs::path& file : gone) {
            fs::remove(file, ec);
        }
    });
}

bool HomeFiles::waitIdle(std::chrono::milliseconds timeout) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    {
        std::unique_lock lock(mutex_);
        if (!idle_.wait_until(lock, until, [this] { return queue_.empty() && !working_; })) {
            return false;
        }
    }
    for (;;) {
        {
            const std::lock_guard lock(look_->mutex);
            if (!look_->running) {
                return true;
            }
        }
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void HomeFiles::worker() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) {
                return;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            working_ = true;
        }
        job();
        {
            const std::lock_guard lock(mutex_);
            working_ = false;
        }
        idle_.notify_all();
    }
}

} // namespace avgen::ui::studio
