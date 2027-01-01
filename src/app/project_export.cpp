#include "app/project_export.hpp"

#include "api/open_for_write.hpp"
#include "app/engine.hpp"
#include "app/project_arrival.hpp"
#include "app/project_package.hpp"
#include "assets/asset_catalog.hpp"
#include "assets/asset_probe.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "graph/graph.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <csignal>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <tuple>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

extern char** environ;

namespace avgen::app::exporting {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr double kPlacing = 0.98;

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string readAll(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

json readJson(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? json::parse(in, nullptr, false) : json(json::value_t::discarded);
}

bool isFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

bool there(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(p, ec).type() != fs::file_type::not_found;
}

fs::path real(const fs::path& p) {
    std::error_code ec;
    const fs::path full = fs::weakly_canonical(fs::absolute(p, ec), ec);
    return ec ? p.lexically_normal() : full;
}

std::optional<fs::path> below(const fs::path& file, const fs::path& folder) {
    if (folder.empty()) {
        return std::nullopt;
    }
    const fs::path rel = file.lexically_relative(folder);
    if (rel.empty() || rel == "." || *rel.begin() == "..") {
        return std::nullopt;
    }
    return rel;
}

std::uint64_t sizeOf(const fs::path& file) {
    std::error_code ec;
    const auto n = fs::file_size(file, ec);
    return ec ? 0 : n;
}

// Regular files under `folder`, never through a link.
std::vector<fs::path> filesUnder(const fs::path& folder, int depth = 32) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it.depth() >= depth) {
            it.disable_recursion_pending();
        }
        if (it->symlink_status(ec).type() == fs::file_type::regular) {
            out.push_back(it->path());
        }
    }
    std::ranges::sort(out);
    return out;
}

bool stopped(const std::atomic<bool>* stop) { return stop != nullptr && stop->load(); }

std::string count(std::size_t n, const char* one, const char* many) { return fmt::format("{} {}", n, n == 1 ? one : many); }

bool isModel(const fs::path& file) {
    const std::string ext = lower(file.extension().string());
    return ext == ".glb" || ext == ".gltf";
}

// ---- the person's own files that go along when asked for

std::vector<fs::path> finishedVideos(const fs::path& projectFolder) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(projectFolder / "renders", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string ext = lower(it->path().extension().string());
        if ((ext == ".mp4" || ext == ".mov" || ext == ".m4v") && !it->path().filename().string().starts_with('.') &&
            it->symlink_status(ec).type() == fs::file_type::regular) {
            out.push_back(it->path());
        }
    }
    std::ranges::sort(out);
    return out;
}

// ---- processes and the mark

std::string startOf(long pid) {
#ifdef __APPLE__
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    kinfo_proc info{};
    std::size_t size = sizeof info;
    if (::sysctl(name, 4, &info, &size, nullptr, 0) != 0 || size == 0) {
        return {};
    }
    return fmt::format("{}.{:06}", info.kp_proc.p_starttime.tv_sec, info.kp_proc.p_starttime.tv_usec);
#else
    const std::string stat = readAll(fmt::format("/proc/{}/stat", pid));
    const auto close = stat.rfind(')');
    if (close == std::string::npos) {
        return {};
    }
    std::istringstream rest(stat.substr(close + 1));
    std::string field;
    for (int i = 3; i <= 22 && rest >> field; ++i) {
    }
    return field;
#endif
}

std::vector<std::string> namesIn(const fs::path& folder) {
    std::error_code ec;
    std::vector<std::string> names;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        names.push_back(it->path().filename().string());
    }
    return names;
}

// Takes away what is in a folder, but not what is called `keep`. fs::remove_all is not enough on ExFAT: macOS lists an
// accented name decomposed there, and finds an item made a moment ago only by the spelling it was made with, so what is
// listed "is not there" and stays.
void removeInside(const fs::path& folder, const std::string& keep = {}) {
    std::error_code ec;
    for (const std::string& name : namesIn(folder)) {
        if (name == keep) {
            continue;
        }
        for (const std::string& spelled : {name, package::composed(name)}) {
            const fs::path item = folder / spelled;
            if (fs::symlink_status(item, ec).type() == fs::file_type::directory) {
                removeInside(item);
            }
            fs::remove(item, ec);
        }
    }
}

// Takes a hidden folder away, its mark last: what is left of one that would not go is still known as an export's.
void removeHidden(const fs::path& folder) {
    std::error_code ec;
    for (int tries = 0; tries < 5 && there(folder); ++tries) {
        if (tries > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // something may be looking at it
        }
        removeInside(folder, kMarkFile);
        if (std::ranges::all_of(namesIn(folder), [](const std::string& name) {
                return name == kMarkFile || name == std::string("._") + kMarkFile;
            })) {
            fs::remove_all(folder, ec);
        }
    }
}

// The hidden folder of one export, gone with the object.
class Hidden {
public:
    ~Hidden() {
        if (!folder_.empty()) {
            removeHidden(folder_);
        }
    }
    Result<void> make(const fs::path& beside) {
        std::string name = (beside / (std::string(kHiddenPrefix) + "XXXXXX")).string();
        if (::mkdtemp(name.data()) == nullptr) {
            return fail("AV Gen can't write in '{}': {}", beside.string(), std::strerror(errno));
        }
        folder_ = name;
        return api::writeFileAtomic(folder_ / kMarkFile, markFor(::getpid()).dump() + "\n");
    }
    [[nodiscard]] const fs::path& folder() const { return folder_; }
    void keep() { folder_.clear(); }

private:
    fs::path folder_;
};

Result<void> renameNew(const fs::path& from, const fs::path& to) {
#ifdef __APPLE__
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) {
        return {};
    }
    if (errno != ENOTSUP && errno != EINVAL) {
        return fail("{}", std::strerror(errno));
    }
#endif
    if (there(to)) { // a disk that cannot say it in one step
        return fail("something is there already");
    }
    std::error_code ec;
    fs::rename(from, to, ec);
    return ec ? Result<void>(fail("{}", ec.message())) : Result<void>{};
}

// ---- no path of this Mac

bool startsAtRoot(std::string_view s) {
    for (const std::string_view root : {"/Users/", "/Volumes/", "/private/", "/var/", "/tmp/", "/home/", "/Library/", "/Applications/", "/opt/"}) {
        if (s.starts_with(root)) {
            return true;
        }
    }
    return false;
}

