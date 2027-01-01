#include "app/recent_files.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <system_error>
#include <utility>

namespace avgen::app {

using nlohmann::json;

namespace {
constexpr const char* kFormatName = "avgen-recent";
constexpr int kFormatVersion = 2;
} // namespace

RecentFiles::RecentFiles(std::filesystem::path storeFile, std::size_t maxEntries)
    : storeFile_(std::move(storeFile))
    , maxEntries_(std::max<std::size_t>(maxEntries, 1)) {}

std::filesystem::path RecentFiles::normalise(const std::filesystem::path& path) {
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    if (ec) {
        absolute = path;
    }
    return absolute.lexically_normal();
}

void RecentFiles::trim() {
    if (entries_.size() > maxEntries_) {
        entries_.resize(maxEntries_);
    }
    if (workspaces_.size() > kMaxWorkspaces) {
        workspaces_.resize(kMaxWorkspaces);
    }
}

Result<void> RecentFiles::load() {
    std::error_code ec;
    if (!std::filesystem::exists(storeFile_, ec)) {
        entries_.clear();
        workspaces_.clear();
        return {};
    }
    std::ifstream in(storeFile_);
    if (!in) {
        return fail("cannot open '{}' for reading", storeFile_.string());
    }
    const json doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return fail("'{}' is not a valid recent-files list", storeFile_.string());
    }
    const auto format = doc.find("format");
    if (format == doc.end() || !format->is_string() || format->get<std::string>() != kFormatName) {
        return fail("'{}' is not a recent-files list: expected format '{}'", storeFile_.string(),
                    kFormatName);
    }
    const auto version = doc.find("version");
    if (version == doc.end() || !version->is_number_integer()) {
        return fail("'{}' is missing an integer 'version'", storeFile_.string());
    }
    const int v = version->get<int>();
    if (v > kFormatVersion || v < 1) {
        return fail("'{}' has unsupported recent-files version {}", storeFile_.string(), v);
    }
    const auto entries = doc.find("entries");
    if (entries == doc.end() || !entries->is_array()) {
        return fail("'{}': 'entries' must be an array", storeFile_.string());
    }
    std::vector<RecentEntry> loaded;
    loaded.reserve(entries->size());
    for (const json& entry : *entries) {
        RecentEntry e;
        if (v == 1) {
            // Version 1 was the paths alone; they carry over with no time.
            if (!entry.is_string()) {
                return fail("'{}': every entry must be a string", storeFile_.string());
            }
            e.path = std::filesystem::path(entry.get<std::string>()).lexically_normal();
        } else {
            if (!entry.is_object() || !entry.contains("path") || !entry.at("path").is_string()) {
                return fail("'{}': every entry must be an object with a string 'path'", storeFile_.string());
            }
            e.path = std::filesystem::path(entry.at("path").get<std::string>()).lexically_normal();
            if (const auto t = entry.find("lastOpened"); t != entry.end() && !t->is_null()) {
                if (!t->is_number_integer()) {
                    return fail("'{}': 'lastOpened' must be an integer", storeFile_.string());
                }
                e.lastOpened = t->get<std::int64_t>();
            }
        }
        if (e.path.empty() || std::ranges::any_of(loaded, [&](const RecentEntry& x) { return x.path == e.path; })) {
            continue;
        }
        loaded.push_back(std::move(e));
    }
    std::vector<WorkspaceMemory> memory;
    if (const auto ws = doc.find("workspaces"); v >= 2 && ws != doc.end()) {
        if (!ws->is_array()) {
            return fail("'{}': 'workspaces' must be an array", storeFile_.string());
        }
        for (const json& w : *ws) {
            if (!w.is_object() || !w.contains("path") || !w.at("path").is_string() || !w.contains("workspace") ||
                !w.at("workspace").is_string()) {
                return fail("'{}': every workspace entry must have a string 'path' and 'workspace'",
                            storeFile_.string());
            }
            WorkspaceMemory m{std::filesystem::path(w.at("path").get<std::string>()).lexically_normal(),
                              w.at("workspace").get<std::string>()};
            if (m.path.empty() || m.workspace.empty() ||
                std::ranges::any_of(memory, [&](const WorkspaceMemory& x) { return x.path == m.path; })) {
                continue;
            }
            memory.push_back(std::move(m));
        }
    }
    entries_ = std::move(loaded);
    workspaces_ = std::move(memory);
    trim();
    return {};
}

