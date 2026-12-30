#include "app/autosave.hpp"

#include "api/open_for_write.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <functional>

#if defined(__APPLE__)
#include <sys/clonefile.h>
#endif

namespace avgen::app::autosave {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr const char* kMarker = "version.json";
constexpr const char* kJournal = "replacing.json";
constexpr const char* kTemporary = ".autosave-tmp";

std::string kindName(Kind k) { return k == Kind::Saved ? "saved" : "autosave"; }

Result<void> copyFile(const fs::path& from, const fs::path& to) {
#if defined(__APPLE__)
    // A clone shares the blocks until one side is rewritten: an unchanged scene costs no disk.
    if (::clonefile(from.c_str(), to.c_str(), 0) == 0) {
        return {};
    }
#endif
    return api::copyFileAtomic(from, to);
}

std::optional<json> readJson(const fs::path& file) {
    std::ifstream in(file);
    if (!in) {
        return std::nullopt;
    }
    json j = json::parse(in, nullptr, false);
    return j.is_object() ? std::optional<json>(std::move(j)) : std::nullopt;
}

std::optional<Version> readVersion(const fs::path& folder) {
    std::error_code ec;
    if (fs::is_symlink(folder, ec)) {
        return std::nullopt;
    }
    const auto marker = readJson(folder / kMarker);
    if (!marker || marker->value("avgenVersion", 0) != 1) {
        return std::nullopt;
    }
    Version v;
    v.folder = folder;
    v.name = folder.filename().string();
    v.kind = marker->value("kind", std::string()) == "saved" ? Kind::Saved : Kind::Autosave;
    for (const json& name : marker->value("files", json::array())) {
        const fs::path file = folder / fs::path(name.get<std::string>()).filename();
        v.bytes += fs::file_size(file, ec);
        v.files.push_back(file);
    }
    return v;
}

} // namespace

Action decide(const Facts& f) {
    if (!f.enabled || f.show || !f.dirty || (f.revision == f.written && !f.edited) || f.now - f.lastWrite < f.intervalSeconds) {
        return Action::Nothing;
    }
    const bool overdue = f.now - f.lastWrite >= f.intervalSeconds + kQuietWaitSeconds;
    if ((f.held || f.busy) && !overdue) {
        return Action::Nothing;
    }
    if (f.request || !f.hasFile || !f.writable || f.example || f.changedOnDisk) {
        return Action::Recovery; // a copy takes nothing from anyone: an open edit does not hold it back
    }
    if (f.editing && !overdue) {
        return Action::Nothing;
    }
    // Under a hand or an open edit the files are left alone, however long it lasts.
    return f.held || f.editing ? Action::Recovery : Action::Save;
}

const char* whyNothing(const Facts& f) {
    if (!f.enabled || !f.dirty || decide(f) != Action::Nothing) {
        return nullptr;
    }
    if (f.show) {
        return "a show or Perform is open";
    }
    if (f.revision == f.written && !f.edited) {
        return "nothing has changed since the last one";
    }
    return "it is waiting for its time or a quiet moment";
}

Stamp stampOf(const fs::path& file) {
    std::error_code ec;
    Stamp s;
    const auto size = fs::file_size(file, ec);
    if (ec) {
        return s;
    }
    const auto written = fs::last_write_time(file, ec);
    if (ec) {
        return s;
    }
    return Stamp{true, size, written};
}

fs::path historyFolder(const fs::path& projectFolder) { return projectFolder / ".avgen" / "history"; }

Result<Version> keepVersion(const fs::path& projectFolder, Kind kind, const std::vector<fs::path>& files) {
    if (auto there = projectFolderThere(projectFolder); !there) {
        return std::unexpected(there.error());
    }
    std::error_code ec;
    const fs::path history = historyFolder(projectFolder);
    fs::create_directories(history, ec);
    if (ec) {
        return fail("cannot make '{}': {}", history.string(), ec.message());
    }
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    ::localtime_r(&now, &local);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H.%M.%S", &local);
    fs::path folder = history / fmt::format("{} {}", stamp, kindName(kind));
    for (int n = 2; fs::exists(folder, ec) && n < 1000; ++n) {
        folder = history / fmt::format("{}.{:03} {}", stamp, n, kindName(kind));
    }
    const fs::path partial = history / (folder.filename().string() + kTemporary);
    fs::remove_all(partial, ec);
    fs::create_directory(partial, ec);
    if (ec) {
        return fail("cannot keep a version in '{}': {}", history.string(), ec.message());
    }
    const auto abandon = [&](const std::string& why) {
        std::error_code e;
        fs::remove_all(partial, e);
        return fail("cannot keep a version: {}", why);
    };
    json names = json::array();
    for (const fs::path& file : files) {
        if (!fs::exists(file, ec)) {
            continue;
        }
        if (auto r = copyFile(file, partial / file.filename()); !r) {
            return abandon(r.error().message);
        }
        names.push_back(file.filename().string());
    }
    const json marker{{"avgenVersion", 1}, {"kind", kindName(kind)}, {"files", names}};
    if (auto r = api::writeFileAtomic(partial / kMarker, marker.dump(2) + "\n"); !r) {
        return abandon(r.error().message);
    }
    fs::rename(partial, folder, ec);
    if (ec) {
        return abandon(ec.message());
    }
    if (auto v = readVersion(folder)) {
        return *v;
    }
    return fail("cannot read back the version '{}'", folder.string());
}

