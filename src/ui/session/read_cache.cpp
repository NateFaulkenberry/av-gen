#include "ui/session/read_cache.hpp"

namespace avgen::ui::session {

ReadCache::ReadCache(SessionClient& client, Options options) : client_(&client), options_(options) {}

void ReadCache::update(const RevisionKey& key, Clock::time_point now) {
    now_ = now;
    if (key.generation != key_.generation) {
        entries_.clear(); // another project: nothing cached is about it
        alive_ = std::make_shared<int>(0); // and nothing in flight may land
    }
    if (key.project != key_.project) {
        projectMovedAt_ = now;
    }
    key_ = key;
}

void ReadCache::clear() {
    entries_.clear();
    alive_ = std::make_shared<int>(0);
}

bool ReadCache::stale(const Entry& e, Refetch rule) const {
    if (!e.value || e.fetchedFor.generation != key_.generation) {
        return true;
    }
    switch (rule) {
    case Refetch::OnScene: return e.fetchedFor.scene != key_.scene;
    case Refetch::OnProject: return e.fetchedFor.project != key_.project || e.fetchedFor.scene != key_.scene;
    case Refetch::OnOpen: return false;
    case Refetch::Watched:
        return e.fetchedFor.project != key_.project || e.fetchedFor.scene != key_.scene ||
               now_ - e.askedAt >= options_.watchInterval;
    }
    return true;
}

void ReadCache::evictIfFull() {
    while (entries_.size() >= options_.capacity && !entries_.empty()) {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (!it->second.pending && it->second.lastUsed < oldest->second.lastUsed) {
                oldest = it;
            }
        }
        entries_.erase(oldest);
    }
}

ReadCache::Read ReadCache::read(const ToolId& tool, const nlohmann::json& args, Refetch rule) {
    std::string k = std::string(tool.name) + "\n" + args.dump();
    auto it = entries_.find(k);
    if (it == entries_.end()) {
        evictIfFull();
        it = entries_.emplace(std::move(k), Entry{}).first;
    }
    Entry& e = it->second;
    e.lastUsed = ++use_;
    const bool isStale = stale(e, rule);
    const bool debounced = rule == Refetch::OnProject && e.value && e.fetchedFor.project != key_.project &&
                           now_ - projectMovedAt_ < options_.valuesDebounce;
    const bool refusedHere = e.failedFor && *e.failedFor == key_;
    if (isStale && !e.pending && !debounced && !refusedHere) {
        e.pending = true;
        ++fetches_;
        e.askedAt = now_;
        CallSpec spec;
        spec.onDone = [this, alive = std::weak_ptr<int>(alive_), key = it->first,
                       asked = key_](const api::CallResult& r) {
            if (alive.expired()) {
                return;
            }
            const auto found = entries_.find(key);
            if (found == entries_.end()) {
                return;
            }
            Entry& entry = found->second;
            entry.pending = false;
            if (r.success) {
                entry.value = r.result;
                ++entry.serial;
                entry.fetchedFor = asked;
                entry.error.reset();
                entry.failedFor.reset();
            } else {
                entry.error = r.error;
                entry.failedFor = asked;
            }
        };
        (void)client_->call(tool, args, std::move(spec));
    }
    // An inline call has already landed; read the entry again.
    const Entry& now = entries_.find(it->first)->second;
    Read out;
    out.value = now.value ? &*now.value : nullptr;
    out.fresh = !stale(now, rule);
    out.pending = now.pending;
    out.serial = now.serial;
    out.error = now.error;
    return out;
}

} // namespace avgen::ui::session
