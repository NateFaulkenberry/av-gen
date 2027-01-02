#include "app/project_arrival.hpp"

#include "api/open_for_write.hpp"
#include "app/project_package.hpp"
#include "core/hash.hpp"
#include "core/json_file.hpp"
#include "core/log.hpp"
#include "shaders/shader_safety.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <ranges>

#if defined(__APPLE__)
#include <sys/xattr.h>
#endif

namespace avgen::app::arrival {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::mutex gMutex;
fs::path gRecordFile;
std::vector<std::weak_ptr<const Arrival>> gOpen; // the held projects this process has open

std::string randomId() {
    std::random_device device;
    std::array<std::uint32_t, 4> n{device(), device(), device(), device()};
    return fmt::format("{:08x}{:08x}{:08x}{:08x}", n[0], n[1], n[2], n[3]);
}

// ---- the record on this Mac ------------------------------------------------------------------------------------------

json readRecord() {
    const fs::path file = recordFile();
    if (file.empty()) {
        return json::object();
    }
    std::ifstream in(file);
    json record = in ? json::parse(in, nullptr, false) : json::object();
    return record.is_object() ? record : json::object();
}

void writeRecord(const json& record) {
    const fs::path file = recordFile();
    if (file.empty()) {
        return;
    }
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (auto r = api::writeFileAtomic(file, record.dump(2) + "\n"); !r) {
        log::warn("projects from elsewhere: {}", r.error().message);
    }
}

std::mutex gRecordWrite;

// What was allowed belongs to the project in its folder: another project that says it has the same id gets none of it.
std::string recordKey(const std::string& id, const fs::path& home) { return id + "|" + home.string(); }

std::set<std::string> texts(const json& j, const char* key) {
    std::set<std::string> out;
    if (const auto it = j.find(key); it != j.end() && it->is_array()) {
        for (const json& item : *it) {
            if (item.is_string()) {
                out.insert(item.get<std::string>());
            }
        }
    }
    return out;
}

constexpr std::size_t kSessionsKept = 8;

void writeEntry(const Arrival& a, const std::set<std::string>& files) {
    if (recordFile().empty()) {
        return;
    }
    const std::lock_guard lock(gRecordWrite);
    json record = readRecord();
    json& entry = record["projects"][recordKey(a.id, a.home)];
    if (!entry.is_object()) {
        entry = json::object();
    }
    std::vector<std::string> sessions;
    for (const std::string& s : entry.value("sessions", std::vector<std::string>{})) {
        if (s != a.session) {
            sessions.push_back(s);
        }
    }
    sessions.push_back(a.session);
    if (sessions.size() > kSessionsKept) {
        sessions.erase(sessions.begin(), sessions.end() - static_cast<std::ptrdiff_t>(kSessionsKept));
    }
    std::vector<std::string> roots;
    for (const fs::path& root : a.fence->roots) {
        roots.push_back(root.string());
    }
    std::vector<std::string> folders;
    for (const fs::path& folder : a.fence->folders) {
        folders.push_back(folder.string());
    }
    entry = {{"home", a.home.string()}, {"roots", roots}, {"sessions", sessions},
             {"refused", a.fence->files}, {"refusedFolders", folders}, {"files", files}, {"shaders", a.shaders}, {"sending", a.sending}};
    writeRecord(record);
}

// ---- what the documents name -----------------------------------------------------------------------------------------

constexpr std::size_t kLongestPath = 1024;
constexpr std::size_t kMostEntries = 20000; // of a folder, looked through for links

bool stepsUp(const std::string& s) {
    return s == ".." || s.starts_with("../") || s.ends_with("/..") || s.find("/../") != std::string::npos;
}

// The files a text could name that a plain name in the same folder could not: absolute, in the home folder, or going up.
std::vector<fs::path> reaching(const std::string& s, const std::vector<fs::path>& bases) {
    if (s.empty() || s.size() > kLongestPath || s.find('\n') != std::string::npos) {
        return {};
    }
    static constexpr std::string_view kProject = "asset://project/";
    static constexpr std::string_view kBuiltin = "asset://builtin/";
    std::vector<fs::path> out;
    if (s.starts_with(kProject) || s.starts_with(kBuiltin)) {
        if (stepsUp(s)) {
            const bool project = s.starts_with(kProject);
            for (const fs::path& base : bases) {
                out.push_back(project ? base / "assets" / s.substr(kProject.size()) : base / s.substr(kBuiltin.size()));
            }
        }
        return out;
    }
    if (s.size() > 1 && s.front() == '/') {
        out.emplace_back(s);
    } else if (s.starts_with("~/")) {
        if (const char* home = std::getenv("HOME"); home != nullptr) {
            out.push_back(fs::path(home) / s.substr(2));
        }
    } else if (stepsUp(s)) {
        for (const fs::path& base : bases) {
            out.push_back(base / s);
        }
    }
    return out;
}

struct Named {
    std::vector<Outside> there;  // files, outside
    std::set<std::string> files; // every name outside, whether or not something is there now
    std::vector<fs::path> folders;
};

bool inAny(const fs::path& real, const std::vector<fs::path>& roots) {
    return std::ranges::any_of(roots, [&](const fs::path& root) { return fence::within(real, root); });
}

std::string escaped(std::string key) {
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] == '~') {
            key.replace(i, 1, "~0");
            ++i;
        } else if (key[i] == '/') {
            key.replace(i, 1, "~1");
            ++i;
        }
    }
    return key;
}

