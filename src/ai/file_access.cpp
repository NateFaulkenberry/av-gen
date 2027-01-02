#include "ai/file_access.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

// The art lane's scratch folders are `<temp>/avgen-art-<pid>-<n>` (ai/art_lane.cpp).
constexpr std::string_view kArtScratchPrefix = "avgen-art-";

fs::path normal(const fs::path& p) {
    fs::path n = p.lexically_normal();
    std::string s = n.string();
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return fs::path(s);
}

fs::path resolved(const fs::path& p) {
    std::error_code ec;
    const fs::path r = fs::weakly_canonical(p, ec);
    return ec ? normal(p) : normal(r);
}

void addBoth(std::vector<std::string>& out, const fs::path& p) {
    for (const fs::path& form : {normal(p), resolved(p)}) {
        const std::string s = form.string();
        if (std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(s);
        }
    }
}

std::vector<fs::path> homes(const FileAccessEnv& env) {
    std::vector<fs::path> out;
    for (const fs::path& h : {env.home, env.accountHome}) {
        if (!h.empty() && h.is_absolute() && std::find(out.begin(), out.end(), normal(h)) == out.end()) {
            out.push_back(normal(h));
        }
    }
    return out;
}

bool isArtScratchPattern(std::string_view p) {
    const std::string pattern = std::string(kArtScratchPrefix) + "*";
    return p.size() > pattern.size() && p.substr(p.size() - pattern.size()) == pattern &&
           p[p.size() - pattern.size() - 1] == '/';
}

// Is `folder` inside the closed place `denied`, or does it contain it? A `.../avgen-art-*` entry matches any folder of
// that name directly under its parent.
bool touches(const fs::path& folder, const std::string& denied, bool& inside) {
    if (isArtScratchPattern(denied)) {
        const fs::path parent = fs::path(denied).parent_path();
        if (pathWithin(parent, folder)) {
            inside = false; // the temporary folder itself, or above it
            return true;
        }
        if (pathWithin(folder, parent)) {
            const fs::path rel = folder.lexically_relative(parent);
            if (!rel.empty() && rel.begin()->string().starts_with(kArtScratchPrefix)) {
                inside = true;
                return true;
            }
        }
        return false;
    }
    const fs::path d(denied);
    if (pathWithin(folder, d)) {
        inside = true;
        return true;
    }
    if (pathWithin(d, folder)) {
        inside = false;
        return true;
    }
    return false;
}

// Never a readable folder: the disk's own places, the home folder and the one it is in.
std::vector<fs::path> broadFolders(const FileAccessEnv& env) {
    std::vector<fs::path> broad{"/",        "/Users",   "/System", "/Library", "/Applications", "/private", "/private/var",
                                "/private/tmp", "/private/etc", "/var",   "/tmp",     "/etc",          "/usr",     "/bin",
                                "/sbin",    "/opt",     "/Volumes", "/cores",  "/dev",          "/Network", "/home"};
    for (const fs::path& h : homes(env)) {
        for (const fs::path& form : {h, resolved(h)}) {
            broad.push_back(form);
            broad.push_back(normal(form.parent_path()));
        }
    }
    return broad;
}

} // namespace

std::vector<fs::path> sharedFolders(const FileAccessEnv& env) {
    std::vector<fs::path> out = broadFolders(env);
    for (const fs::path& h : homes(env)) {
        for (const char* name : {"Desktop", "Downloads", "Documents", "Movies", "Music", "Pictures", "Public", "Library",
                                 "Library/Mobile Documents", "Library/Mobile Documents/com~apple~CloudDocs", "Library/CloudStorage"}) {
            for (const fs::path& form : {normal(h / name), resolved(h / name)}) {
                if (std::ranges::find(out, form) == out.end()) {
                    out.push_back(form);
                }
            }
        }
    }
    return out;
}

bool tooWideForAgents(const fs::path& folder, const std::vector<fs::path>& shared) {
    if (folder.empty()) {
        return false;
    }
    struct stat own {};
    const bool there = ::stat(folder.c_str(), &own) == 0;
    for (const fs::path& form : {normal(folder), resolved(folder)}) {
        if (form.parent_path() == "/Volumes") {
            return true;
        }
        for (const fs::path& s : shared) {
            if (pathWithin(s, form)) {
                return true;
            }
        }
    }
    return there && std::ranges::any_of(shared, [&](const fs::path& s) {
        struct stat st {};
        return ::stat(s.c_str(), &st) == 0 && st.st_dev == own.st_dev && st.st_ino == own.st_ino;
    });
}

