#include "app/project_cleanup.hpp"

#include "assets/blend_links.hpp"

#include "core/hash.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <functional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace avgen::app::cleanup {

namespace {

// A Blender file smaller than this holds an empty scene (a run that failed or only looked): never "the newest source".
constexpr std::uint64_t kEmptySource = 256 * 1024;
constexpr std::size_t kPicturesPerRound = 4;

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
std::string lowered(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), lower);
    return out;
}
bool under(std::string_view path, std::string_view folder) { return path.starts_with(folder); }
std::string_view baseOf(std::string_view p) { return p.substr(p.rfind('/') + 1); }
std::string_view dirOf(std::string_view p) {
    const std::size_t at = p.rfind('/');
    return at == std::string_view::npos ? std::string_view{} : p.substr(0, at);
}
std::string_view extensionOf(std::string_view p) {
    const std::string_view b = baseOf(p);
    const std::size_t at = b.rfind('.');
    return at == std::string_view::npos || at == 0 ? std::string_view{} : b.substr(at);
}
std::string_view stemOf(std::string_view p) {
    const std::string_view b = baseOf(p);
    return b.substr(0, b.size() - extensionOf(p).size());
}
bool oneOf(std::string_view x, std::initializer_list<std::string_view> list) {
    return std::find(list.begin(), list.end(), x) != list.end();
}
bool isPicture(std::string_view p) { return oneOf(lowered(extensionOf(p)), {".png", ".jpg", ".jpeg", ".webp", ".exr", ".tif", ".tiff"}); }
bool isFilm(std::string_view p) { return oneOf(lowered(extensionOf(p)), {".mp4", ".mov"}); }
bool isSound(std::string_view p) {
    return oneOf(lowered(extensionOf(p)), {".wav", ".aif", ".aiff", ".caf", ".flac", ".mp3", ".m4a", ".aac", ".ogg", ".opus", ".w64", ".rf64"});
}
bool isModel(std::string_view p) { return oneOf(lowered(extensionOf(p)), {".glb", ".gltf", ".fbx", ".obj", ".usdz"}); }
bool isBlend(std::string_view p) { return oneOf(lowered(extensionOf(p)), {".blend", ".blend1"}); }
bool isText(std::string_view p) {
    return oneOf(lowered(extensionOf(p)), {".py", ".json", ".osl", ".txt", ".md", ".wgsl", ".toml", ".yaml", ".yml", ".csv", ".xml", ".sbs"});
}
bool ascii(std::string_view p) {
    return std::all_of(p.begin(), p.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

constexpr std::array<std::string_view, 48> kExtensions{
    ".png", ".jpg", ".jpeg", ".webp", ".tif", ".tiff", ".exr", ".hdr", ".mp4", ".mov", ".glb", ".gltf", ".bin", ".blend",
    ".blend1", ".npz", ".npy", ".pkl", ".obj", ".fbx", ".abc", ".ply", ".stl", ".usd", ".usda", ".usdc", ".usdz", ".vdb",
    ".hip", ".hiplc", ".hipnc", ".bgeo", ".sbs", ".sbsar", ".spp", ".json", ".wgsl", ".osl", ".py", ".txt", ".md", ".wav",
    ".aif", ".aiff", ".flac", ".mp3", ".mid", ".csv"};
bool knownExtension(std::string_view name) {
    const std::string e = lowered(extensionOf(name));
    return !e.empty() && std::find(kExtensions.begin(), kExtensions.end(), e) != kExtensions.end();
}

bool nameChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
           c == '/' || c == '+' || c == '~' || c == '@' || c == '%' || c == '*' || c == '{' || c == '}' || c == '=' ||
           c == '#' || c == '&' || static_cast<unsigned char>(c) >= 0x80;
}

// `{name:04d}`, `%04d`, `%s` and `<UDIM>` stand for anything.
std::string withPlaceholders(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '{') {
            const std::size_t end = s.find('}', i);
            if (end != std::string_view::npos) {
                out += '*';
                i = end;
                continue;
            }
        }
        if (s[i] == '<' && s.substr(i).starts_with("<UDIM>")) {
            out += '*';
            i += 5;
            continue;
        }
        if (s[i] == '%') {
            std::size_t k = i + 1;
            while (k < s.size() && ((s[k] >= '0' && s[k] <= '9') || s[k] == '.' || s[k] == '-')) {
                ++k;
            }
            if (k < s.size() && oneOf(s.substr(k, 1), {"d", "i", "s", "f", "u"})) {
                out += '*';
                i = k;
                continue;
            }
            // %20 and its like in a URI
            const auto hex = [](char c) {
                return c >= '0' && c <= '9' ? c - '0' : lower(c) >= 'a' && lower(c) <= 'f' ? lower(c) - 'a' + 10 : -1;
            };
            if (i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
                out += static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2]));
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::vector<std::string> partsOf(std::string_view path) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        const std::string_view part = path.substr(at, end - at);
        if (part == ".." && !out.empty() && out.back() != "..") {
            out.pop_back();
        } else if (!part.empty() && part != ".") {
            out.emplace_back(part);
        }
        at = end + 1;
    }
    return out;
}
std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const std::string& p : parts) {
        out += (out.empty() ? "" : "/") + p;
    }
    return out;
}