// Every text of every document that came with the project, whatever its key: a reader that is written later, or one
// nobody thought of, names its files in the same documents.
Named namedOutside(const fs::path& project, const json& document, const std::vector<fs::path>& roots) {
    Named out;
    const auto add = [&](const fs::path& real, const fs::path& doc, const std::string& pointer, const std::string& written) {
        if (inAny(real, roots)) {
            return;
        }
        std::error_code ec;
        if (fs::is_directory(real, ec)) {
            if (std::ranges::none_of(roots, [&](const fs::path& root) { return fence::within(root, real); })) {
                out.folders.push_back(real);
            }
            return;
        }
        if (out.files.insert(real.string()).second && fs::exists(real, ec)) {
            out.there.push_back({doc, pointer, written, real});
        }
    };
    const fs::path home = fence::realName(project).parent_path();
    std::set<std::string> seen;
    std::deque<fs::path> waiting;
    const auto walk = [&](const fs::path& file, const json& root) {
        const std::vector<fs::path> bases = file.parent_path() == home ? std::vector<fs::path>{home}
                                                                       : std::vector<fs::path>{file.parent_path(), home};
        const auto visit = [&](const auto& self, const json& j, const std::string& at) -> void {
            if (j.is_string()) {
                const std::string& s = j.get_ref<const std::string&>();
                for (const fs::path& p : reaching(s, bases)) {
                    add(fence::realName(p), file, at, s);
                }
                if (s.size() <= kLongestPath && s.ends_with(".json")) {
                    for (const fs::path& base : bases) {
                        const fs::path p = fence::realName(s.starts_with("asset://project/") ? base / "assets" / s.substr(16) : base / s);
                        std::error_code ec;
                        if (inAny(p, roots) && fs::is_regular_file(p, ec) && seen.insert(p.string()).second) {
                            waiting.push_back(p);
                        }
                    }
                }
            } else if (j.is_object()) {
                for (const auto& [key, value] : j.items()) {
                    self(self, value, at + "/" + escaped(key));
                }
            } else if (j.is_array()) {
                for (std::size_t i = 0; i < j.size(); ++i) {
                    if (!j[i].is_number()) {
                        self(self, j[i], at + "/" + std::to_string(i));
                    }
                }
            }
        };
        visit(visit, root, "");
    };
    const fs::path self = fence::realName(project);
    seen.insert(self.string());
    walk(self, document);
    while (!waiting.empty()) {
        const fs::path file = std::move(waiting.front());
        waiting.pop_front();
        std::ifstream in(file);
        const json j = json::parse(in, nullptr, false);
        if (!j.is_discarded()) {
            walk(file, j);
        }
    }
    // A link that came with it points wherever its maker said.
    std::size_t entries = 0;
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(home, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (++entries > kMostEntries) {
            log::warn("projects from elsewhere: '{}' has more than {} items; the rest were not looked through for links",
                      home.filename().string(), kMostEntries);
            break;
        }
        std::error_code e;
        if (it->is_symlink(e)) {
            add(fence::realName(it->path()), self, "", it->path().lexically_relative(home).string());
        }
    }
    return out;
}