bool pathWithin(const fs::path& inner, const fs::path& outer) {
    const fs::path a = normal(inner);
    const fs::path b = normal(outer);
    if (!a.is_absolute() || !b.is_absolute()) {
        return false;
    }
    auto ai = a.begin();
    for (auto bi = b.begin(); bi != b.end(); ++bi, ++ai) {
        if (bi->empty()) {
            continue; // a trailing separator's empty element
        }
        if (ai == a.end() || *ai != *bi) {
            return false;
        }
    }
    return true;
}

FileAccessEnv currentFileAccessEnv(const fs::path& prefsDir) {
    FileAccessEnv env;
    if (const char* h = std::getenv("HOME"); h != nullptr && h[0] == '/') {
        env.home = h;
    }
    struct passwd pw {};
    struct passwd* found = nullptr;
    std::vector<char> buffer(16384);
    if (::getpwuid_r(::getuid(), &pw, buffer.data(), buffer.size(), &found) == 0 && found != nullptr &&
        found->pw_dir != nullptr && found->pw_dir[0] == '/') {
        env.accountHome = found->pw_dir;
    }
    env.prefsDir = prefsDir;
    std::error_code ec;
    env.tempDir = fs::temp_directory_path(ec);
    if (ec) {
        env.tempDir.clear();
    }
    return env;
}

std::vector<std::string> deniedReadPaths(const FileAccessEnv& env) {
    std::vector<std::string> out;
    for (const fs::path& h : homes(env)) {
        for (const char* rel : {".claude", "Library/Keychains", ".ssh", ".aws", ".config/gh", "Library/Application Support/avgen"}) {
            addBoth(out, h / rel);
        }
    }
    addBoth(out, "/Library/Keychains");
    if (!env.prefsDir.empty() && env.prefsDir.is_absolute()) {
        addBoth(out, env.prefsDir);
    }
    if (!env.tempDir.empty() && env.tempDir.is_absolute()) {
        for (const fs::path& t : {normal(env.tempDir), resolved(env.tempDir)}) {
            const std::string s = (t / (std::string(kArtScratchPrefix) + "*")).string();
            if (std::find(out.begin(), out.end(), s) == out.end()) {
                out.push_back(s);
            }
        }
    }
    return out;
}

bool rulePathSafe(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return false;
    }
    return std::none_of(path.begin(), path.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u < 0x20 || u == 0x7f || std::string_view("(),*?[]{}\\!").find(c) != std::string_view::npos;
    });
}

std::string readRule(std::string_view path) { return fmt::format("Read(/{}/**)", path); }

Result<fs::path> expandFolderEntry(std::string_view entry, const fs::path& home) {
    std::string e(entry);
    while (!e.empty() && (e.back() == ' ' || e.back() == '\t' || e.back() == '\n' || e.back() == '\r')) {
        e.pop_back();
    }
    e.erase(0, e.find_first_not_of(" \t\r\n"));
    if (e.empty()) {
        return fail("An empty entry is not a folder.");
    }
    fs::path p;
    if (e == "~" || e.starts_with("~/")) {
        if (home.empty() || !home.is_absolute()) {
            return fail("{} starts with ~ but there is no home folder.", e);
        }
        p = home / (e.size() > 2 ? e.substr(2) : std::string{});
    } else if (e.front() == '/') {
        p = e;
    } else {
        return fail("{} is not a full path (it must start with / or ~).", e);
    }
    return normal(p);
}

Result<fs::path> checkReadableFolder(std::string_view entry, const FileAccessEnv& env) {
    const fs::path home = !env.home.empty() ? env.home : env.accountHome;
    auto expanded = expandFolderEntry(entry, home);
    if (!expanded) {
        return expanded;
    }
    const fs::path literal = *expanded;
    const std::string shown = literal.string();
    if (!rulePathSafe(shown)) {
        return fail("{}: the path has a character the assistant's permission rules cannot carry ( ( ) , * ? [ ] {{ }} \\ ! ).",
                    shown);
    }
    std::error_code ec;
    if (!fs::exists(literal, ec)) {
        return fail("{} does not exist.", shown);
    }
    if (!fs::is_directory(literal, ec)) {
        return fail("{} is not a folder.", shown);
    }
    const fs::path real = normal(fs::canonical(literal, ec));
    if (ec) {
        return fail("{} cannot be resolved: {}", shown, ec.message());
    }
    if (!rulePathSafe(real.string())) {
        return fail("{} resolves to {}, a path the assistant's permission rules cannot carry.", shown, real.string());
    }
    const std::vector<fs::path> broad = broadFolders(env);
    for (const fs::path& b : broad) {
        if (normal(b) == literal || normal(b) == real) {
            return fail("{} is too broad: choose a folder inside it.", shown);
        }
    }
    for (const std::string& d : deniedReadPaths(env)) {
        for (const fs::path& form : {literal, real}) {
            bool inside = false;
            if (touches(form, d, inside)) {
                const std::string place = isArtScratchPattern(d) ? fs::path(d).parent_path().string() + " (the art agent's scratch)" : d;
                if (inside) {
                    return fail("{} is inside {}, which the assistant may never read.", shown, place);
                }
                return fail("{} contains {}, which the assistant may never read: choose a folder inside it.", shown, place);
            }
        }
    }
    return real;
}