std::vector<Version> versions(const fs::path& projectFolder) {
    std::error_code ec;
    std::vector<Version> out;
    for (fs::directory_iterator it(historyFolder(projectFolder), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().string().ends_with(kTemporary)) {
            continue;
        }
        if (auto v = readVersion(it->path())) {
            out.push_back(std::move(*v));
        }
    }
    // The names start with the date and time, and a second one within a second has a number after it.
    std::sort(out.begin(), out.end(), [](const Version& a, const Version& b) {
        return a.name.substr(0, a.name.rfind(' ')) > b.name.substr(0, b.name.rfind(' '));
    });
    return out;
}

void prune(const fs::path& projectFolder, std::uint64_t cap, std::size_t autosaves, const fs::path& also) {
    std::uint64_t used = 0;
    std::size_t kept = 0;
    bool savedKept = false;
    const std::vector<Version> all = versions(projectFolder);
    for (const Version& v : all) {
        if (v.folder == also) {
            used += v.bytes;
        } else if (v.kind == Kind::Saved && !savedKept) {
            used += v.bytes; // the person's last own save, whatever it costs
        }
        savedKept = savedKept || v.kind == Kind::Saved;
    }
    savedKept = false;
    bool full = false;
    for (const Version& v : all) {
        const bool newestSaved = v.kind == Kind::Saved && !savedKept;
        savedKept = savedKept || v.kind == Kind::Saved;
        if (newestSaved || v.folder == also) {
            continue;
        }
        full = full || used + v.bytes > cap || kept >= autosaves;
        if (full) {
            std::error_code ec;
            fs::remove_all(v.folder, ec);
        } else {
            used += v.bytes;
            ++kept;
        }
    }
}

Result<void> restore(const fs::path& projectFolder, const Version& version, Stop stop) {
    std::error_code ec;
    std::vector<fs::path> staged;
    const auto abandon = [&](const std::string& why) {
        for (const fs::path& s : staged) {
            std::error_code e;
            fs::remove(s, e);
        }
        return fail("cannot put the earlier version back: {}", why);
    };
    for (const fs::path& file : version.files) {
        const fs::path temp = projectFolder / (file.filename().string() + kTemporary);
        fs::remove(temp, ec);
        if (auto r = copyFile(file, temp); !r) {
            return abandon(r.error().message);
        }
        staged.push_back(temp);
    }
    // From here on a crash finishes the job: `finishInterrupted` restores this version again, so the project and its
    // scene never end up from two different times.
    const fs::path journal = historyFolder(projectFolder) / kJournal;
    // "again": putting a version back twice is harmless, so a cut-off one is always redone.
    const json record{{"version", version.folder.filename().string()}, {"files", json::array()}, {"again", true}};
    if (auto r = api::writeFileAtomic(journal, record.dump(2) + "\n"); !r) {
        return abandon(r.error().message);
    }
    for (std::size_t i = 0; i < staged.size(); ++i) {
        fs::rename(staged[i], projectFolder / version.files[i].filename(), ec);
        if (ec) {
            return abandon(ec.message());
        }
        if (stop == Stop::AfterFirstRename) {
            return fail("stopped");
        }
    }
    fs::remove(journal, ec);
    return {};
}

fs::path temporaryFor(const fs::path& target) { return fs::path(target.string() + kTemporary); }

void discardStaged(const std::vector<fs::path>& targets) {
    for (const fs::path& t : targets) {
        std::error_code ec;
        fs::remove(temporaryFor(t), ec);
    }
}

Result<void> stage(const std::vector<Write>& writes, const std::function<bool()>& abandoned) {
    constexpr std::size_t kPiece = 1U << 20U;
    for (const Write& w : writes) {
        const fs::path temp = temporaryFor(w.target);
        std::error_code ec;
        fs::remove(temp, ec); // never written through a link left under this name
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        for (std::size_t at = 0; out && at < w.text.size(); at += kPiece) {
            if (abandoned && abandoned()) {
                return fail("abandoned");
            }
            out.write(w.text.data() + at, static_cast<std::streamsize>(std::min(kPiece, w.text.size() - at)));
        }
        out.close();
        if (!out) {
            return fail("cannot write '{}'", temp.string());
        }
    }
    return {};
}