// Finds the project's files a written name can mean. An exact path (from the project or beside the text that names it)
// means that file; otherwise every file that shares the most trailing parts with it, so a doubt keeps more, never less.
class Names {
public:
    explicit Names(const std::vector<File>& files) {
        for (const File& f : files) {
            const std::string low = lowered(f.path);
            byPath_.emplace(low, f.path);
            byBase_[std::string(baseOf(low))].push_back(f.path);
            deepest_ = std::max(deepest_, static_cast<std::size_t>(std::count(low.begin(), low.end(), '/')));
            for (std::string_view d = dirOf(low); !d.empty(); d = dirOf(d)) {
                folders_[std::string(d)].push_back(f.path);
            }
        }
    }
    struct Hit {
        std::vector<std::string> files;
        bool exact = false;
        std::size_t shared = 0; // trailing parts in common, the file's own name included
    };
    [[nodiscard]] Hit find(std::string_view written, std::string_view beside) const {
        Hit hit;
        const std::string low = lowered(written);
        for (const std::string& full : {std::string(beside) + "/" + low, low}) {
            if (const auto it = byPath_.find(joined(partsOf(lowered(full)))); it != byPath_.end()) {
                hit.files = {it->second};
                hit.exact = true;
                return hit;
            }
        }
        const std::vector<std::string> want = partsOf(low);
        if (want.empty()) {
            return hit;
        }
        const auto same = byBase_.find(want.back());
        if (same == byBase_.end()) {
            return hit;
        }
        for (const std::string& path : same->second) {
            const std::vector<std::string> have = partsOf(lowered(path));
            std::size_t n = 0;
            while (n < want.size() && n < have.size() && want[want.size() - 1 - n] == have[have.size() - 1 - n]) {
                ++n;
            }
            if (n > hit.shared) {
                hit.shared = n;
                hit.files.clear();
            }
            if (n == hit.shared) {
                hit.files.push_back(path);
            }
        }
        // The whole of a project path at the end of a longer one (the folder was moved): as good as exact.
        hit.exact = hit.files.size() == 1 && partsOf(hit.files.front()).size() == hit.shared && hit.shared > 1;
        return hit;
    }
    // Every file whose trailing parts match a pattern's. A pattern of place-holders alone means nothing.
    [[nodiscard]] std::vector<std::string> matching(std::string_view pattern) const {
        const std::vector<std::string> want = partsOf(lowered(pattern));
        std::size_t letters = 0;
        for (const std::string& w : want) {
            const std::string_view stem = &w == &want.back() ? stemOf(w) : std::string_view(w);
            letters += static_cast<std::size_t>(std::count_if(stem.begin(), stem.end(), [](char c) { return c != '*' && c != '.'; }));
        }
        std::vector<std::string> out;
        if (want.empty() || letters < 4) {
            return out;
        }
        for (const auto& [low, path] : byPath_) {
            const std::vector<std::string> have = partsOf(low);
            const std::size_t n = std::min(want.size(), have.size());
            bool all = want.size() <= have.size() || want[want.size() - have.size() - 1].find('*') != std::string::npos ||
                       pattern.starts_with('/') || pattern.starts_with('*');
            for (std::size_t i = 0; all && i < n; ++i) {
                all = globMatch(want[want.size() - 1 - i], have[have.size() - 1 - i]);
            }
            if (all) {
                out.push_back(path);
            }
        }
        return out;
    }
    // The files under a folder written with at least two of its parts, or by the name of a folder directly in one of the
    // folders agents work in.
    [[nodiscard]] std::vector<std::string> inFolder(std::string_view written) const {
        const std::vector<std::string> want = partsOf(lowered(written));
        std::vector<std::string> out;
        if (want.empty()) {
            return out;
        }
        if (want.size() == 1) {
            if (want.front().size() < 4) {
                return out;
            }
            for (const char* parent : {"art/work/", "art/src/", "art/materials/"}) {
                if (const auto it = folders_.find(parent + want.front()); it != folders_.end()) {
                    out.insert(out.end(), it->second.begin(), it->second.end());
                }
            }
            return out;
        }
        // No folder is deeper than the deepest file's, so longer ends of a path are not tried: the work is that of the
        // project's depth, whatever the length of the string. (Three: the longest of the folders named below.)
        const std::size_t most = std::max<std::size_t>(deepest_, 3);
        for (std::size_t from = want.size() > most ? want.size() - most : 0; from + 2 <= want.size(); ++from) {
            ++lookups_;
            const std::string tail = joined({want.begin() + static_cast<std::ptrdiff_t>(from), want.end()});
            // `art/work` itself is every agent's folder: naming it names no file.
            if (oneOf(tail, {"art/work", "art/src", "art/out", "art/preview", "art/materials", "art/src/blender", "assets/models", "renders/checks"})) {
                return out;
            }
            for (const std::string& prefix : {std::string{}, std::string("art/")}) {
                if (const auto it = folders_.find(prefix + tail); it != folders_.end()) {
                    return it->second;
                }
            }
        }
        return out;
    }

    [[nodiscard]] std::size_t folderLookups() const { return lookups_; }

private:
    std::size_t deepest_ = 0;
    mutable std::size_t lookups_ = 0;
    std::map<std::string, std::string> byPath_;
    std::unordered_map<std::string, std::vector<std::string>> byBase_;
    std::unordered_map<std::string, std::vector<std::string>> folders_;
};

// What a script reads rather than renders: arrays, meshes and texture maps.
bool isScriptData(std::string_view p) {
    if (oneOf(lowered(extensionOf(p)), {".npz", ".npy", ".pkl", ".obj"})) {
        return true;
    }
    if (!isPicture(p)) {
        return false;
    }
    const std::string low = lowered(p);
    if (low.find("/maps/") != std::string::npos) {
        return true;
    }
    const std::string stem(stemOf(low));
    const std::size_t at = stem.rfind('_');
    return at != std::string::npos && oneOf(std::string_view(stem).substr(at + 1), {"basecolor", "albedo", "col", "color", "diffuse", "normal", "orm",
                                                                                 "height", "rough", "roughness", "metallic", "metal", "emissive",
                                                                                 "ao", "mask", "masks", "opacity", "disp"});
}

// A script without what it plainly writes: each line up to the call or option that names a file to write.
std::string readPartOf(std::string_view script) {
    std::string out;
    for (std::size_t at = 0; at < script.size();) {
        const std::size_t end = std::min(script.find('\n', at), script.size());
        const std::string_view line = script.substr(at, end - at);
        std::size_t cut = line.size();
        for (const std::string_view write : {"render.filepath", ".save(", "imwrite", "\"-o\"", "'-o'", " -o "}) {
            cut = std::min(cut, line.find(write));
        }
        out += line.substr(0, cut);
        out += '\n';
        at = end + 1;
    }
    return out;
}

// `cc_cave3-12.blend` and `cc_cave3.blend1` are versions of `cc_cave3`.
std::string familyOf(std::string_view path) {
    std::string stem(stemOf(path));
    const std::size_t dash = stem.rfind('-');
    if (dash != std::string::npos && dash > 0 && dash + 1 < stem.size() &&
        std::all_of(stem.begin() + static_cast<std::ptrdiff_t>(dash) + 1, stem.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        stem.erase(dash);
    }
    return std::string(dirOf(path)) + "/" + stem;
}

} // namespace