bool absentDefaultReadableFolder(std::string_view entry, const FileAccessEnv& env) {
    const std::string e(entry);
    if (std::find(kDefaultReadableFolders.begin(), kDefaultReadableFolders.end(), e) == kDefaultReadableFolders.end()) {
        return false;
    }
    auto expanded = expandFolderEntry(e, !env.home.empty() ? env.home : env.accountHome);
    std::error_code ec;
    return expanded.has_value() && !fs::exists(*expanded, ec);
}

ReadAccess resolveReadAccess(const std::vector<std::string>& entries, const FileAccessEnv& env) {
    ReadAccess out;
    out.denied = deniedReadPaths(env);
    out.shared = sharedFolders(env);
    for (const std::string& d : out.denied) {
        const std::string_view check = isArtScratchPattern(d) ? std::string_view(d).substr(0, d.size() - 1) : std::string_view(d);
        if (!rulePathSafe(check)) {
            out.refused.push_back(fmt::format("every folder: the closed place {} cannot be written as a rule", d));
            return out;
        }
    }
    for (const std::string& e : entries) {
        if (absentDefaultReadableFolder(e, env)) {
            continue; // a default this machine does not have: quietly not granted
        }
        auto folder = checkReadableFolder(e, env);
        if (!folder) {
            out.refused.push_back(fmt::format("{}: {}", e, folder.error().message));
            continue;
        }
        if (std::find(out.folders.begin(), out.folders.end(), *folder) == out.folders.end()) {
            out.folders.push_back(*folder);
        }
    }
    return out;
}

ClosedPlaces::ClosedPlaces(std::vector<std::string> denied) : denied_(std::move(denied)) {
    for (const std::string& d : denied_) {
        struct stat st {};
        if (!isArtScratchPattern(d) && ::stat(d.c_str(), &st) == 0) {
            ids_.emplace_back(static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino));
        }
    }
}

bool ClosedPlaces::holds(const fs::path& file) const {
    for (const std::string& d : denied_) {
        bool inside = false;
        if (touches(file, d, inside) && inside) {
            return true;
        }
    }
    if (ids_.empty()) {
        return false;
    }
    for (fs::path p = normal(file);; p = p.parent_path()) {
        struct stat st {};
        if (::stat(p.c_str(), &st) == 0 &&
            std::find(ids_.begin(), ids_.end(),
                      std::pair{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)}) != ids_.end()) {
            return true;
        }
        if (p == p.parent_path() || p.empty()) {
            return false;
        }
    }
}

std::vector<std::string> studioDataPaths(const FileAccessEnv& env) {
    std::vector<std::string> out;
    for (const fs::path& h : homes(env)) {
        addBoth(out, h / "Library/Application Support/avgen");
    }
    if (!env.prefsDir.empty() && env.prefsDir.is_absolute()) {
        addBoth(out, env.prefsDir);
    }
    return out;
}