std::string lastPart(std::string_view path) {
    while (path.ends_with('/')) {
        path.remove_suffix(1);
    }
    return std::string(path.substr(path.rfind('/') + 1));
}

void replaceAll(std::string& text, const std::string& what, const std::string& with) {
    for (auto at = text.find(what); at != std::string::npos; at = text.find(what, at + with.size())) {
        text.replace(at, what.size(), with);
    }
}

void cutPaths(json& value, const fs::path& projectFolder) {
    if (value.is_string()) {
        const std::string& was = value.get_ref<const std::string&>();
        if (std::string now = withoutFullPaths(was, projectFolder); now != was) {
            value = std::move(now);
        }
    } else if (value.is_array()) {
        for (json& item : value) {
            cutPaths(item, projectFolder);
        }
    } else if (value.is_object()) {
        json out = json::object();
        for (auto& [key, item] : value.items()) {
            cutPaths(item, projectFolder);
            out[withoutFullPaths(key, projectFolder)] = std::move(item);
        }
        value = std::move(out);
    }
}

// The texts AV Gen and its agents write. A model's own files are left as they are.
bool isOurText(const fs::path& file) {
    const std::string ext = lower(file.extension().string());
    return ext == ".json" || ext == ".jsonl" || ext == ".wgsl" || ext == ".txt" || ext == ".md" || ext == ".csv";
}

Result<void> cutPathsInFiles(const fs::path& package, const fs::path& projectFolder) {
    for (const fs::path& file : filesUnder(package)) {
        if (!isOurText(file)) {
            continue;
        }
        const std::string was = readAll(file);
        std::string now;
        json doc = lower(file.extension().string()) == ".json" ? json::parse(was, nullptr, false) : json(json::value_t::discarded);
        if (!doc.is_discarded()) {
            const json before = doc;
            cutPaths(doc, projectFolder);
            if (doc == before) {
                continue;
            }
            now = doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
        } else {
            now = withoutFullPaths(was, projectFolder);
        }
        if (now != was) {
            if (auto w = api::writeFileAtomic(file, now); !w) {
                return w;
            }
        }
    }
    return {};
}

// Every {path, size, sha256} of a file in the package says what is there now.
void renewHashes(json& value, const fs::path& folder) {
    if (value.is_object()) {
        const auto path = value.find("path");
        if (path != value.end() && path->is_string() && value.contains("sha256")) {
            const fs::path file = folder / path->get<std::string>();
            if (isFile(file)) {
                if (value.contains("size")) {
                    value["size"] = sizeOf(file);
                }
                if (const auto sha = sha256File(file)) {
                    value["sha256"] = *sha;
                }
            }
        }
    }
    if (value.is_structured()) {
        for (json& item : value) {
            renewHashes(item, folder);
        }
    }
}

// ---- the names behind a model