Result<Version> commit(const fs::path& projectFolder, const std::vector<fs::path>& targets, Kind keepAs, Stop stop) {
    const auto abandon = [&](const std::string& why) {
        discardStaged(targets);
        return fail("{}", why);
    };
    // Putting a version back goes by file name into this folder, so nothing outside it may be replaced.
    for (const fs::path& t : targets) {
        if (t.parent_path() != projectFolder) {
            return std::unexpected(abandon(fmt::format("'{}' is not in the project's folder", t.string())).error());
        }
    }
    auto before = keepVersion(projectFolder, keepAs, targets);
    if (!before) {
        discardStaged(targets);
        return before;
    }
    json names = json::array();
    for (const fs::path& t : targets) {
        names.push_back(t.filename().string());
    }
    const fs::path journal = historyFolder(projectFolder) / kJournal;
    const json record{{"version", before->folder.filename().string()}, {"files", names}};
    if (auto r = api::writeFileAtomic(journal, record.dump(2) + "\n"); !r) {
        return std::unexpected(abandon(r.error().message).error());
    }
    if (stop == Stop::AfterTemporaries) {
        return fail("stopped");
    }
    std::error_code ec;
    for (const fs::path& target : targets) {
        fs::rename(temporaryFor(target), target, ec);
        if (ec) {
            const std::string why = ec.message();
            (void)finishInterrupted(projectFolder);
            return fail("cannot write '{}': {}", target.string(), why);
        }
        if (stop == Stop::AfterFirstRename) {
            return fail("stopped");
        }
    }
    if (stop == Stop::AfterRenames) {
        return fail("stopped");
    }
    fs::remove(journal, ec);
    return before;
}

Result<Version> replace(const fs::path& projectFolder, const std::vector<Write>& writes, Kind keepAs, Stop stop) {
    std::vector<fs::path> targets;
    for (const Write& w : writes) {
        if (w.target.parent_path() != projectFolder) {
            return fail("'{}' is not in the project's folder", w.target.string());
        }
        targets.push_back(w.target);
    }
    if (auto r = stage(writes); !r) {
        discardStaged(targets);
        return std::unexpected(r.error());
    }
    return commit(projectFolder, targets, keepAs, stop);
}

Result<bool> finishInterrupted(const fs::path& projectFolder) {
    const fs::path journal = historyFolder(projectFolder) / kJournal;
    std::error_code ec;
    if (!fs::exists(journal, ec)) {
        return false;
    }
    const auto record = readJson(journal);
    if (!record) {
        fs::remove(journal, ec);
        return false;
    }
    std::vector<fs::path> targets;
    for (const json& name : record->value("files", json::array())) {
        targets.push_back(projectFolder / fs::path(name.get<std::string>()).filename());
    }
    if (!record->value("again", false)) {
        // Every temporary renamed: the new files are complete and only the journal was left behind.
        const bool unfinished = std::any_of(targets.begin(), targets.end(), [](const fs::path& t) {
            std::error_code e;
            return fs::exists(temporaryFor(t), e);
        });
        if (!unfinished) {
            fs::remove(journal, ec);
            return false;
        }
    }
    const auto version = readVersion(historyFolder(projectFolder) /
                                     fs::path(record->value("version", std::string())).filename());
    if (!version) {
        return fail("a save was interrupted and the version kept before it is not there");
    }
    if (!record->value("again", false)) {
        // What is there now goes to the earlier versions before it is put back; and from here the roll back is owed,
        // whatever becomes of the temporaries.
        if (auto kept = keepVersion(projectFolder, Kind::Autosave, targets); !kept) {
            return std::unexpected(kept.error());
        }
        json owed = *record;
        owed["again"] = true;
        if (auto r = api::writeFileAtomic(journal, owed.dump(2) + "\n"); !r) {
            return std::unexpected(r.error());
        }
    }
    discardStaged(targets);
    if (auto r = restore(projectFolder, *version); !r) {
        return std::unexpected(r.error());
    }
    fs::remove(journal, ec);
    return true;
}

fs::path recoveryFile(const fs::path& project, bool besideProject, const fs::path& elsewhere) {
    if (project.empty()) {
        return elsewhere / "untitled.recovery.json";
    }
    const std::string name = project.stem().string();
    if (besideProject) {
        return project.parent_path() / (name + ".recovery.json");
    }
    // Two projects of one name are two files: the folder's path tells them apart.
    const auto key = std::hash<std::string>{}(project.lexically_normal().string());
    return elsewhere / fmt::format("{}-{:016x}.recovery.json", name, key);
}

bool isRecoveryFile(const fs::path& file) { return file.filename().string().ends_with(".recovery.json"); }

bool offerRecovery(const fs::path& recovery, const fs::path& project) {
    const Stamp copy = stampOf(recovery);
    if (!copy.exists) {
        return false;
    }
    const Stamp saved = stampOf(project);
    const Stamp scene = stampOf(project.parent_path() / (project.stem().string() + ".scene.json"));
    return (!saved.exists || copy.written > saved.written) && (!scene.exists || copy.written > scene.written);
}

} // namespace avgen::app::autosave