const char* levelName(Level level) {
    switch (level) {
    case Level::Least: return "least";
    case Level::Balanced: return "balanced";
    case Level::More: return "more";
    }
    return "balanced";
}
std::optional<Level> levelFromName(std::string_view name) {
    for (const Level l : {Level::Least, Level::Balanced, Level::More}) {
        if (name == levelName(l)) {
            return l;
        }
    }
    return std::nullopt;
}
const char* actionName(Action action) {
    return action == Action::Keep ? "keep" : action == Action::Small ? "small" : "go";
}

std::uint64_t Plan::bytesBefore() const {
    std::uint64_t n = 0;
    for (const Item& i : items) {
        n += i.bytes;
    }
    return n;
}
std::uint64_t Plan::bytesAfter() const {
    std::uint64_t n = 0;
    for (const Item& i : items) {
        n += i.action == Action::Keep ? i.bytes : i.action == Action::Small ? std::min(i.bytes, kSmallCopyBytes) : 0;
    }
    return n;
}
const Item* Plan::find(std::string_view path) const {
    const auto it = std::lower_bound(items.begin(), items.end(), path, [](const Item& i, std::string_view p) { return i.path < p; });
    return it != items.end() && it->path == path ? &*it : nullptr;
}

int roundAt(const std::vector<Round>& rounds, std::int64_t seconds) {
    int n = 0;
    for (const Round& r : rounds) {
        if (r.startedAt <= seconds) {
            n = r.n;
        }
    }
    return n;
}

bool globMatch(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

std::vector<std::string> quotedIn(std::string_view text) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char q = text[i];
        if (q != '"' && q != '\'') {
            continue;
        }
        std::string s;
        std::size_t k = i + 1;
        while (k < text.size() && text[k] != q && text[k] != '\n') {
            if (text[k] == '\\' && k + 1 < text.size()) {
                ++k;
                s += text[k] == 'n' || text[k] == 't' ? ' ' : text[k];
            } else {
                s += text[k];
            }
            ++k;
        }
        if (k < text.size() && text[k] == q) {
            if (!s.empty() && !s.starts_with("data:")) { // a data: address holds the file itself, and names none
                out.push_back(std::move(s));
            }
            i = k;
        }
        // An apostrophe that opens nothing: go on from the next character.
    }
    return out;
}

