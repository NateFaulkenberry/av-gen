#include "app/set_list.hpp"

#include "app/project_package.hpp"
#include "app/live_scenes.hpp"

#include <algorithm>
#include <system_error>

namespace avgen::app {

namespace {

std::filesystem::path normalised(const std::filesystem::path& p) {
    std::error_code ec;
    auto abs = std::filesystem::absolute(p, ec);
    return (ec ? p : abs).lexically_normal();
}

} // namespace

std::string setListName(const std::filesystem::path& project) {
    return package::shownName(project);
}

SetList SetList::fromPaths(const std::vector<std::string>& paths) {
    SetList out;
    for (const std::string& p : paths) {
        if (!p.empty()) {
            (void)out.add(std::filesystem::path(p));
        }
    }
    return out;
}

std::vector<std::string> SetList::toPaths() const {
    std::vector<std::string> out;
    out.reserve(entries_.size());
    for (const SetListEntry& e : entries_) {
        out.push_back(e.file.string());
    }
    return out;
}

int SetList::indexOf(const std::filesystem::path& project) const {
    if (project.empty()) {
        return -1;
    }
    const auto want = normalised(project);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].file == want) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool SetList::relocate(const std::filesystem::path& from, const std::filesystem::path& to) {
    const int at = indexOf(from);
    if (at < 0 || to.empty()) {
        return false;
    }
    const auto file = normalised(to);
    entries_[static_cast<std::size_t>(at)] = SetListEntry{file, setListName(file)};
    return true;
}

bool SetList::add(const std::filesystem::path& project) {
    if (project.empty() || indexOf(project) >= 0) {
        return false;
    }
    SetListEntry e;
    e.file = normalised(project);
    e.name = setListName(e.file);
    entries_.push_back(std::move(e));
    return true;
}

bool SetList::remove(std::size_t index) {
    if (index >= entries_.size()) {
        return false;
    }
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

int SetList::move(std::size_t index, int delta) {
    if (index >= entries_.size()) {
        return -1;
    }
    const int last = static_cast<int>(entries_.size()) - 1;
    const int to = std::clamp(static_cast<int>(index) + delta, 0, last);
    if (to == static_cast<int>(index)) {
        return to;
    }
    SetListEntry e = std::move(entries_[index]);
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(index));
    entries_.insert(entries_.begin() + to, std::move(e));
    return to;
}

// ---- who may cue ----------------------------------------------------------------------------------------------------

const char* cueSourceName(CueSource source) {
    switch (source) {
    case CueSource::Button: return "button";
    case CueSource::Key: return "key";
    case CueSource::Midi: return "midi";
    case CueSource::Mapped: return "mapped";
    case CueSource::Agent: return "agent";
    case CueSource::External: return "external";
    }
    return "unknown";
}

std::string cueRefusal(CueSource source) {
    switch (source) {
    case CueSource::Button:
    case CueSource::Key:
    case CueSource::Midi:
    case CueSource::Mapped: return {};
    case CueSource::Agent: return "the set list is cued by the person at Studio, never by the assistant";
    case CueSource::External: return "the set list is cued by the person at Studio, never by another session";
    }
    return "unknown cue source";
}

std::optional<CueRequest> controlCue(std::optional<int> program, int steps, int current, int count, bool liveInput) {
    if (count <= 0) {
        return std::nullopt;
    }
    // A program change wins when both arrived.
    if (program) {
        const int index = liveSceneForProgram(*program, count);
        if (index >= 0) {
            return CueRequest{CueSource::Midi, index};
        }
    }
    // ADR-1705: a mapped Next / Previous, under Page Down / Page Up's rule (a listed project is open, or live input runs).
    if (steps != 0 && (current >= 0 || liveInput)) {
        return CueRequest{CueSource::Mapped, steppedLiveScene(current, steps, count)};
    }
    return std::nullopt;
}

std::optional<CueRequest> keyCue(int delta, int current, int count, bool liveInput) {
    if (count <= 0 || (current < 0 && !liveInput)) {
        return std::nullopt;
    }
    return CueRequest{CueSource::Key, steppedLiveScene(current, delta, count)};
}

// ---- cold or warm ---------------------------------------------------------------------------------------------------

void WarmLedger::record(const std::filesystem::path& file, std::int64_t projectStamp, std::int64_t exeStamp) {
    const auto want = normalised(file);
    for (WarmRecord& r : records_) {
        if (r.file == want) {
            r.projectStamp = projectStamp;
            r.exeStamp = exeStamp;
            return;
        }
    }
    records_.push_back(WarmRecord{want, projectStamp, exeStamp});
}

bool WarmLedger::warm(const std::filesystem::path& file, std::int64_t projectStamp, std::int64_t exeStamp) const {
    const auto want = normalised(file);
    return std::any_of(records_.begin(), records_.end(), [&](const WarmRecord& r) {
        return r.file == want && r.projectStamp == projectStamp && r.exeStamp == exeStamp;
    });
}

std::int64_t fileStamp(const std::filesystem::path& file) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(file, ec);
    return ec ? 0 : static_cast<std::int64_t>(t.time_since_epoch().count());
}

EntryStatus entryStatus(const SetListEntry& entry, const WarmLedger& ledger, std::int64_t exeStamp) {
    std::error_code ec;
    if (!std::filesystem::exists(entry.file, ec)) {
        return {EntryHealth::Missing, kMissingText};
    }
    if (!ledger.warm(entry.file, fileStamp(entry.file), exeStamp)) {
        return {EntryHealth::Cold, kColdWarning};
    }
    return {EntryHealth::Ready, {}};
}

} // namespace avgen::app