ToolResultsAccess sessionToolResultsAccess(const std::vector<fs::path>& candidates, const fs::path& projectDir,
                                           const std::vector<fs::path>& readableFolders,
                                           const std::vector<std::string>& deniedReads,
                                           const std::vector<std::string>& studioData) {
    ToolResultsAccess out;
    out.denied = deniedReads;
    std::vector<fs::path> forms;
    for (const fs::path& c : candidates) {
        if (c.empty() || !c.is_absolute() || normal(c).filename() != "tool-results") {
            out.withheld = "a tool-results folder that is not an absolute path";
            return out;
        }
        for (const fs::path& f : {normal(c), resolved(c)}) {
            if (!rulePathSafe(f.string())) {
                out.withheld = f.string() + " cannot be written as a rule";
                return out;
            }
            if (std::find(forms.begin(), forms.end(), f) == forms.end()) {
                forms.push_back(f);
            }
        }
    }
    if (forms.empty()) {
        out.withheld = "no session";
        return out;
    }
    // The closed places that hold the folder: each must be Studio's own data, which nothing else allowed may touch.
    std::vector<fs::path> allowedFolders;
    for (const fs::path& f : readableFolders) {
        allowedFolders.push_back(normal(f));
        allowedFolders.push_back(resolved(f));
    }
    if (!projectDir.empty()) {
        allowedFolders.push_back(normal(projectDir));
        allowedFolders.push_back(resolved(projectDir));
    }
    std::vector<std::string> opened;
    for (const std::string& d : deniedReads) {
        const bool holds = !isArtScratchPattern(d) &&
                           std::any_of(forms.begin(), forms.end(), [&](const fs::path& f) { return pathWithin(f, fs::path(d)); });
        const bool inside = isArtScratchPattern(d)
                                ? false
                                : std::any_of(forms.begin(), forms.end(), [&](const fs::path& f) { return pathWithin(fs::path(d), f); });
        if (inside) {
            out.withheld = d + " is inside the tool-results folder";
            return out;
        }
        if (!holds) {
            continue;
        }
        if (std::find(studioData.begin(), studioData.end(), d) == studioData.end()) {
            out.withheld = d + " holds the tool-results folder and is not Studio's own data";
            return out;
        }
        for (const fs::path& a : allowedFolders) {
            if (pathWithin(a, fs::path(d)) || pathWithin(fs::path(d), a)) {
                out.withheld = a.string() + " is readable and touches " + d;
                return out;
            }
        }
        opened.push_back(d);
    }
    out.folders = std::move(forms);
    std::erase_if(out.denied, [&](const std::string& d) { return std::find(opened.begin(), opened.end(), d) != opened.end(); });
    return out;
}

std::string readableFoldersRoleText(const std::vector<fs::path>& folders) {
    if (folders.empty()) {
        return {};
    }
    std::string list;
    for (const fs::path& f : folders) {
        list += "\n- " + f.string();
    }
    return "\n\nREADABLE FOLDERS. Besides the project folder, the person lets you list (Glob), search (Grep) and Read "
           "everything in these folders, subfolders included; you can never write there. AV Gen's own asset tools reach "
           "them too: asset.list_importable with `folder` lists the models, sound and environments in one, "
           "asset.inspect and asset.preview look at a file there, and asset.import (asset.import_audio and "
           "audio.import_stem for sound, only sound the person asked for in this project) copies it into the open project "
           "with everything it references. To use something "
           "from another project, import it and work with the id you get back; the other project is never opened, "
           "changed or linked to. A file pattern search never lists folders: before saying a folder the person named "
           "is not there, list its parent (asset.list_importable with `folder`) or look for it with its `findFolder`, "
           "which treats spaces, underscores, hyphens and case as the same. When you hand work to an agent that needs one of these folders, name the path in your "
           "brief. The art agent Reads the project folder only, but the asset tools above work for it as well." +
           list;
}

std::vector<fs::path> leftOutFolders(const std::vector<std::string>& entries, const fs::path& home) {
    std::vector<fs::path> out;
    if (home.empty()) {
        return out;
    }
    const fs::path examples = normal(home / "Documents" / "AV Gen" / "Examples");
    for (const std::string& entry : entries) {
        const auto listed = expandFolderEntry(entry, home);
        if (listed && pathWithin(*listed, examples)) {
            return out;
        }
    }
    out.push_back(examples);
    return out;
}

std::vector<std::string> appContentDenials(const std::vector<fs::path>& folders, const fs::path& projectDir) {
    std::vector<std::string> out;
    for (const fs::path& folder : folders) {
        std::error_code ec;
        if (folder.empty() || !folder.is_absolute() || !fs::is_directory(folder, ec)) {
            continue;
        }
        const fs::path forms[] = {normal(folder), resolved(folder)};
        if (!projectDir.empty() && std::any_of(std::begin(forms), std::end(forms), [&](const fs::path& f) {
                return pathWithin(normal(projectDir), f) || pathWithin(resolved(projectDir), f);
            })) {
            continue;
        }
        for (const fs::path& f : forms) {
            if (rulePathSafe(f.string()) && std::find(out.begin(), out.end(), f.string()) == out.end()) {
                out.push_back(f.string());
            }
        }
    }
    return out;
}

} // namespace avgen::ai