// The names its source may have, the surest first.
std::string withoutNumber(const std::string& stem) {
    const auto dash = stem.rfind('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 == stem.size() ||
        !std::all_of(stem.begin() + static_cast<std::ptrdiff_t>(dash) + 1, stem.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return {};
    }
    return stem.substr(0, dash);
}

bool isSource(const fs::path& file) {
    const std::string ext = lower(file.extension().string());
    return ext == ".blend" || ext == ".hip" || ext == ".hipnc" || ext == ".hiplc";
}

// `<name>.blend`, and the newest `<name>-N.blend` when it was written later; or the Houdini scene with its script.
std::vector<fs::path> sourcesNamed(const fs::path& projectFolder, const std::string& name) {
    std::vector<fs::path> out;
    std::error_code ec;
    const fs::path blender = projectFolder / "art" / "src" / "blender";
    const fs::path plain = blender / (name + ".blend");
    fs::path newest;
    fs::file_time_type at{};
    for (fs::directory_iterator it(blender, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".blend" && withoutNumber(it->path().stem().string()) == name && isFile(it->path())) {
            std::error_code when;
            const auto written = fs::last_write_time(it->path(), when);
            if (newest.empty() || written > at) {
                newest = it->path();
                at = written;
            }
        }
    }
    if (isFile(plain)) {
        out.push_back(plain);
    }
    if (!newest.empty() && (out.empty() || at > fs::last_write_time(plain, ec))) {
        out.push_back(newest);
    }
    const fs::path houdini = projectFolder / "art" / "src" / "houdini";
    for (const char* ext : {".hipnc", ".hiplc", ".hip"}) {
        if (const fs::path scene = houdini / (name + ext); isFile(scene)) {
            out.push_back(scene);
            if (const fs::path script = houdini / (name + ".py"); isFile(script)) {
                out.push_back(script);
            }
        }
    }
    return out;
}

// ---- credits

struct Credit {
    std::string what; // the file, as the package names it, or what else it is of
    std::vector<std::pair<std::string, std::string>> lines;
    std::string text; // the licence's own
};

void addLines(Credit& credit, const json& source) {
    if (!source.is_object()) {
        return;
    }
    for (const auto& [key, label] : {std::pair{"credit", "Credit"}, {"author", "Author"}, {"licence", "License"}, {"license", "License"},
                                     {"licenceUrl", "License page"}, {"pageUrl", "Page"}, {"url", "Address"}, {"site", "Site"}}) {
        if (const auto it = source.find(key); it != source.end() && it->is_string() && !it->get<std::string>().empty()) {
            const std::pair<std::string, std::string> line{label, it->get<std::string>()};
            if (std::ranges::find(credit.lines, line) == credit.lines.end()) {
                credit.lines.push_back(line);
            }
        }
    }
    if (const auto it = source.find("licenceText"); it != source.end() && it->is_string()) {
        credit.text = it->get<std::string>();
    }
}

bool isLicenceFile(const fs::path& file) {
    const std::string name = lower(file.filename().string());
    return std::ranges::any_of(std::initializer_list<const char*>{"license", "licence", "copying", "credits", "attribution", "notice"},
                               [&](const char* word) { return name.starts_with(word); });
}

// What is known about where the used files came from, as credits.txt, and the licence files that lie beside them.
Result<void> writeCredits(const fs::path& package, const fs::path& projectFolder,
                          const std::vector<std::pair<fs::path, fs::path>>& used) {
    std::vector<Credit> credits;
    std::map<std::string, std::string> nameBySha;
    assets::AssetManifest manifest;
    if (!projectFolder.empty()) {
        if (auto read = assets::readManifest(projectFolder)) {
            manifest = std::move(*read);
        }
    }
    std::set<fs::path> taken;
    std::vector<std::pair<std::string, json>> performances; // asset, its motions
    for (const fs::path& file : projectFolder.empty() ? std::vector<fs::path>{} : filesUnder(projectFolder / "art" / "performances", 3)) {
        if (file.filename() == "published.json") {
            const json doc = readJson(file);
            if (doc.is_object() && doc.contains("asset") && doc["asset"].is_string() && doc.contains("credit")) {
                performances.emplace_back(doc["asset"].get<std::string>(), doc["credit"]);
            }
        }
    }
    for (const auto& [from, to] : used) {
        const std::string name = to.lexically_relative(package).generic_string();
        Credit credit{name, {}, {}};
        if (const auto rel = below(real(from), projectFolder)) {
            if (const auto* entry = manifest.findByPath(rel->generic_string())) {
                addLines(credit, entry->source);
                addLines(credit, entry->extra);
            }
        }
        for (const auto& [asset, motions] : performances) {
            if (isModel(to) && motions.is_array() && (from.stem() == asset || withoutNumber(from.stem().string()) == asset)) {
                for (const json& motion : motions) {
                    addLines(credit, motion);
                }
            }
        }
        if (const auto sha = sha256File(to)) {
            nameBySha.emplace(*sha, name);
        }
        if (!credit.lines.empty() || !credit.text.empty()) {
            credits.push_back(std::move(credit));
        }
        std::error_code ec;
        for (fs::directory_iterator it(from.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
            if (!isLicenceFile(it->path()) || !isFile(it->path()) || sizeOf(it->path()) > (1u << 20) || !taken.insert(it->path()).second) {
                continue;
            }
            const std::string stem = it->path().parent_path().filename().string() + " " + it->path().stem().string();
            fs::path at = package / "licences" / (stem + it->path().extension().string());
            for (int n = 2; there(at); ++n) {
                at = package / "licences" / fmt::format("{} {}{}", stem, n, it->path().extension().string());
            }
            fs::create_directories(at.parent_path(), ec);
            if (auto copied = api::copyFileAtomic(it->path(), at); !copied) {
                return copied;
            }
        }
    }
    // What was fetched for the project says its licence beside it. A picture inside a model cannot be told apart any more, so
    // what matches no file is listed too.
    std::vector<Credit> gathered;
    for (const fs::path& file : projectFolder.empty() ? std::vector<fs::path>{} : filesUnder(projectFolder / "references", 4)) {
        if (!file.filename().string().ends_with(".source.json")) {
            continue;
        }
        const json source = readJson(file);
        if (!source.is_object() || !source.contains("licence") || !source["licence"].is_string() || source["licence"].get<std::string>().empty()) {
            continue;
        }
        const json shas = source.value("sha256", json());
        std::string name;
        for (const json& sha : shas.is_array() ? shas : json::array({shas})) {
            if (sha.is_string() && nameBySha.contains(sha.get<std::string>())) {
                name = nameBySha[sha.get<std::string>()];
            }
        }
        const std::string own = file.filename().string();
        Credit credit{name.empty() ? own.substr(0, own.size() - std::string_view(".source.json").size()) : name, {}, {}};
        addLines(credit, source);
        (name.empty() ? gathered : credits).push_back(std::move(credit));
    }
    if (credits.empty() && gathered.empty()) {
        return {};
    }
    std::string out = "Where the files of this project came from\n";
    const auto put = [&](const std::vector<Credit>& list) {
        for (const Credit& c : list) {
            out += "\n" + c.what + "\n";
            for (const auto& [label, value] : c.lines) {
                out += "  " + label + ": " + value + "\n";
            }
            if (!c.text.empty()) {
                out += "\n" + c.text + "\n";
            }
        }
    };
    put(credits);
    if (!gathered.empty()) {
        out += "\nGathered for this project, and possibly part of its models\n";
        put(gathered);
    }
    return api::writeFileAtomic(package / "credits.txt", out);
}

// The manifest of the files that are in the package, so that their ids and origins stay.
Result<void> writeManifest(const fs::path& package, const fs::path& projectFolder,
                           const std::vector<std::pair<fs::path, fs::path>>& used) {
    assets::AssetManifest was;
    if (!projectFolder.empty()) {
        if (auto read = assets::readManifest(projectFolder)) {
            was = std::move(*read);
        }
    }
    assets::AssetManifest now;
    for (const auto& [from, to] : used) {
        const std::string path = to.lexically_relative(package).generic_string();
        const std::string id = assets::projectAssetIdForManifestPath(path);
        if (id.empty()) {
            continue;
        }
        assets::ManifestEntry entry;
        if (const auto rel = below(real(from), projectFolder)) {
            if (const auto* known = was.findByPath(rel->generic_string())) {
                entry = *known;
            }
        }
        if (entry.type.empty()) {
            const fs::path rel(path);
            entry.type = std::next(rel.begin())->string();
        }
        entry.id = id;
        entry.path = path;
        entry.size = sizeOf(to);
        if (auto sha = sha256File(to)) {
            entry.sha256 = *sha;
        }
        // The file it was exported as is not in here, only its name.
        if (entry.source.is_object() && entry.source.contains("file") && entry.source["file"].is_string()) {
            entry.source["file"] = fs::path(entry.source["file"].get<std::string>()).filename().string();
        }
        now.upsert(std::move(entry));
    }
    std::error_code ec;
    fs::create_directories(package / "assets", ec);
    return api::writeFileAtomic(assets::manifestPath(package), now.toJson().dump(2) + "\n");
}

std::vector<std::string> leftOutOf(const Boxes& boxes) {
    std::vector<std::string> out{"chats with the assistant", "pictures and films made on the way", "notes and review pictures",
                                 "earlier versions, reports and work files", "files the project does not use"};
    if (!boxes.sources) {
        out.push_back("Blender and Houdini source files");
    }
    if (!boxes.videos) {
        out.push_back("finished videos");
    }
    if (!boxes.recordings) {
        out.push_back("live recordings");
    }
    return out;
}

} // namespace

// ---- order and report ------------------------------------------------------------------------------------------------

json Order::toJson() const {
    return json{{"snapshot", snapshot.string()}, {"project", project.string()},   {"target", target.string()},
                {"replace", replace},            {"sources", boxes.sources},      {"videos", boxes.videos},
                {"recordings", boxes.recordings}};
}

Result<Order> Order::fromJson(const json& doc) {
    Order o;
    try {
        o.snapshot = doc.at("snapshot").get<std::string>();
        o.project = doc.at("project").get<std::string>();
        o.target = doc.at("target").get<std::string>();
        o.replace = doc.at("replace").get<bool>();
        o.boxes = {doc.at("sources").get<bool>(), doc.at("videos").get<bool>(), doc.at("recordings").get<bool>()};
    } catch (const json::exception& e) {
        return fail("the export's order cannot be read: {}", e.what());
    }
    return o;
}

json Report::toJson() const {
    return json{{"item", item.string()}, {"bytes", bytes}, {"files", files}, {"leftOut", leftOut}, {"withoutSource", withoutSource}};
}

Report Report::fromJson(const json& doc) {
    Report r;
    r.item = doc.value("item", std::string{});
    r.bytes = doc.value("bytes", std::uint64_t{0});
    r.files = doc.value("files", std::size_t{0});
    r.leftOut = doc.value("leftOut", std::vector<std::string>{});
    r.withoutSource = doc.value("withoutSource", std::vector<std::string>{});
    return r;
}

// ---- places ----------------------------------------------------------------------------------------------------------

std::string placeProblem(const fs::path& target, const fs::path& project) {
    if (!package::isPackage(target) || package::shownName(target).empty()) {
        return "Give the copy a name.";
    }
    std::error_code ec;
    const fs::path place = real(target);
    if (!fs::is_directory(place.parent_path(), ec)) {
        return fmt::format("There is no folder {}.", place.parent_path().string());
    }
    if (::access(place.parent_path().c_str(), W_OK) != 0) {
        return fmt::format("AV Gen can't write in {}. Choose another place.", place.parent_path().string());
    }
    if (!project.empty()) {
        const fs::path own = real(project).parent_path();
        if (place == own) {
            return "That is the project itself. Choose another name or another place.";
        }
        if (below(place, own)) {
            return "That is inside the project. Choose a place outside it.";
        }
        if (below(own, place)) {
            return "The project is inside that item. Choose another name.";
        }
    }
    return {};
}

fs::path freePlace(const fs::path& target) {
    fs::path at = target;
    for (int n = 2; there(at); ++n) {
        at = target.parent_path() / fmt::format("{} {}{}", target.stem().string(), n, package::kExtension);
    }
    return at;
}

fs::path defaultPlace(const fs::path& project) {
    if (project.empty()) {
        return {};
    }
    std::error_code ec;
    const fs::path folder = fs::absolute(project, ec).lexically_normal().parent_path();
    return folder.parent_path() / fmt::format("{} (shared){}", package::shownName(project), package::kExtension);
}

// ---- making it -------------------------------------------------------------------------------------------------------

Result<std::shared_ptr<Scratch>> Scratch::make() {
    std::error_code ec;
    std::string name = (fs::temp_directory_path(ec) / "avgen-export-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) {
        return fail("AV Gen can't write its temporary files: {}", std::strerror(errno));
    }
    return std::make_shared<Scratch>(fs::path(name));
}

Scratch::~Scratch() {
    std::error_code ec;
    fs::remove_all(folder_, ec);
}

namespace {
struct GoBack {
    std::function<void()> go;
    ~GoBack() {
        if (go) go();
    }
};
} // namespace

Result<Order> prepare(Engine& engine, const fs::path& target, const Boxes& boxes, bool replace, const fs::path& scratch) {
    engine.finishSave();
    // ADR-3414: a project that was renamed while it is open is exported from where it is.
    const GoBack followed{engine.followMovedProject()};
    std::error_code ec;
    const std::string name = engine.projectPath().empty() ? "project" : engine.projectPath().stem().string();
    Order order;
    order.snapshot = real(scratch) / (name + ".json");
    order.project = engine.projectPath().empty() ? fs::path() : fs::absolute(engine.projectPath(), ec).lexically_normal();
    order.target = fs::absolute(target, ec).lexically_normal();
    order.replace = replace;
    order.boxes = boxes;
    if (std::string problem = placeProblem(order.target, order.project); !problem.empty()) {
        return fail("{}", problem);
    }
    if (auto w = api::writeFileAtomic(order.snapshot, Engine::snapshotText(engine.recoveryDocument(order.snapshot))); !w) {
        return std::unexpected(w.error());
    }
    return order;
}

json markFor(long pid) { return json{{"format", "avgen-export"}, {"pid", pid}, {"started", startOf(pid)}}; }

std::size_t clearLeftovers(const fs::path& folder) {
    std::vector<fs::path> old;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->path().filename().string().starts_with(kHiddenPrefix) || it->symlink_status(ec).type() != fs::file_type::directory) {
            continue;
        }
        const fs::path mark = it->path() / kMarkFile;
        if (fs::symlink_status(mark, ec).type() != fs::file_type::regular) {
            continue;
        }
        const json doc = readJson(mark);
        if (!doc.is_object() || doc.value("format", json()) != "avgen-export" || !doc.contains("pid") || !doc["pid"].is_number_integer() ||
            !doc.contains("started") || !doc["started"].is_string()) {
            continue;
        }
        const std::string runs = startOf(doc["pid"].get<long>());
        if (!runs.empty() && runs == doc["started"].get<std::string>()) {
            continue; // it is being made
        }
        // It ended with the item it was replacing in its hands: that goes back where it was.
        bool holds = false;
        std::error_code listed;
        for (fs::directory_iterator kept(it->path() / "replaced", listed), last; !listed && kept != last; kept.increment(listed)) {
            holds = !renameNew(kept->path(), folder / kept->path().filename()) || holds;
        }
        if (holds) {
            continue;
        }
        old.push_back(it->path());
    }
    for (const fs::path& gone : old) {
        removeHidden(gone);
    }
    return old.size();
}