Result<void> RecentFiles::save() const {
    if (const auto parent = storeFile_.parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return fail("cannot create '{}': {}", parent.string(), ec.message());
        }
    }
    json doc;
    doc["format"] = kFormatName;
    doc["version"] = kFormatVersion;
    json list = json::array();
    for (const auto& entry : entries_) {
        json e{{"path", entry.path.string()}};
        if (entry.lastOpened) {
            e["lastOpened"] = *entry.lastOpened;
        }
        list.push_back(std::move(e));
    }
    doc["entries"] = std::move(list);
    json ws = json::array();
    for (const auto& m : workspaces_) {
        ws.push_back(json{{"path", m.path.string()}, {"workspace", m.workspace}});
    }
    doc["workspaces"] = std::move(ws);
    std::ofstream out(storeFile_);
    if (!out) {
        return fail("cannot open '{}' for writing", storeFile_.string());
    }
    out << doc.dump(2) << '\n';
    if (!out) {
        return fail("failed while writing '{}'", storeFile_.string());
    }
    return {};
}

void RecentFiles::opened(const std::filesystem::path& path, std::int64_t when) {
    std::filesystem::path normal = normalise(path);
    if (normal.empty()) {
        return;
    }
    std::erase_if(entries_, [&](const RecentEntry& e) { return e.path == normal; });
    entries_.insert(entries_.begin(), RecentEntry{std::move(normal), when});
    trim();
}

bool RecentFiles::remove(const std::filesystem::path& path) {
    const std::filesystem::path normal = normalise(path);
    if (normal.empty()) {
        return false;
    }
    std::erase_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == normal; });
    return std::erase_if(entries_, [&](const RecentEntry& e) { return e.path == normal; }) > 0;
}

bool RecentFiles::relocate(const std::filesystem::path& from, const std::filesystem::path& to) {
    const std::filesystem::path a = normalise(from);
    std::filesystem::path b = normalise(to);
    if (a.empty() || b.empty()) {
        return false;
    }
    const auto it = std::ranges::find_if(entries_, [&](const RecentEntry& e) { return e.path == a; });
    if (it == entries_.end()) {
        return false;
    }
    if (a == b) {
        return true;
    }
    // The entry being located keeps its place; one already listed at the new path is the same project, so it goes.
    const std::ptrdiff_t index = it - entries_.begin();
    entries_[static_cast<std::size_t>(index)].path = b;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (static_cast<std::ptrdiff_t>(i) != index && entries_[i].path == b) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    // The workspace memory follows the project; the located entry's own memory wins over any at the new path.
    const auto mem = std::ranges::find_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == a; });
    if (mem != workspaces_.end()) {
        std::erase_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == b; });
        const auto again = std::ranges::find_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == a; });
        again->path = std::move(b);
    }
    return true;
}

void RecentFiles::clear() {
    entries_.clear();
}

RecentPresence RecentFiles::presence(const RecentEntry& entry) {
    std::error_code ec;
    return std::filesystem::is_regular_file(entry.path, ec) ? RecentPresence::Present : RecentPresence::Missing;
}

std::vector<std::filesystem::path> RecentFiles::presentPaths(std::size_t most) const {
    std::vector<std::filesystem::path> out;
    for (const RecentEntry& e : entries_) {
        if (out.size() >= most) {
            break;
        }
        if (presence(e) == RecentPresence::Present) {
            out.push_back(e.path);
        }
    }
    return out;
}

void RecentFiles::setLastWorkspace(const std::filesystem::path& project, const std::string& workspace) {
    std::filesystem::path normal = normalise(project);
    if (normal.empty() || workspace.empty()) {
        return;
    }
    std::erase_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == normal; });
    workspaces_.insert(workspaces_.begin(), WorkspaceMemory{std::move(normal), workspace});
    trim();
}

std::optional<std::string> RecentFiles::lastWorkspace(const std::filesystem::path& project) const {
    const std::filesystem::path normal = normalise(project);
    const auto it = std::ranges::find_if(workspaces_, [&](const WorkspaceMemory& m) { return m.path == normal; });
    if (it == workspaces_.end()) {
        return std::nullopt;
    }
    return it->workspace;
}

} // namespace avgen::app
