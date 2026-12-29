#include "ui/workspace/disk_watch.hpp"

#include "ui/workspace/create_thread_logic.hpp"

#include <algorithm>
#include <system_error>

namespace avgen::ui::workspace {

namespace {

bool isFile(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool same(const std::vector<ResultCard>& a, const std::vector<ResultCard>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const ResultCard& x, const ResultCard& y) {
        return x.job == y.job && x.image == y.image && x.title == y.title && x.at == y.at &&
               x.imageHash == y.imageHash && x.source == y.source && x.sourceUrl == y.sourceUrl;
    });
}

} // namespace

bool DiskWatch::exists(const std::filesystem::path& path) {
    const std::string key = path.string();
    if (const auto it = seen_.files.find(key); it != seen_.files.end()) {
        return it->second;
    }
    ++looksHere_;
    return seen_.files.emplace(key, isFile(key)).first->second;
}

std::vector<ResultCard> DiskWatch::references(const std::filesystem::path& folder,
                                              const std::vector<IterationWindow>& windows) {
    if (folder != seen_.folder) {
        seen_ = Seen{}; // another project: nothing of the last one is watched
        seen_.folder = folder;
        ++looksHere_;
        seen_.references = referenceCards(folder, {});
    }
    std::vector<ResultCard> out = seen_.references;
    for (ResultCard& c : out) {
        if (const auto made = parseIsoTime(c.at)) {
            for (const IterationWindow& w : windows) {
                if (*made >= w.from && (!w.to || *made <= *w.to)) {
                    c.iteration = w.id;
                    c.n = w.n;
                    break;
                }
            }
        }
    }
    return out;
}

DiskWatch::Seen DiskWatch::look(Seen asked) {
    for (auto& [path, there] : asked.files) {
        there = isFile(path);
    }
    if (!asked.folder.empty()) {
        asked.references = referenceCards(asked.folder, {});
    }
    return asked;
}

void DiskWatch::start() {
    if (seen_.files.empty() && seen_.folder.empty()) {
        return;
    }
    looking_ = std::async(std::launch::async, &DiskWatch::look, seen_);
}

void DiskWatch::take(Seen seen) {
    if (seen.folder != seen_.folder) {
        return; // the project changed while it looked
    }
    bool changed = false;
    for (const auto& [path, there] : seen.files) {
        if (const auto it = seen_.files.find(path); it != seen_.files.end() && it->second != there) {
            it->second = there;
            changed = true;
        }
    }
    if (!same(seen.references, seen_.references)) {
        seen_.references = std::move(seen.references);
        changed = true;
    }
    if (changed) {
        ++revision_;
    }
}

void DiskWatch::poll(std::chrono::steady_clock::time_point now) {
    if (looking_.valid()) {
        if (looking_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            return;
        }
        take(looking_.get());
    }
    if (now - lookedAt_ >= std::chrono::seconds(1)) {
        lookedAt_ = now;
        start();
    }
}

void DiskWatch::lookNow() {
    if (looking_.valid()) {
        take(looking_.get());
    }
    take(look(seen_));
}

} // namespace avgen::ui::workspace