// ---- the evidence ----------------------------------------------------------------------------------------------------

bool marked(const fs::path& item, std::int64_t since) {
    const auto mark = markOf(item);
    return mark && mark->downloaded && mark->when >= since;
}

// The mark on the project, or on the package it is in. Empty when it does not count.
std::string evidence(const fs::path& project) {
    const json record = readRecord();
    const auto since = record.find("since");
    if (since == record.end() || !since->is_number_integer()) {
        return {};
    }
    for (const fs::path& item : {project, package::packageOf(project)}) {
        if (!item.empty() && marked(item, since->get<std::int64_t>())) {
            return item.string();
        }
    }
    return {};
}

// Everything that came together: the folder the project is in, and up for as long as macOS marked the folder too.
fs::path top(const fs::path& home) {
    fs::path root = home;
    for (fs::path up = home; up.has_relative_path(); up = up.parent_path()) {
        const auto mark = markOf(up);
        if (!mark || !mark->downloaded) {
            break;
        }
        root = up;
    }
    return root;
}

Ref keep(Arrival a) {
    auto ref = std::make_shared<const Arrival>(std::move(a));
    const std::lock_guard lock(gMutex);
    std::erase_if(gOpen, [](const auto& weak) { return weak.expired(); });
    gOpen.push_back(ref);
    return ref;
}

fence::Ref fenceFor(const std::string& session, std::vector<fs::path> roots, const Named& named, std::set<std::string> allowed) {
    fence::Fence f;
    f.of = session;
    f.roots = std::move(roots);
    f.files = named.files;
    f.folders = named.folders;
    f.allowed = std::move(allowed);
    return fence::raise(std::move(f));
}

} // namespace

void setRecordFile(const fs::path& file) {
    const std::lock_guard lock(gMutex);
    gRecordFile = file;
}

fs::path recordFile() {
    const std::lock_guard lock(gMutex);
    return gRecordFile;
}

void startCounting() {
    const std::lock_guard lock(gRecordWrite);
    json record = readRecord();
    if (!record.contains("since")) {
        record["since"] = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        writeRecord(record);
    }
}

std::optional<Mark> readMark(const std::string& value) {
    const auto first = value.find(';');
    if (first == std::string::npos || first == 0) {
        return std::nullopt;
    }
    const auto second = value.find(';', first + 1);
    const std::string flags = value.substr(0, first);
    const std::string when = value.substr(first + 1, second == std::string::npos ? second : second - first - 1);
    char* end = nullptr;
    const unsigned long bits = std::strtoul(flags.c_str(), &end, 16);
    if (*end != '\0' || when.empty()) {
        return std::nullopt;
    }
    Mark mark;
    mark.downloaded = (bits & 0x1UL) != 0;
    mark.when = static_cast<std::int64_t>(std::strtoll(when.c_str(), &end, 16));
    if (*end != '\0') {
        return std::nullopt;
    }
    return mark;
}

std::optional<Mark> markOf(const fs::path& file) {
#if defined(__APPLE__)
    std::array<char, 512> buffer{};
    const ssize_t n = ::getxattr(file.c_str(), "com.apple.quarantine", buffer.data(), buffer.size() - 1, 0, 0);
    return n > 0 ? readMark(std::string(buffer.data(), static_cast<std::size_t>(n))) : std::nullopt;
#else
    static_cast<void>(file);
    return std::nullopt;
#endif
}