std::string withoutFullPaths(std::string text, const fs::path& projectFolder) {
    if (text.find('/') == std::string::npos) {
        return text;
    }
    if (text.starts_with("http://") || text.starts_with("https://")) {
        return text;
    }
    std::vector<std::string> own;
    if (!projectFolder.empty()) {
        own = {projectFolder.string(), real(projectFolder).string()};
        if (own[1].starts_with("/private/")) {
            own.push_back(own[1].substr(std::string_view("/private").size()));
        }
        std::ranges::sort(own, {}, [](const std::string& s) { return -static_cast<std::ptrdiff_t>(s.size()); });
    }
    for (const std::string& folder : own) {
        replaceAll(text, "file://" + folder + "/", "");
        replaceAll(text, folder + "/", "");
    }
    if (startsAtRoot(text) && text.find('\n') == std::string::npos && text.find(": ") == std::string::npos) {
        return lastPart(text);
    }
    // In a sentence a path ends at a space, a quote or a bracket. The parts of a web address are not one.
    static const std::regex path(R"((^|[^A-Za-z0-9_.\-/])(?:file://)?(/(?:Users|Volumes|private|var|tmp|home|Library|Applications|opt)/[^\s"'`<>()\[\]{},;]*))");
    std::string out;
    auto from = text.cbegin();
    for (std::sregex_iterator it(text.cbegin(), text.cend(), path), end; it != end; ++it) {
        out.append(from, it->prefix().second);
        out += (*it)[1].str() + lastPart((*it)[2].str());
        from = it->suffix().first;
    }
    out.append(from, text.cend());
    if (const char* home = std::getenv("HOME"); home != nullptr && std::string_view(home).size() > 1) {
        replaceAll(out, home, "~"); // whatever is left of it, in any spelling around it
    }
    return out;
}

Result<Report> run(const Order& order, const Hooks& hooks) {
    const auto say = [&](double at, const std::string& what) {
        if (hooks.progress) {
            hooks.progress(at, what);
        }
    };
    const auto quit = [&] { return stopped(hooks.stop); };
    const fs::path target = order.target;
    if (std::string problem = placeProblem(target, order.project); !problem.empty()) {
        return fail("{}", problem);
    }
    if (there(target) && !order.replace) {
        return fail("'{}' is there already", target.string());
    }
    // The program's one place for graph files: this may run in a program that has a project open.
    struct GraphPlace {
        fs::path was = graph::sourceDirectory();
        ~GraphPlace() { graph::setSourceDirectory(was); }
    } graphs;
    const std::string name = package::shownName(target);
    const fs::path projectFolder = order.project.empty() ? fs::path() : real(order.project).parent_path();

    clearLeftovers(target.parent_path());
    Hidden hidden;
    if (auto made = hidden.make(real(target).parent_path()); !made) {
        return std::unexpected(made.error());
    }
    const fs::path copy = hidden.folder() / target.filename();
    const fs::path file = copy / (name + ".json");

    say(0.02, "Reading the project");
    std::size_t nodes = 0;
    std::size_t shaders = 0;
    bool audio = false;
    std::vector<std::pair<fs::path, fs::path>> used;
    {
        Engine engine(EngineMode::Offline);
        engine.setLiveControl(false);
        if (auto r = engine.loadProject(order.snapshot); !r) {
            return fail("The project could not be read: {}", r.error().message);
        }
        if (auto r = engine.requireProjectScene(); !r) {
            return fail("The project's scene could not be read: {}", r.error().message);
        }
        if (!order.project.empty() && order.project != order.snapshot) {
            engine.adoptRecovered(order.project);
        }
        if (quit()) {
            return fail("{}", kStopped);
        }
        Engine::SaveAsOptions options;
        options.forSharing = true;
        options.takes = order.boxes.recordings;
        options.copying = [&](std::size_t done, std::size_t all) -> Result<void> {
            say(0.2 + 0.4 * static_cast<double>(done) / static_cast<double>(std::max<std::size_t>(all, 1)),
                fmt::format("Copying file {} of {}", done + 1, all));
            return quit() ? Result<void>(fail("{}", kStopped)) : Result<void>{};
        };
        const auto saved = engine.saveProjectAs(file, options);
        if (quit()) {
            return fail("{}", kStopped);
        }
        if (!saved) {
            return fail("{}", saved.error().message);
        }
        used = saved->files;
        shaders = engine.shaderLayers().layers().size();
        audio = engine.hasAudio();
        nodes = engine.composition() != nullptr ? engine.composition()->nodes().size() : 0;
    }

    Report report;
    report.item = target;
    report.leftOut = leftOutOf(order.boxes);
    say(0.62, "Adding credits and licenses");
    std::vector<std::pair<fs::path, fs::path>> assetsUsed;
    for (const auto& pair : used) {
        if (!below(pair.second, copy / "takes")) {
            assetsUsed.push_back(pair);
        }
    }
    if (auto r = writeCredits(copy, projectFolder, assetsUsed); !r) {
        return std::unexpected(r.error());
    }

    std::vector<std::pair<fs::path, fs::path>> extra;
    if (order.boxes.sources && !projectFolder.empty()) {
        say(0.64, "Looking for the source files");
        std::vector<fs::path> models;
        for (const auto& [from, to] : assetsUsed) {
            if (isModel(to)) {
                models.push_back(from);
            }
        }
        Sources found = findSources(projectFolder, models, hooks.stop);
        report.withoutSource = std::move(found.without);
        for (const fs::path& source : found.files) {
            const auto rel = below(real(source), projectFolder);
            const bool blend = lower(source.extension().string()) == ".blend";
            extra.emplace_back(source, copy / (rel ? *rel : fs::path("art") / "src" / (blend ? "blender" : "houdini") / source.filename()));
        }
    }
    if (order.boxes.videos && !projectFolder.empty()) {
        for (const fs::path& video : finishedVideos(projectFolder)) {
            extra.emplace_back(video, copy / "renders" / video.filename());
        }
    }
    for (std::size_t i = 0; i < extra.size(); ++i) {
        say(0.66 + 0.14 * static_cast<double>(i) / static_cast<double>(extra.size()), fmt::format("Copying {}", extra[i].first.filename().string()));
        if (quit()) {
            return fail("{}", kStopped);
        }
        std::error_code ec;
        fs::create_directories(extra[i].second.parent_path(), ec);
        if (auto r = api::copyFileAtomic(extra[i].first, extra[i].second); !r) {
            return fail("'{}' could not be copied: {}", extra[i].first.filename().string(), r.error().message);
        }
    }

    // What only this project's work needs, and this Mac's paths.
    say(0.8, "Leaving out what is private");
    {
        json doc = readJson(file);
        if (!doc.is_object()) {
            return fail("The copy of the project could not be read back.");
        }
        doc.erase("approved");
        doc.erase("directingEvaluations");
        if (doc.contains("editor") && doc["editor"].is_object()) {
            doc["editor"].erase("draft");
        }
        for (const char* block : {"render", "pathtrace"}) {
            if (doc.contains(block) && doc[block].is_object() && doc[block].contains("path")) {
                doc[block]["path"] = "";
            }
        }
        if (auto w = api::writeFileAtomic(file, doc.dump(2) + "\n"); !w) {
            return std::unexpected(w.error());
        }
        if (auto r = cutPathsInFiles(copy, projectFolder); !r) {
            return std::unexpected(r.error());
        }
        doc = readJson(file);
        renewHashes(doc, copy);
        if (auto w = api::writeFileAtomic(file, doc.dump(2) + "\n"); !w) {
            return std::unexpected(w.error());
        }
        if (auto r = writeManifest(copy, projectFolder, assetsUsed); !r) {
            return std::unexpected(r.error());
        }
        json manifest = readJson(assets::manifestPath(copy));
        cutPaths(manifest, projectFolder);
        if (auto w = api::writeFileAtomic(assets::manifestPath(copy), manifest.dump(2) + "\n"); !w) {
            return std::unexpected(w.error());
        }
    }
    if (quit()) {
        return fail("{}", kStopped);
    }

    say(0.85, "Opening the copy to check it");
    {
        Engine engine(EngineMode::Offline);
        engine.setLiveControl(false);
        if (auto r = engine.loadProject(file); !r) {
            return fail("The copy does not open, so it was not kept: {}", r.error().message);
        }
        if (auto r = engine.requireProjectScene(); !r) {
            return fail("The copy does not open whole, so it was not kept: {}", r.error().message);
        }
        if (const auto& lost = engine.unresolvedReferences(); !lost.empty()) {
            return fail("The copy would be without '{}', so it was not kept.", lost.front().path);
        }
        const std::size_t now = engine.composition() != nullptr ? engine.composition()->nodes().size() : 0;
        if (now != nodes || engine.shaderLayers().layers().size() != shaders || engine.hasAudio() != audio) {
            return fail("The copy does not open as the project does, so it was not kept.");
        }
    }
    // ADR-3500: whoever opens it is told apart from whoever made it. After the proof, which opens it as its maker's.
    {
        json doc = readJson(file);
        doc[arrival::kKey] = arrival::newMark();
        if (auto w = api::writeFileAtomic(file, doc.dump(2) + "\n"); !w) {
            return std::unexpected(w.error());
        }
    }
    if (quit()) {
        return fail("{}", kStopped);
    }
    for (const fs::path& f : filesUnder(copy)) {
        report.bytes += sizeOf(f);
        ++report.files;
    }

    say(kPlacing, "Putting it in place");
    const fs::path aside = hidden.folder() / "replaced" / target.filename();
    const bool replacing = there(target);
    std::error_code ec;
    if (replacing) {
        if (!order.replace) {
            return fail("'{}' appeared while the copy was being made. Nothing was replaced.", target.string());
        }
        fs::create_directories(aside.parent_path(), ec);
        fs::rename(target, aside, ec);
        if (ec) {
            fs::remove(aside.parent_path(), ec);
            return fail("'{}' could not be replaced. It is still as it was.", target.string());
        }
    }
    Result<void> placed = hooks.beforePlaceForTest ? hooks.beforePlaceForTest() : Result<void>{};
    if (placed) {
        placed = renameNew(copy, target);
    }
    if (!placed) {
        if (replacing) {
            if (auto back = renameNew(aside, target); !back) {
                const fs::path kept = aside;
                hidden.keep();
                return fail("The copy could not be put in place ({}), and what was there before could not be put back. It is at '{}'.",
                            placed.error().message, kept.string());
            }
            fs::remove(aside.parent_path(), ec);
            return fail("The copy could not be put in place: {}. What was there before is as it was.", placed.error().message);
        }
        return fail("The copy could not be put in place: {}.", placed.error().message);
    }
    if (replacing) { // the old item is no longer one to put back
        fs::rename(aside.parent_path(), hidden.folder() / "old", ec);
    }
    say(1.0, "Done");
    return report;
}

// ---- the sheet's sizes -----------------------------------------------------------------------------------------------

Used usedFiles(Engine& engine) {
    Used used;
    std::error_code ec;
    const GoBack followed{engine.followMovedProject()}; // ADR-3414: its files are where it is now
    if (!engine.projectPath().empty()) {
        used.project = fs::absolute(engine.projectPath(), ec).lexically_normal();
    }
    const auto add = [&](const fs::path& p) {
        const fs::path at = p.empty() ? p : fs::absolute(p, ec).lexically_normal();
        if (!at.empty() && std::ranges::find(used.files, at) == used.files.end()) {
            used.files.push_back(at);
        }
    };
    for (const fs::path& file : engine.referencedFiles()) {
        add(file);
    }
    for (const auto& stem : engine.stems()) {
        add(stem.source.file);
    }
    if (const scene::Composition* comp = engine.composition()) { // what was added since the scene was saved
        for (const auto& node : comp->nodes()) {
            if (!node->asset.empty()) {
                add(engine.assets().resolve(node->asset));
            }
        }
    }
    return used;
}

std::uint64_t Contents::total(const Boxes& boxes) const {
    std::uint64_t sum = 0;
    for (const Line& line : lines) {
        sum += line.bytes;
    }
    return sum + (boxes.sources ? sources.bytes : 0) + (boxes.videos ? videos.bytes : 0) + (boxes.recordings ? recordings.bytes : 0);
}

Contents measure(const Used& used, const Boxes& boxes, const std::atomic<bool>* stop) {
    Contents out;
    std::set<fs::path> seen;
    std::vector<fs::path> models;
    struct Kind {
        const char* one;
        const char* many;
        std::size_t n = 0;
        std::uint64_t bytes = 0;
    };
    Kind kinds[] = {{"model", "models"}, {"picture", "pictures"}, {"sound file", "sound files"}, {"shader", "shaders"}, {"other file", "other files"}};
    const auto add = [&](const fs::path& file) {
        if (!isFile(file) || !seen.insert(real(file)).second) {
            return;
        }
        const std::string ext = lower(file.extension().string());
        const auto is = [&](std::initializer_list<const char*> list) { return std::ranges::find(list, ext) != list.end(); };
        const int k = isModel(file) ? 0
                      : is({".png", ".jpg", ".jpeg", ".hdr", ".exr", ".ktx2", ".webp", ".tga"}) ? 1
                      : is({".wav", ".mp3", ".flac", ".aif", ".aiff", ".m4a", ".ogg", ".mid", ".midi"}) ? 2
                      : is({".wgsl"}) ? 3 : 4;
        ++kinds[k].n;
        kinds[k].bytes += sizeOf(file);
    };
    Line document{"The project and its scene", 0};
    for (const fs::path& file : used.files) {
        if (stopped(stop)) {
            return out;
        }
        if (file.filename().string().ends_with(".scene.json")) {
            document.bytes += sizeOf(file);
            continue;
        }
        add(file);
        if (isModel(file) && isFile(file)) {
            models.push_back(file);
            if (const auto doc = assets::readGltfDocument(file)) {
                for (const char* list : {"buffers", "images"}) {
                    for (const json& item : doc->value(list, json::array())) {
                        if (item.is_object() && item.contains("uri") && item["uri"].is_string() &&
                            !item["uri"].get<std::string>().starts_with("data:")) {
                            add(file.parent_path() / item["uri"].get<std::string>());
                        }
                    }
                }
            }
        }
    }
    document.bytes += used.project.empty() ? 0 : sizeOf(used.project);
    out.lines.push_back(document);
    for (const Kind& kind : kinds) {
        if (kind.n > 0) {
            out.lines.push_back({count(kind.n, kind.one, kind.many), kind.bytes});
        }
    }
    if (used.project.empty()) {
        return out;
    }
    const fs::path folder = real(used.project).parent_path();
    const auto line = [](const std::vector<fs::path>& files, const char* one, const char* many) {
        Line l;
        if (!files.empty()) {
            l.what = count(files.size(), one, many);
        }
        for (const fs::path& f : files) {
            l.bytes += sizeOf(f);
        }
        return l;
    };
    out.videos = line(finishedVideos(folder), "video", "videos");
    std::error_code ec;
    std::size_t takes = 0;
    for (fs::directory_iterator it(folder / "takes", ec), end; !ec && it != end; it.increment(ec)) {
        if (isFile(it->path() / "take.json")) {
            ++takes;
            for (const fs::path& f : filesUnder(it->path(), 1)) {
                out.recordings.bytes += sizeOf(f);
            }
        }
    }
    if (takes > 0) {
        out.recordings.what = count(takes, "recording", "recordings");
    }
    if (boxes.sources) {
        Sources found = findSources(folder, models, stop);
        out.sources = line(found.files, "source file", "source files");
        out.withoutSource = std::move(found.without);
    }
    return out;
}

Sources findSources(const fs::path& projectFolder, const std::vector<fs::path>& models, const std::atomic<bool>* stop) {
    Sources out;
    assets::AssetManifest manifest;
    if (auto read = assets::readManifest(projectFolder)) {
        manifest = std::move(*read);
    }
    const auto add = [&](const std::vector<fs::path>& files) {
        for (const fs::path& f : files) {
            if (std::ranges::find(out.files, f) == out.files.end()) {
                out.files.push_back(f);
            }
        }
        return !files.empty();
    };
    std::vector<std::pair<fs::path, std::uint64_t>> made; // art/out, listed once
    bool listed = false;
    std::map<fs::path, std::string> hashes;
    const auto hashOf = [&](const fs::path& f) -> const std::string& {
        auto [it, fresh] = hashes.try_emplace(f);
        if (fresh) {
            it->second = sha256File(f).value_or("");
        }
        return it->second;
    };
    for (const fs::path& model : models) {
        if (stopped(stop)) {
            return out;
        }
        const auto rel = below(real(model), real(projectFolder));
        const auto* entry = rel ? manifest.findByPath(rel->generic_string()) : nullptr;
        const json recorded = entry != nullptr && entry->source.is_object() ? entry->source.value("file", json()) : json();
        if (recorded.is_string()) {
            const fs::path given(recorded.get<std::string>());
            const fs::path at = given.is_absolute() ? given : projectFolder / given;
            if (isSource(at) && isFile(at)) {
                std::vector<fs::path> files{at};
                if (const fs::path script = fs::path(at).replace_extension(".py"); lower(at.extension().string()) != ".blend" && isFile(script)) {
                    files.push_back(script);
                }
                add(files);
                continue;
            }
            if (add(sourcesNamed(projectFolder, given.stem().string()))) {
                continue;
            }
        }
        if (!listed) {
            listed = true;
            for (const fs::path& f : filesUnder(projectFolder / "art" / "out")) {
                made.emplace_back(f, sizeOf(f));
            }
        }
        bool found = false;
        const std::uint64_t size = sizeOf(model);
        for (const auto& [f, bytes] : made) {
            if (stopped(stop)) {
                return out;
            }
            if (bytes == size && size > 0 && !hashOf(model).empty() && hashOf(f) == hashOf(model) &&
                add(sourcesNamed(projectFolder, f.stem().string()))) {
                found = true;
                break;
            }
        }
        const std::string stem = model.stem().string();
        found = found || add(sourcesNamed(projectFolder, stem));
        if (const std::string plain = withoutNumber(stem); !found && !plain.empty()) {
            found = add(sourcesNamed(projectFolder, plain));
        }
        if (!found) {
            out.without.push_back(stem);
        }
    }
    return out;
}

// ---- one at a time ---------------------------------------------------------------------------------------------------

Exporter& Exporter::shared() {
    static Exporter one;
    return one;
}

Exporter::~Exporter() { stopAndWait(); }

void Exporter::stopAndWait() {
    stop();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void Exporter::setRunner(Runner runner) {
    const std::lock_guard lock(mutex_);
    runner_ = std::move(runner);
}

Result<std::shared_ptr<Exporter::Turn>> Exporter::take(const fs::path& target, const std::string& who) {
    const std::lock_guard lock(mutex_);
    if (state_.running) {
        return fail("'{}' is being exported now. One copy is made at a time.", state_.target.filename().string());
    }
    stop_ = false;
    State next;
    next.id = state_.id + 1;
    next.running = true;
    next.phase = "Starting";
    next.target = target;
    next.who = who;
    state_ = std::move(next);
    return std::make_shared<Turn>(*this);
}

Exporter::Turn::~Turn() {
    if (!ended_) {
        const std::lock_guard lock(owner_->mutex_);
        owner_->state_.running = false;
    }
}

Result<Report> Exporter::Turn::run(const Order& order, const Progress& progress, const std::function<bool()>& stop) {
    Runner runner;
    {
        const std::lock_guard lock(owner_->mutex_);
        runner = owner_->runner_;
    }
    std::atomic<bool> ended{false};
    std::thread asking;
    if (stop) {
        asking = std::thread([&] {
            while (!ended) {
                if (stop()) {
                    owner_->stop();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
    }
    Hooks hooks;
    hooks.stop = &owner_->stop_;
    hooks.progress = [&](double at, const std::string& what) {
        {
            const std::lock_guard lock(owner_->mutex_);
            owner_->state_.progress = at;
            owner_->state_.phase = what;
        }
        if (progress) {
            progress(at, what);
        }
    };
    Result<Report> done = runner ? runner(order, hooks) : Result<Report>(fail("This program cannot export."));
    ended = true;
    if (asking.joinable()) {
        asking.join();
    }
    const std::lock_guard lock(owner_->mutex_);
    ended_ = true;
    owner_->state_.running = false;
    if (done) {
        owner_->state_.report = *done;
        owner_->state_.progress = 1.0;
    } else if (!owner_->stop_) {
        owner_->state_.error = done.error().message;
        log::warn("export: {}", done.error().message);
    }
    return done;
}

Result<void> Exporter::start(Order order, std::shared_ptr<Scratch> scratch) {
    auto turn = take(order.target, "");
    if (!turn) {
        return std::unexpected(turn.error());
    }
    if (thread_.joinable()) {
        thread_.join(); // the last one: it has ended
    }
    thread_ = std::thread([turn = std::move(*turn), order = std::move(order), scratch = std::move(scratch)]() mutable {
        (void)turn->run(order);
        scratch.reset();
    });
    return {};
}

void Exporter::stop() {
    const std::lock_guard lock(mutex_);
    if (state_.running) {
        stop_ = true;
        state_.stopping = true;
    }
}

State Exporter::state() const {
    const std::lock_guard lock(mutex_);
    return state_;
}

// ---- the second process ----------------------------------------------------------------------------------------------

Exporter::Runner inProcessOf(fs::path program) {
    return [program = std::move(program)](const Order& order, const Hooks& hooks) -> Result<Report> {
        const fs::path file = order.snapshot.parent_path() / "order.json";
        if (auto w = api::writeFileAtomic(file, order.toJson().dump() + "\n"); !w) {
            return std::unexpected(w.error());
        }
        int in[2];  // held open by this process: when it is gone, the export stops
        int out[2]; // progress and the answer, a line each
        if (::pipe(in) != 0) {
            return fail("cannot start the export: {}", std::strerror(errno));
        }
        if (::pipe(out) != 0) {
            ::close(in[0]);
            ::close(in[1]);
            return fail("cannot start the export: {}", std::strerror(errno));
        }
        for (const int fd : {in[0], in[1], out[0], out[1]}) {
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
#endif
        std::string arguments[] = {program.string(), "--export-order", file.string()};
        char* argv[] = {arguments[0].data(), arguments[1].data(), arguments[2].data(), nullptr};
        pid_t pid = 0;
        const int started = ::posix_spawn(&pid, program.c_str(), &actions, &attributes, argv, environ);
        posix_spawnattr_destroy(&attributes);
        posix_spawn_file_actions_destroy(&actions);
        ::close(in[0]);
        ::close(out[1]);
        if (started != 0) {
            ::close(in[1]);
            ::close(out[0]);
            return fail("cannot start the export: {}", std::strerror(started));
        }
        std::optional<Report> report;
        std::string error;
        std::string text;
        bool asked = false;
        bool placing = false; // it is changing places with an old item: never ended by force
        std::chrono::steady_clock::time_point last{};
        for (;;) {
            if (!asked && stopped(hooks.stop)) {
                asked = true;
                last = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                ::close(in[1]); // it tidies up after itself
            }
            if (asked && !placing && std::chrono::steady_clock::now() > last) {
                ::kill(pid, SIGKILL); // this process's own child, still unwaited for: the number is its
                break;
            }
            pollfd ready{out[0], POLLIN, 0};
            if (::poll(&ready, 1, 100) <= 0) {
                continue;
            }
            char buffer[4096];
            const ssize_t got = ::read(out[0], buffer, sizeof buffer);
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                break;
            }
            text.append(buffer, static_cast<std::size_t>(got));
            for (auto end = text.find('\n'); end != std::string::npos; end = text.find('\n')) {
                const json line = json::parse(text.substr(0, end), nullptr, false);
                text.erase(0, end + 1);
                if (!line.is_object()) {
                    continue;
                }
                if (line.contains("report")) {
                    report = Report::fromJson(line["report"]);
                } else if (line.contains("error")) {
                    error = line.value("error", std::string{});
                } else {
                    placing = line.value("progress", 0.0) >= kPlacing;
                    if (!hooks.progress) {
                        continue;
                    }
                    hooks.progress(line.value("progress", 0.0), line.value("phase", std::string{}));
                }
            }
        }
        if (!asked) {
            ::close(in[1]);
        }
        ::close(out[0]);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        clearLeftovers(order.target.parent_path()); // when it was ended before it could tidy up
        if (report) {
            return *report;
        }
        if (stopped(hooks.stop)) {
            return fail("{}", kStopped);
        }
        return fail("{}", error.empty() ? "The export ended unexpectedly. Nothing was written." : error);
    };
}

} // namespace avgen::app::exporting