std::vector<std::string> fileNamesIn(std::string_view text) {
    std::vector<std::string> out;
    const auto add = [&](std::string_view s) {
        if (knownExtension(s)) {
            out.push_back(withPlaceholders(s));
        }
    };
    for (std::size_t i = 0; i < text.size();) {
        if (!nameChar(text[i])) {
            ++i;
            continue;
        }
        std::size_t end = i;
        while (end < text.size() && nameChar(text[end])) {
            ++end;
        }
        std::string_view token = text.substr(i, end - i);
        i = end;
        while (!token.empty() && (token.back() == '.' || token.back() == '/')) {
            token.remove_suffix(1); // the end of a sentence
        }
        add(token);
        if (const std::size_t eq = token.rfind('='); eq != std::string_view::npos) {
            add(token.substr(eq + 1));
        }
    }
    for (const std::string& s : quotedIn(text)) {
        add(s);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

namespace {
struct Halt {};
} // namespace

static Plan judgeFiles(const Facts& facts, Level level, const std::function<void()>& tick, std::size_t& lookups);

Plan planCleanup(const Facts& facts, Level level, const std::function<bool()>& stop) {
    std::size_t units = 0;
    const auto tick = [&] {
        if (stop && units++ % 64 == 0 && stop()) {
            throw Halt{};
        }
    };
    std::size_t lookups = 0;
    try {
        Plan plan = judgeFiles(facts, level, tick, lookups);
        plan.folderLookups = lookups;
        return plan;
    } catch (const Halt&) {
        Plan plan;
        plan.level = level;
        plan.refused = "stopped";
        plan.folderLookups = lookups;
        return plan;
    }
}

static Plan judgeFiles(const Facts& facts, Level level, const std::function<void()>& tick, std::size_t& lookups) {
    Plan plan;
    plan.level = level;
    if (!facts.problems.empty()) {
        plan.refused = facts.problems.front();
        return plan;
    }
    if (facts.rounds.empty()) {
        plan.refused = "no round has been made yet";
        return plan;
    }
    const int current = facts.rounds.back().n;
    const std::int64_t currentStart = facts.rounds.back().startedAt;
    int previous = 0;
    for (const Round& r : facts.rounds) {
        if (r.n < current) {
            previous = std::max(previous, r.n);
        }
    }
    plan.round = current;

    std::map<std::string, const File*> files;
    for (const File& f : facts.files) {
        files.emplace(f.path, &f);
    }
    const auto has = [&](const std::string& p) { return files.contains(p); };
    const Names names(facts.files);
    struct Count { // also when planning is stopped in the middle
        const Names& names;
        std::size_t& out;
        ~Count() { out = names.folderLookups(); }
    } counted{names, lookups};

    // ---- who made each file: the newest record its size agrees with
    struct Origin {
        const Made* made = nullptr;
        bool person = false;
        bool changed = false; // recorded, and no longer the recorded size
    };
    std::map<std::string, Origin> origins;
    std::map<std::string, std::vector<std::string>> recordOutputs;
    std::map<std::string, bool> recordByStudio;
    for (const Made& m : facts.made) {
        if (!m.record.empty()) {
            recordOutputs[m.record].push_back(m.path);
            const auto [it, first] = recordByStudio.emplace(m.record, m.byStudio);
            it->second = it->second && m.byStudio;
        }
        const auto f = files.find(m.path);
        if (f == files.end()) {
            continue;
        }
        Origin& o = origins[m.path];
        if (m.bytes != f->second->bytes || m.sha256.empty()) {
            o.changed = o.made == nullptr;
            continue;
        }
        o.changed = false;
        o.person = o.person || !m.byStudio;
        if (o.made == nullptr || std::pair(m.round, m.at) >= std::pair(o.made->round, o.made->at)) {
            // Which kind it is stays with the render's own record when the journal lists the same file too.
            const Made* before = o.made;
            o.made = &m;
            if (before != nullptr && before->sha256 == m.sha256 && m.kind == MadeKind::AgentFile && before->kind != MadeKind::AgentFile) {
                o.made = before;
            }
        }
    }
    const auto roundOf = [&](const std::string& p) {
        const auto o = origins.find(p);
        return o == origins.end() || o->second.made == nullptr ? 0 : o->second.made->round;
    };
    const auto isCurrent = [&](const std::string& p) {
        return roundOf(p) >= current || files.at(p)->modified >= currentStart;
    };

    // ---- what is named
    std::set<std::string> named;  // by a path
    std::set<std::string> hinted; // by its file name alone, which several files may share
    const auto nameAll = [&](std::string_view text, std::string_view beside) {
        for (const std::string& n : fileNamesIn(text)) {
            tick();
            if (n.find('*') != std::string::npos) {
                // A pattern without a folder is what the project calls the frames it renders ("frame_{:06d}.png"), not a set
                // of files anywhere in it: it means those beside the document.
                const bool bare = n.find('/') == std::string::npos;
                for (const std::string& p : names.matching(n)) {
                    if (!bare || dirOf(p) == beside) {
                        named.insert(p);
                    }
                }
                continue;
            }
            const Names::Hit hit = names.find(n, beside);
            (hit.exact || hit.shared > 1 ? named : hinted).insert(hit.files.begin(), hit.files.end());
        }
    };
    for (const Text& d : facts.documents) {
        nameAll(d.text, dirOf(d.path));
        for (const std::string& q : quotedIn(d.text)) {
            tick();
            if (q.find('/') != std::string::npos && !knownExtension(q)) {
                const auto hit = names.inFolder(q); // a folder of frames brought in as footage
                named.insert(hit.begin(), hit.end());
            }
        }
    }
    std::set<std::string> approved;
    for (const std::string& p : facts.approvedPictures) {
        const auto hit = names.find(p, "").files;
        approved.insert(hit.begin(), hit.end());
    }
    for (const std::string& text : facts.approvedTexts) {
        tick();
        for (const std::string& n : fileNamesIn(text)) {
            const auto hit = names.find(n, "").files;
            approved.insert(hit.begin(), hit.end());
        }
        // "as in portal_83s_v2": a picture's name without its extension.
        std::unordered_set<std::string> words;
        std::string word;
        for (const char c : text + " ") {
            if ((lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
                word += lower(c);
            } else {
                if (word.size() >= 4 && word.find_first_of("_-0123456789") != std::string::npos) {
                    words.insert(word);
                }
                word.clear();
            }
        }
        for (const File& f : facts.files) {
            if ((isPicture(f.path) || isFilm(f.path)) && words.contains(lowered(stemOf(f.path)))) {
                approved.insert(f.path);
            }
        }
    }
    std::set<std::string> marked;
    std::map<std::string, std::vector<double>> markedClips; // every marked moment
    for (const Mark& m : facts.marks) {
        tick();
        for (const std::string& p : names.find(m.file, "").files) {
            if (isFilm(p)) {
                const auto o = origins.find(p);
                const double fps = o != origins.end() && o->second.made != nullptr ? o->second.made->fps : 0.0;
                if (m.open) {
                    marked.insert(p);
                } else if (m.clipTime) {
                    markedClips[p].push_back(*m.clipTime);
                } else if (m.frame && fps > 0.0) {
                    markedClips[p].push_back(static_cast<double>(*m.frame) / fps);
                } else {
                    marked.insert(p); // no picture can stand for it: the clip itself stays
                }
                continue;
            }
            marked.insert(p);
            // A note on a folder of frames carries the folder's first frame and the number of the one it was made on.
            const std::size_t digits = stemOf(p).size() - std::min(stemOf(p).size(), stemOf(p).find_last_not_of("0123456789") + 1);
            if (m.frame && digits > 0) {
                const std::string head(stemOf(p).substr(0, stemOf(p).size() - digits));
                const std::string base = std::string(dirOf(p)) + "/" + head;
                const auto at = [&](long long n) { return fmt::format("{}{:0{}d}{}", base, n, digits, extensionOf(p)); };
                const long long first = std::stoll(std::string(stemOf(p).substr(head.size())));
                // Counted from the folder's first frame or from the start of the song: both, when they differ.
                for (const std::string& f : {at(*m.frame), at(first + *m.frame)}) {
                    if (has(f)) {
                        marked.insert(f);
                    }
                }
            }
        }
        // The first frame may itself be gone already (and another folder hold one of its name); the marked one is still named
        // by its number, in the note's own folder.
        if (m.frame) {
            const std::string_view stem = stemOf(m.file);
            const std::size_t cut = stem.find_last_not_of("0123456789") + 1;
            if (cut < stem.size()) {
                long long first = 0;
                std::from_chars(stem.data() + cut, stem.data() + stem.size(), first);
                for (const long long number : {static_cast<long long>(*m.frame), first + static_cast<long long>(*m.frame)}) {
                    const auto hit = names.find(fmt::format("{}/{}{:0{}d}{}", dirOf(m.file), stem.substr(0, cut), number, stem.size() - cut,
                                                            extensionOf(m.file)),
                                                "");
                    if (hit.exact || hit.shared > 1) {
                        marked.insert(hit.files.begin(), hit.files.end());
                    }
                }
            }
        }
    }
    // The scripts of this round and the one before: the files, name patterns and folders they name.
    std::set<std::string> scripted;
    std::set<std::string> sourceData; // and what a source script reads, however old
    for (const Text& s : facts.scripts) {
        tick();
        const auto f = files.find(s.path);
        if (f == files.end()) {
            continue;
        }
        // A script under art/src is a source and stays for good, so what it reads stays with it.
        if (under(s.path, "art/src/")) {
            const auto add = [&](const std::vector<std::string>& hit) {
                for (const std::string& p : hit) {
                    if ((under(p, "art/") || under(p, "assets/")) && isScriptData(p)) {
                        sourceData.insert(p);
                    }
                }
            };
            for (const std::string& n : fileNamesIn(s.text)) {
                tick();
                add(n.find('*') != std::string::npos ? names.matching(n) : names.find(n, dirOf(s.path)).files);
            }
            for (const std::string& q : quotedIn(s.text)) {
                tick();
                if (!knownExtension(q) && q.find('*') == std::string::npos && q.find(' ') == std::string::npos) {
                    add(names.inFolder(q));
                }
            }
            // A picture or a Blender file it names by name or pattern, not by a folder, may be what it starts from.
            for (const std::string& n : fileNamesIn(readPartOf(s.text))) {
                tick();
                for (const std::string& p : n.find('*') != std::string::npos ? names.matching(n) : names.find(n, dirOf(s.path)).files) {
                    if (under(p, "art/") && (isPicture(p) || isBlend(p))) {
                        sourceData.insert(p);
                    }
                }
            }
        }
        const bool now = isCurrent(s.path);
        // A script of the round before keeps its data and models, not its pictures; at the least it keeps nothing.
        if (!now && (level == Level::Least || previous == 0 || roundOf(s.path) != previous)) {
            continue;
        }
        const auto add = [&](const std::vector<std::string>& hit) {
            for (const std::string& p : hit) {
                if ((under(p, "art/") || under(p, "assets/")) && (now || !(isPicture(p) || isFilm(p)))) {
                    scripted.insert(p);
                }
            }
        };
        for (const std::string& n : fileNamesIn(s.text)) {
            tick();
            add(n.find('*') != std::string::npos ? names.matching(n) : names.find(n, dirOf(s.path)).files);
        }
        for (const std::string& q : quotedIn(s.text)) {
            tick();
            if (!knownExtension(q) && q.find('*') == std::string::npos && q.find(' ') == std::string::npos) {
                add(names.inFolder(q));
            }
        }
    }

    // ---- the sources of models
    std::map<std::string, const Import*> imports;
    std::multimap<std::string, std::string> importsBySha;
    for (const Import& a : facts.imports) {
        if (has(a.path)) {
            imports.emplace(a.path, &a);
            importsBySha.emplace(a.sha256, a.path);
        }
    }
    const auto inUse = [&](const std::string& p) { return named.contains(p) || hinted.contains(p) || approved.contains(p); };
    std::map<std::string, std::vector<std::string>> families;
    for (const File& f : facts.files) {
        if (isBlend(f.path)) {
            families[familyOf(f.path)].push_back(f.path);
        }
    }
    // Of a family, the model's own file and the newest that holds something.
    const auto newestReal = [&](const std::string& family) {
        std::string best;
        for (const std::string& p : families[family]) {
            if (files.at(p)->bytes >= kEmptySource && p.ends_with(".blend") && (best.empty() || files.at(p)->modified > files.at(best)->modified)) {
                best = p;
            }
        }
        return best;
    };
    std::map<std::string, std::string> sources; // the source files that stay, and why
    const auto keepFamily = [&](const std::string& family) {
        if (has(family + ".blend")) {
            sources.emplace(family + ".blend", "a model's own source");
        }
        if (const std::string p = newestReal(family); !p.empty()) {
            sources.emplace(p, "the newest source of a model");
        }
    };
    for (const auto& [path, a] : imports) {
        if (inUse(path) || a->round >= std::max(previous, 1)) {
            if (!a->source.empty()) {
                for (const std::string& p : names.find(a->source, "").files) {
                    sources.emplace(p, "the source of a model in the project");
                    if (isBlend(p)) {
                        keepFamily(familyOf(p));
                    }
                }
            }
            const std::string stem = lowered(stemOf(path));
            for (const auto& [family, members] : families) {
                const std::string b = lowered(baseOf(family));
                if (under(family, "art/src/") && (stem == b || stem.starts_with(b + "_"))) {
                    keepFamily(family);
                }
            }
        }
    }
    if (level != Level::Least) {
        for (const auto& [family, members] : families) {
            if (under(family, "art/src/")) {
                keepFamily(family);
            }
        }
    }

    // ---- the pictures and clips kept from earlier rounds
    std::map<std::string, std::string> clips;
    std::map<std::string, std::string> small;
    const auto clipsMadeIn = [&](const std::function<bool(int)>& wanted) {
        std::vector<const Made*> found;
        for (const auto& [p, o] : origins) {
            if (o.made != nullptr && !o.person && o.made->kind == MadeKind::Clip && wanted(o.made->round)) {
                found.push_back(o.made);
            }
        }
        return found;
    };
    // A finished render of this project: at the largest picture size it has two clips of, and as long as the second longest
    // of those (less a tenth), so that neither a long test at a small size nor one unusual render says what full length is.
    std::uint64_t largest = 0;
    std::uint64_t shared = 0;
    double usual = 0.0;
    double longest = 0.0;
    {
        const std::vector<const Made*> all = clipsMadeIn([](int r) { return r > 0; });
        std::map<std::uint64_t, int> sizes;
        for (const Made* m : all) {
            largest = std::max(largest, m->pixels);
            if (++sizes[m->pixels] >= 2) {
                shared = std::max(shared, m->pixels);
            }
        }
        if (shared == 0) {
            shared = largest;
        }
        std::vector<double> lengths;
        for (const Made* m : all) {
            if (m->pixels >= shared) {
                lengths.push_back(m->seconds);
            }
        }
        std::sort(lengths.rbegin(), lengths.rend());
        if (!lengths.empty()) {
            longest = lengths.front();
            usual = lengths.size() > 1 ? lengths[1] : lengths.front();
        }
    }
    const auto finished = [&](const Made* m) { return usual > 0.0 && m->pixels >= shared && m->seconds >= 0.9 * usual; };
    // The most complete first: a finished render before anything else. Then clips within a tenth of the longest are full-length: of those a final goes before a check at
    // the live picture's quality, then the larger picture, then the newest. The short checks follow, the longest first.
    const auto sortClips = [&](std::vector<const Made*>& found) {
        double longest = 0.0;
        for (const Made* m : found) {
            longest = std::max(longest, m->seconds);
        }
        std::sort(found.begin(), found.end(), [&finished, longest](const Made* a, const Made* b) {
            const auto key = [&finished, longest](const Made* m) {
                const bool full = finished(m) || m->seconds >= 0.9 * longest;
                return std::tuple(finished(m), full, full && m->final, full ? m->pixels : 0, full ? 0 : std::llround(m->seconds), m->at, m->path);
            };
            return key(a) > key(b);
        });
    };
    const auto clipsOf = [&](int round, std::size_t most, const std::string& why) {
        std::vector<const Made*> found = clipsMadeIn([&](int r) { return r == round; });
        sortClips(found);
        for (std::size_t i = 0; i < std::min(most, found.size()); ++i) {
            clips.emplace(found[i]->path, why);
        }
    };
    // The best clip of each round before `end`, the best of those first; then the others, when there are too few rounds.
    const auto olderClips = [&](int end, std::size_t most, const std::string& why) {
        std::map<int, std::vector<const Made*>> byRound;
        for (const Made* m : clipsMadeIn([&](int r) { return r > 0 && r < end; })) {
            byRound[m->round].push_back(m);
        }
        std::vector<const Made*> best, rest;
        for (auto& [n, list] : byRound) {
            sortClips(list);
            best.push_back(list.front());
            rest.insert(rest.end(), list.begin() + 1, list.end());
        }
        sortClips(best);
        sortClips(rest);
        best.insert(best.end(), rest.begin(), rest.end());
        std::size_t kept = 0;
        for (const Made* m : best) {
            if (kept < most && clips.emplace(m->path, why).second) {
                ++kept;
            }
        }
    };
    // The newest finished renders of the older rounds, then, when there are too few, the best of each round.
    const auto olderFinished = [&](int end) {
        constexpr std::size_t kMost = 2;
        std::vector<const Made*> found = clipsMadeIn([&](int r) { return r > 0 && r < end; });
        std::erase_if(found, [&](const Made* m) { return !finished(m); });
        sortClips(found);
        for (std::size_t i = 0; i < std::min(kMost, found.size()); ++i) {
            clips.emplace(found[i]->path, "a finished render of an older round");
        }
        return std::min(kMost, found.size());
    };
    // A render far longer than the others is nobody's test: it stays beside them.
    const auto theLongOne = [&] {
        if (usual > 0.0 && longest * 0.9 > usual) {
            for (const Made* m : clipsMadeIn([&](int r) { return r > 0 && r < current; })) {
                if (m->pixels >= shared && m->seconds == longest) {
                    clips.emplace(m->path, "the longest render");
                }
            }
        }
    };
    // A picture that is still there, or whose small copy is: the next clean-up must choose the same ones again.
    const auto shows = [&](const std::string& p) { return has(p) || has(std::string(kSmallCopies) + "/" + smallCopyName(p)); };
    const auto picturesOf = [&](int round) {
        std::vector<std::string> chosen;
        if (const auto it = facts.reviewPictures.find(round); it != facts.reviewPictures.end()) {
            chosen = it->second;
        }
        const bool any = std::any_of(chosen.begin(), chosen.end(), shows);
        if (chosen.empty() || !any) {
            std::vector<const Made*> stills;
            std::set<std::string> taken;
            for (const auto& [p, o] : origins) {
                if (o.made != nullptr && !o.person && o.made->kind == MadeKind::Still && o.made->round == round && under(p, "renders/")) {
                    stills.push_back(o.made);
                    taken.insert(p);
                }
            }
            for (const Made& m : facts.made) {
                if (m.byStudio && m.kind == MadeKind::Still && m.round == round && under(m.path, "renders/") && !has(m.path) && shows(m.path) &&
                    taken.insert(m.path).second) {
                    stills.push_back(&m);
                }
            }
            std::sort(stills.begin(), stills.end(), [](const Made* a, const Made* b) { return std::pair(a->at, a->path) > std::pair(b->at, b->path); });
            for (const Made* m : stills) {
                chosen.push_back(m->path);
            }
        }
        for (std::size_t i = 0; i < std::min(kPicturesPerRound, chosen.size()); ++i) {
            small.emplace(chosen[i], fmt::format("a picture of round {}", round));
        }
    };
    int fullFrom = current;
    if (level == Level::More) {
        std::vector<int> ns;
        for (const Round& r : facts.rounds) {
            ns.push_back(r.n);
        }
        fullFrom = ns.size() >= 3 ? ns[ns.size() - 3] : ns.front();
        olderFinished(previous);
        theLongOne();
        for (const int n : ns) {
            if (n < fullFrom) {
                clipsOf(n, 2, fmt::format("a clip of round {}", n));
            }
            if (n < current) {
                picturesOf(n); // of a round kept in full too: a lower level may have left only its small copies
            }
        }
    } else {
        if (previous > 0) {
            clipsOf(previous, 1, "the clip of the previous round");
            picturesOf(previous);
        }
        if (level == Level::Balanced) {
            theLongOne();
            olderClips(previous, 2 - olderFinished(previous), "a clip of an older round");
            int older = 0;
            for (const Round& r : facts.rounds) {
                if (r.n < previous) {
                    older = r.n;
                }
            }
            if (older > 0) {
                picturesOf(older);
            }
        }
    }

    // ---- the verdicts, except what depends on another file staying
    std::unordered_set<std::string> renderStems;
    for (const Made& m : facts.made) {
        if (m.kind != MadeKind::Crop) {
            renderStems.insert(lowered(stemOf(m.path)));
        }
    }
    std::map<std::string, Item> items;
    std::vector<std::string> models; // decided last, together with their twins
    const auto put = [&](const File& f, Action a, std::string why) {
        Item i;
        i.path = f.path;
        i.bytes = f.bytes;
        i.modified = f.modified;
        i.action = a;
        i.reason = std::move(why);
        if (const auto o = origins.find(f.path); o != origins.end() && o->second.made != nullptr) {
            i.sha256 = o->second.made->sha256;
        }
        items.insert_or_assign(f.path, std::move(i));
    };
    const auto keep = [&](const File& f, std::string why) { put(f, Action::Keep, std::move(why)); };

    // A first pass finds what may go; the links of every source that stays then take files back.
    const auto judge = [&](const File& f) {
        const std::string& p = f.path;
        if (under(p, std::string(kSmallCopies) + "/pic-")) {
            if (marked.contains(p) || approved.contains(p)) {
                return keep(f, marked.contains(p) ? "marked by the person" : "approved"); // on the small copy itself
            }
            const bool wanted = std::any_of(small.begin(), small.end(), [&](const auto& s) { return smallCopyName(s.first) == baseOf(p); });
            return wanted ? keep(f, "a small copy of an older picture") : put(f, Action::Go, "a small copy from an older round");
        }
        if (!under(p, "art/") && !under(p, "renders/") && !under(p, "assets/")) {
            return keep(f, "not in a folder Studio builds or renders in");
        }
        if (!f.plain) {
            return keep(f, "a link, or a file with a second name");
        }
        if (!ascii(p)) {
            return keep(f, "a name Studio does not write");
        }
        if (isSound(p)) {
            return keep(f, "a sound");
        }
        if (under(p, "art/performances/")) {
            return keep(f, "a performance take"); // never written over, and publishing reads the published ones again
        }
        if (approved.contains(p)) {
            return keep(f, "approved");
        }
        if (marked.contains(p)) {
            return keep(f, "marked by the person");
        }
        if (named.contains(p)) {
            return keep(f, "named by the project");
        }
        if (recordOutputs.contains(p)) {
            return; // with its render, below
        }
        const auto asset = imports.find(p);
        const auto origin = origins.find(p);
        const bool certain = origin != origins.end() && origin->second.made != nullptr && !origin->second.person;
        if (hinted.contains(p) && !(certain && under(p, "art/out/"))) {
            return keep(f, "named by the project");
        }
        if (under(p, "assets/")) {
            if (markedClips.contains(p)) {
                return keep(f, "marked by the person");
            }
            if (asset == imports.end() || !asset->second->byStudio || asset->second->sha256.empty()) {
                return keep(f, "no record that Studio brought it in");
            }
            if (isCurrent(p) || asset->second->round == 0 || asset->second->round >= previous) {
                return keep(f, "brought in lately");
            }
            models.push_back(p);
            return;
        }
        if (isCurrent(p)) {
            return keep(f, "the current round");
        }
        if (origin == origins.end()) {
            // The reviewer's cut-outs from before they were recorded: that one folder, and only the tool's own names.
            constexpr std::string_view kCrops = "renders/visual-review/crops";
            const std::string_view stem = stemOf(p);
            const std::size_t dash = stem.rfind('-');
            if (dirOf(p) == kCrops && p.ends_with(".png") && dash != std::string_view::npos && dash > 0 && dash + 1 < stem.size() &&
                stem.find_first_not_of("0123456789", dash + 1) == std::string_view::npos && renderStems.contains(lowered(stem.substr(0, dash)))) {
                return put(f, Action::Go, "a cut-out made for a review");
            }
            return keep(f, "no record of who made it");
        }
        if (origin->second.changed) {
            return keep(f, "changed since it was made");
        }
        if (!certain) {
            return keep(f, "made by a person, or a render of a take");
        }
        const Made& made = *origin->second.made;
        if (made.round <= 0) {
            return keep(f, "made before the first round");
        }
        if (made.kind == MadeKind::Frame) {
            return put(f, Action::Go, "a frame of a motion check");
        }
        if (made.kind == MadeKind::Crop) {
            return put(f, Action::Go, "a cut-out made for a review");
        }
        const bool shown = (isPicture(p) || isFilm(p)) && !under(p, "art/work/") && !under(p, "art/src/") && !under(p, "art/materials/");
        if (shown && made.round >= fullFrom) {
            return keep(f, fmt::format("a picture or clip of round {}", made.round));
        }
        if (const auto c = clips.find(p); c != clips.end()) {
            return keep(f, c->second);
        }
        if (const auto s = small.find(p); s != small.end()) {
            return put(f, Action::Small, s->second);
        }
        if (const auto c = markedClips.find(p); c != markedClips.end()) {
            put(f, Action::Go, "an older clip; the marked moments stay as pictures");
            items.at(p).clipFrames = c->second;
            return;
        }
        if (const auto s = sources.find(p); s != sources.end()) {
            return keep(f, s->second);
        }
        if (isText(p)) {
            return keep(f, "a script, recipe or notes");
        }
        if (sourceData.contains(p)) {
            return keep(f, "read by a source script");
        }
        if (scripted.contains(p)) {
            return keep(f, "named by a script of the last two rounds");
        }
        if (under(p, "art/src/") && !isBlend(p) && !isPicture(p)) {
            return keep(f, "a source");
        }
        if (under(p, "art/materials/") && level != Level::Least) {
            return keep(f, "a material");
        }
        if (under(p, "art/out/")) {
            models.push_back(p);
            return;
        }
        if (made.round == previous && level != Level::Least && under(p, "art/") && !isPicture(p) && !isFilm(p)) {
            return keep(f, "working data of the previous round");
        }
        put(f, Action::Go, isBlend(p) ? "an older version of a model's source" : isPicture(p) || isFilm(p) ? "a picture or clip of an older round" : "working data of an older round");
    };
    for (const File& f : facts.files) {
        tick();
        judge(f);
    }

    // What a source that stays links to, stays, and so on through the sources it links to.
    const auto stays = [&](const std::string& p) {
        const auto i = items.find(p);
        return i != items.end() && i->second.action == Action::Keep;
    };
    std::vector<std::string> open;
    std::unordered_set<std::string> seen;
    std::set<std::string> linked;
    bool blind = false;
    const auto follow = [&] {
        while (!open.empty()) {
            tick();
            const std::string p = open.back();
            open.pop_back();
            if (!seen.insert(p).second) {
                continue;
            }
            const auto l = facts.links.find(p);
            if (l == facts.links.end()) {
                if (facts.unreadableSources.contains(p)) {
                    blind = true;
                } else if (isBlend(p)) {
                    plan.unread.push_back(p);
                }
                continue;
            }
            for (const std::string& n : l->second) {
                if (n.starts_with(assets::kBlendThing)) {
                    continue; // what is in it, not a file
                }
                const std::string_view clean = std::string_view(n).starts_with("//") ? std::string_view(n).substr(2) : std::string_view(n);
                const std::string w = withPlaceholders(clean);
                const bool pattern = w.find('*') != std::string::npos;
                // In a working file's JSON a pattern without a folder is the name of what is rendered beside it, as in a
                // document; a source's recipe or Blender file means what it says.
                const bool beside = pattern && w.find('/') == std::string::npos && !isBlend(p) && !under(p, "art/src/");
                tick();
                for (const std::string& q : pattern ? names.matching(w) : names.find(w, dirOf(p)).files) {
                    if (q == p || (beside && dirOf(q) != dirOf(p))) {
                        continue;
                    }
                    linked.insert(q);
                    if (const auto i = items.find(q); i != items.end() && i->second.action != Action::Keep && !under(q, ".avgen/")) {
                        i->second.action = Action::Keep;
                        i->second.reason = fmt::format("used by {}", baseOf(p));
                        i->second.clipFrames.clear();
                    }
                    open.push_back(q);
                }
            }
        }
    };
    for (const auto& [p, i] : items) {
        if (i.action == Action::Keep && (isBlend(p) || facts.links.contains(p))) {
            open.push_back(p);
        }
    }
    follow();
    std::sort(plan.unread.begin(), plan.unread.end());

    // Models nobody uses. A copy in art/out goes when its twin in assets stays; both go only when their Blender source stays.
    const auto sourceOf = [&](const std::string& path, const std::string& written) -> std::string {
        std::vector<std::string> tries;
        for (const std::string& s : written.empty() ? std::vector<std::string>{} : names.find(written, "").files) {
            if (isBlend(s)) {
                tries.push_back(familyOf(s));
            }
        }
        if (written.empty()) {
            tries.push_back("art/src/blender/" + std::string(stemOf(path)));
        }
        for (const std::string& family : tries) {
            // The model must be in it by its name: a source worked on since may hold something else.
            const std::string s = newestReal(family);
            const auto holds = facts.links.find(s);
            const std::string thing = lowered(stemOf(path));
            if (!s.empty() && stays(s) && holds != facts.links.end() &&
                std::ranges::any_of(holds->second, [&](const std::string& n) {
                    return n.starts_with(assets::kBlendThing) && lowered(std::string_view(n).substr(assets::kBlendThing.size())) == thing;
                })) {
                return s;
            }
        }
        return {};
    };
    const std::set<std::string> judged(models.begin(), models.end());
    const auto unused = [&](const std::string& p) { return judged.contains(p) && !scripted.contains(p) && !linked.contains(p); };
    tick();
    const auto remove = [&](const std::string& p, std::string why, std::vector<std::string> needs, std::string twin = {}) {
        put(*files.at(p), Action::Go, std::move(why));
        Item& i = items.at(p);
        i.needs = std::move(needs);
        i.twinSha256 = std::move(twin);
    };
    for (const std::string& p : models) { // the ones in assets first: a copy's fate depends on them
        if (!under(p, "assets/")) {
            continue;
        }
        const Import& a = *imports.at(p);
        const std::string source = unused(p) ? sourceOf(p, a.source) : std::string{};
        if (!unused(p)) {
            keep(*files.at(p), scripted.contains(p) ? "named by a script of the last two rounds" : "used by a source that stays");
        } else if (source.empty()) {
            keep(*files.at(p), "the only copy of a model with no source");
        } else {
            remove(p, "a model nothing uses; its Blender source stays", {source});
            items.at(p).sha256 = a.sha256;
        }
    }
    for (const std::string& p : models) {
        if (under(p, "assets/")) {
            continue;
        }
        const Made& made = *origins.at(p).made;
        std::string twin, gone;
        const auto [from, to] = importsBySha.equal_range(made.sha256);
        for (auto t = from; t != to; ++t) {
            (stays(t->second) ? twin : gone) = t->second;
        }
        const std::string source = sourceOf(p, gone.empty() ? std::string{} : imports.at(gone)->source);
        if (linked.contains(p)) {
            keep(*files.at(p), "used by a source that stays");
        } else if (hinted.contains(p) && twin.empty()) {
            keep(*files.at(p), "named by the project");
        } else if (!twin.empty()) {
            remove(p, "a copy of a file in assets", {twin}, made.sha256);
        } else if (!gone.empty() && !source.empty()) {
            remove(p, "a model nothing uses; its Blender source stays", {source});
        } else if (made.round == previous && level != Level::Least) {
            keep(*files.at(p), "working data of the previous round");
        } else if (!source.empty() && isModel(p)) {
            remove(p, "a model nothing uses; its Blender source stays", {source});
        } else if (isPicture(p)) {
            put(*files.at(p), Action::Go, "a picture or clip of an older round");
        } else {
            keep(*files.at(p), "the only copy of a model with no source");
        }
    }

    if (blind) {
        for (auto& [p, i] : items) {
            if (i.action != Action::Keep && (under(p, "art/") || under(p, "assets/"))) {
                keep(*files.at(p), "a source that stays could not be read");
            }
        }
    }

    // A render's record stays as long as anything it made does, or a picture of a marked moment: only the record says what
    // that picture shows, and the results are listed by their records.
    const auto momentKept = [&](const std::string& clip) {
        const std::string first = std::string(kSmallCopies) + "/" + assets::markedCopyStem(clip);
        const auto f = files.lower_bound(first);
        return f != files.end() && f->first.starts_with(first);
    };
    for (const auto& [record, outputs] : recordOutputs) {
        const auto f = files.find(record);
        if (f == files.end() || items.contains(record)) {
            continue;
        }
        const bool any = !recordByStudio.at(record) || isCurrent(record) || std::any_of(outputs.begin(), outputs.end(), [&](const std::string& o) {
            const auto i = items.find(o);
            return small.contains(o) || momentKept(o) || (i != items.end() && (i->second.action != Action::Go || !i->second.clipFrames.empty()));
        });
        put(*f->second, any ? Action::Keep : Action::Go, any ? "the record of a render that stays" : "the record of a render that goes");
        if (!any) {
            items.at(record).after = outputs;
        }
    }
    for (auto& [p, i] : items) {
        plan.items.push_back(std::move(i));
    }
    return plan;
}

} // namespace avgen::app::cleanup