Ref of(const fs::path& path, const json& document) {
    if (!document.is_object()) {
        return nullptr;
    }
    const auto key = document.find(kKey);
    const bool carries = key != document.end() && key->is_object();
    const auto text = [&](const char* name) {
        return carries && key->contains(name) && (*key)[name].is_string() ? (*key)[name].get<std::string>() : std::string();
    };
    if (const std::string session = text("session"); !session.empty()) {
        // A copy this program made of a project it has open, or that another copy of this program has.
        std::optional<Arrival> opened;
        {
            const std::lock_guard lock(gMutex);
            for (const auto& weak : std::views::reverse(gOpen)) { // the newest has what was allowed last
                if (auto a = weak.lock(); a && a->session == session) {
                    if (a->copy) {
                        return a;
                    }
                    opened = *a;
                    opened->copy = true;
                    break;
                }
            }
        }
        if (opened) {
            return keep(std::move(*opened));
        }
        const json record = readRecord();
        for (const auto& [name, entry] : record.value("projects", json::object()).items()) {
            if (!entry.is_object() || !texts(entry, "sessions").contains(session)) {
                continue;
            }
            Arrival a;
            a.id = text("id");
            a.session = session;
            a.copy = true;
            a.home = entry.value("home", std::string());
            a.shaders = texts(entry, "shaders");
            a.sending = texts(entry, "sending");
            std::vector<fs::path> roots;
            for (const std::string& root : texts(entry, "roots")) {
                roots.emplace_back(root);
            }
            Named named; // what was refused when it was opened: a copy names some of its files from another folder
            named.files = texts(entry, "refused");
            for (const std::string& folder : texts(entry, "refusedFolders")) {
                named.folders.emplace_back(folder);
            }
            a.fence = fenceFor(a.session, std::move(roots), named, texts(entry, "files"));
            return keep(std::move(a));
        }
    }
    const fs::path file = fence::realName(path);
    const std::string from = carries ? std::string() : evidence(file);
    if (!carries && from.empty()) {
        return nullptr;
    }
    Arrival a;
    a.home = file.parent_path();
    a.id = text("id");
    if (a.id.empty()) { // until its first save writes one: the same each time it is opened here
        a.id = sha256Hex(file.string()).substr(0, 32);
    }
    a.session = randomId();
    std::vector<fs::path> roots{top(a.home)};
    std::set<std::string> files;
    const json record = readRecord();
    const json projects = record.value("projects", json::object());
    if (const auto entry = projects.find(recordKey(a.id, a.home)); entry != projects.end() && entry->is_object()) {
        for (const std::string& root : texts(*entry, "roots")) {
            if (std::ranges::find(roots, fs::path(root)) == roots.end()) {
                roots.emplace_back(root);
            }
        }
        files = texts(*entry, "files");
        a.shaders = texts(*entry, "shaders");
        a.sending = texts(*entry, "sending");
    }
    const Named named = namedOutside(path, document, roots);
    for (const Outside& o : named.there) {
        if (!files.contains(o.file.string())) {
            a.outside.push_back(o);
        }
    }
    a.fence = fenceFor(a.session, std::move(roots), named, files);
    writeEntry(a, files);
    log::info("project '{}' came from somewhere else ({}): {} file(s) outside it are left out", path.filename().string(),
              carries ? "it says so" : "macOS marked it", a.outside.size());
    return keep(std::move(a));
}

Held hold(json& document, const Arrival& arrival) {
    Held held;
    const auto outside = [&](const json& j) {
        if (!j.is_string() || j.get_ref<const std::string&>().empty()) {
            return false;
        }
        const fs::path p = j.get<std::string>();
        return !inAny(fence::realName(p.is_absolute() ? p : arrival.home / p), arrival.fence->roots);
    };
    if (arrival.copy) { // what this program wrote of what was held already
        return held;
    }
    if (const auto assets = document.find("assets"); assets != document.end() && assets->is_object()) {
        if (const auto scene = assets->find("scene"); scene != assets->end() && scene->is_object() && scene->contains("base") &&
                                                      outside((*scene)["base"])) {
            scene->erase("base");
        }
    }
    for (const char* block : {"render", "pathtrace"}) {
        if (const auto it = document.find(block); it != document.end() && it->is_object() && it->contains("path") &&
                                                  outside((*it)["path"])) {
            (*it)["path"] = "";
        }
    }
    if (const auto control = document.find("control"); control != document.end() && control->is_object()) {
        if (const auto osc = control->find("osc"); osc != control->end() && osc->is_object()) {
            const auto on = osc->find("feedback");
            const auto host = osc->find("feedbackHost");
            if (on != osc->end() && on->is_boolean() && on->get<bool>() && host != osc->end() && host->is_string() &&
                !host->get_ref<const std::string&>().empty()) {
                const auto port = osc->find("feedbackPort");
                const std::string target = fmt::format("{}:{}", host->get<std::string>(),
                                                       port != osc->end() && port->is_number_integer() ? port->get<std::int64_t>() : 9001);
                if (!arrival.sending.contains(target)) {
                    *on = false;
                    held.sending = target;
                }
            }
        }
    }
    return held;
}

std::string shaderProblem(const fs::path& file, const Arrival& arrival) {
    if (auto may = fence::admit(file); !may) {
        return fence::kOutside;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return {}; // missing: the loader says so
    }
    const std::string source{std::istreambuf_iterator<char>(in), {}};
    if (arrival.shaders.contains(sha256Hex(source))) {
        return {};
    }
    const shaders::SafetyReport report = shaders::checkShaderSafety(source, file.stem().string());
    return report.ok ? std::string() : "the shader did not pass the check: " + report.firstError();
}

json mark(const Arrival& arrival, bool forCopy) {
    json j{{"from", "elsewhere"}, {"id", arrival.id}};
    if (forCopy) {
        j["session"] = arrival.session;
    }
    return j;
}

json newMark() { return {{"from", "elsewhere"}, {"id", randomId()}}; }

Ref allow(const Arrival& arrival, bool files, const std::set<std::string>& shaders, const std::string& sending) {
    Arrival a = arrival;
    fence::Fence f = *arrival.fence;
    if (files) {
        f.allowed.insert(f.files.begin(), f.files.end());
        for (const fs::path& folder : f.folders) {
            f.allowed.insert(folder.string());
        }
        a.outside.clear();
    }
    a.shaders.insert(shaders.begin(), shaders.end());
    if (!sending.empty()) {
        a.sending.insert(sending);
    }
    const std::set<std::string> allowed = f.allowed;
    a.fence = fence::raise(std::move(f));
    writeEntry(a, allowed);
    return keep(std::move(a));
}

Ref withShaders(const Ref& arrival, const std::set<std::string>& shaders) {
    if (std::ranges::includes(arrival->shaders, shaders)) {
        return arrival;
    }
    Arrival a = *arrival;
    a.shaders.insert(shaders.begin(), shaders.end());
    return keep(std::move(a));
}

Ref movedTo(const Arrival& arrival, const fs::path& project) {
    Arrival a = arrival;
    a.home = fence::realName(project).parent_path();
    fence::Fence f = *arrival.fence;
    if (!inAny(a.home, f.roots)) {
        f.roots.push_back(a.home);
    }
    a.fence = fence::raise(std::move(f));
    return keep(std::move(a));
}

void remember(const Ref& arrival, const fs::path& project, const std::set<std::string>& shaders, const std::string& sending) {
    if (!arrival || recordFile().empty()) {
        return;
    }
    std::ifstream in(project);
    const json document = json::parse(in, nullptr, false);
    if (!document.is_object()) {
        return;
    }
    std::set<std::string> files;
    const fence::Fence& f = *arrival->fence;
    const Named named = namedOutside(project, document, f.roots);
    for (const std::string& file : named.files) {
        if (!f.files.contains(file) || f.allowed.contains(file)) {
            files.insert(file);
        }
    }
    for (const fs::path& folder : named.folders) {
        if (std::ranges::find(f.folders, folder) == f.folders.end() || f.allowed.contains(folder.string())) {
            files.insert(folder.string());
        }
    }
    Arrival a = *arrival;
    a.shaders = shaders;
    a.sending.clear();
    if (!sending.empty()) {
        a.sending.insert(sending);
    }
    writeEntry(a, files);
}

} // namespace avgen::app::arrival
