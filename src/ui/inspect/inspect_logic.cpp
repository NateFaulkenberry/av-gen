#include "ui/inspect/inspect_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <system_error>

namespace avgen::ui::inspect {

using nlohmann::json;

namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);

std::string str(const json& j, const char* key) {
    if (j.is_object()) {
        if (auto it = j.find(key); it != j.end() && it->is_string()) {
            return it->get<std::string>();
        }
    }
    return {};
}

template <typename T>
std::optional<T> num(const json& j, const char* key) {
    if (j.is_object()) {
        if (auto it = j.find(key); it != j.end() && it->is_number()) {
            return it->get<T>();
        }
    }
    return std::nullopt;
}

bool boolean(const json& j, const char* key, bool fallback) {
    if (j.is_object()) {
        if (auto it = j.find(key); it != j.end() && it->is_boolean()) {
            return it->get<bool>();
        }
    }
    return fallback;
}

std::optional<std::vector<double>> numbers(const json& j, const char* key) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto it = j.find(key);
    if (it == j.end()) {
        return std::nullopt;
    }
    std::vector<double> out;
    if (it->is_array()) {
        for (const json& v : *it) {
            if (v.is_number()) {
                out.push_back(v.get<double>());
            }
        }
    } else if (it->is_number()) {
        out.push_back(it->get<double>());
    } else {
        return std::nullopt;
    }
    return out;
}

const json& arrayAt(const json& j, const char* key) {
    static const json kEmpty = json::array();
    if (j.is_object()) {
        if (auto it = j.find(key); it != j.end() && it->is_array()) {
            return *it;
        }
    }
    return kEmpty;
}

std::string valueText(const json& v) {
    if (v.is_number_float()) {
        return fmt::format("{:.3g}", v.get<double>());
    }
    if (v.is_array()) {
        std::string out;
        for (const json& x : v) {
            if (!out.empty()) {
                out += ", ";
            }
            out += valueText(x);
        }
        return out;
    }
    if (v.is_string()) {
        return v.get<std::string>();
    }
    return v.dump();
}

} // namespace

// ---- the outline -------------------------------------------------------------------------------------------------

SceneSummary parseSummary(const json& result) {
    SceneSummary s;
    for (const json& n : arrayAt(result, "nodes")) {
        NodeRow row;
        row.name = str(n, "name");
        if (row.name.empty()) {
            continue;
        }
        row.kind = str(n, "kind");
        row.parent = str(n, "parent");
        row.visible = boolean(n, "visible", true);
        s.nodes.push_back(std::move(row));
    }
    s.environmentMapLoaded = boolean(result, "environmentMapLoaded", false);
    return s;
}

bool containsNoCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != haystack.end();
}

void OutlineTree::build(std::vector<NodeRow> nodes) {
    nodes_ = std::move(nodes);
    index_.clear();
    index_.reserve(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        index_.emplace(nodes_[i].name, i); // the first of a duplicate name wins, as Composition::findNode does
    }
    parentOf_.assign(nodes_.size(), kNone);
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (nodes_[i].parent.empty()) {
            continue;
        }
        if (auto it = index_.find(nodes_[i].parent); it != index_.end() && it->second != i) {
            parentOf_[i] = it->second;
        }
    }
    // A cycle (a hand-edited file) would hide its members from every root: walk each chain, bounded by the node
    // count, and cut the link that closes a loop so the node shows as a root.
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        std::size_t at = parentOf_[i];
        std::size_t steps = 0;
        while (at != kNone && steps <= nodes_.size()) {
            if (at == i) {
                parentOf_[i] = kNone;
                break;
            }
            at = parentOf_[at];
            ++steps;
        }
    }
    roots_.clear();
    children_.assign(nodes_.size(), {});
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (parentOf_[i] == kNone) {
            roots_.push_back(i);
        } else {
            children_[parentOf_[i]].push_back(i);
        }
    }
}

std::optional<std::size_t> OutlineTree::find(std::string_view name) const {
    if (auto it = index_.find(std::string(name)); it != index_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<std::size_t> OutlineTree::ancestors(std::size_t i) const {
    std::vector<std::size_t> out;
    std::size_t at = i < parentOf_.size() ? parentOf_[i] : kNone;
    while (at != kNone && out.size() <= nodes_.size()) {
        out.push_back(at);
        at = parentOf_[at];
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string OutlineTree::breadcrumb(std::size_t i) const {
    std::string out;
    for (std::size_t a : ancestors(i)) {
        if (!out.empty()) {
            out += " > ";
        }
        out += nodes_[a].name;
    }
    return out;
}

std::vector<std::pair<std::string, std::size_t>> OutlineTree::kindCounts() const {
    std::map<std::string, std::size_t> counts;
    for (const NodeRow& n : nodes_) {
        ++counts[n.kind];
    }
    return {counts.begin(), counts.end()};
}

std::vector<OutlineTree::Row> OutlineTree::rows(const OutlineView& view) const {
    std::vector<Row> out;
    const bool filtered = !view.search.empty() || !view.kinds.empty();
    if (filtered) {
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (!view.kinds.empty() && !view.kinds.contains(nodes_[i].kind)) {
                continue;
            }
            if (!containsNoCase(nodes_[i].name, view.search)) {
                continue;
            }
            Row r;
            r.node = i;
            r.childCount = children_[i].size();
            out.push_back(r);
        }
        return out;
    }
    if (!view.rootsOpen) {
        return out;
    }
    // Depth first, iteratively (a deep chain must not blow the stack). Each frame is (parent, next child index).
    struct Frame {
        std::size_t parent; // kNone: the roots
        std::size_t next;
        std::size_t limit;
        int depth;
    };
    std::vector<Frame> stack;
    stack.push_back({kNone, 0, roots_.size(), 0});
    while (!stack.empty()) {
        Frame& f = stack.back();
        const std::vector<std::size_t>& list = f.parent == kNone ? roots_ : children_[f.parent];
        if (f.next >= f.limit) {
            if (f.parent != kNone && f.limit < list.size()) {
                Row more;
                more.type = Row::Type::More;
                more.node = f.parent;
                more.depth = f.depth;
                more.remaining = list.size() - f.limit;
                out.push_back(more);
            }
            stack.pop_back();
            continue;
        }
        const std::size_t i = list[f.next++];
        const int depth = f.depth;
        Row r;
        r.node = i;
        r.depth = depth;
        r.childCount = children_[i].size();
        r.open = r.childCount > 0 && view.open.contains(nodes_[i].name);
        out.push_back(r);
        if (r.open) {
            std::size_t limit = r.childCount;
            if (r.childCount > kLazyChildren) {
                const auto it = view.shown.find(nodes_[i].name);
                limit = std::min(r.childCount, it != view.shown.end() ? std::max(it->second, kLazyChildren)
                                                                      : kLazyChildren);
            }
            stack.push_back({i, 0, limit, depth + 1}); // `f` may dangle after this push; it is not used again
        }
    }
    return out;
}

void OutlineTree::reveal(std::string_view name, OutlineView& view) const {
    const auto i = find(name);
    if (!i) {
        return;
    }
    view.rootsOpen = true;
    std::size_t child = *i;
    const std::vector<std::size_t> chain = ancestors(*i);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const NodeRow& parent = nodes_[*it];
        view.open.insert(parent.name);
        const std::vector<std::size_t>& kids = children_[*it];
        if (kids.size() > kLazyChildren) {
            const auto pos = static_cast<std::size_t>(std::find(kids.begin(), kids.end(), child) - kids.begin());
            std::size_t& shown = view.shown[parent.name];
            shown = std::max({shown, kLazyChildren, pos + 1});
        }
        child = *it;
    }
}

// ---- the inspector -----------------------------------------------------------------------------------------------

NodeFacts parseNodeFacts(const json& result) {
    NodeFacts f;
    f.name = str(result, "name");
    f.kind = str(result, "kind");
    f.parent = str(result, "parent");
    f.visible = boolean(result, "visible", true);
    f.position = numbers(result, "position");
    f.rotationDegrees = numbers(result, "rotationDegrees");
    f.scale = numbers(result, "scale");
    f.emissiveBoost = num<double>(result, "emissiveBoost");
    f.roughnessScale = num<double>(result, "roughnessScale");
    f.asset = str(result, "asset");
    if (auto parts = num<std::size_t>(result, "materialParts")) {
        f.materialParts = parts;
    }
    f.parameterCount = arrayAt(result, "parameters").size();
    return f;
}

std::string vectorText(const std::vector<double>& v) {
    std::string out;
    for (double x : v) {
        if (!out.empty()) {
            out += ", ";
        }
        out += fmt::format("{:.2f}", x);
    }
    return out;
}

std::vector<DrivenBy> drivenBy(const json& modulationList, std::string_view prefix) {
    std::vector<DrivenBy> out;
    for (const json& r : arrayAt(modulationList, "routes")) {
        const std::string target = str(r, "target");
        if (!target.starts_with(prefix)) {
            continue;
        }
        DrivenBy d;
        d.source = str(r, "source");
        d.target = target;
        d.op = str(r, "op");
        d.amount = num<double>(r, "amount").value_or(0.0);
        d.bound = boolean(r, "bound", true);
        d.enabled = boolean(r, "enabled", true);
        out.push_back(std::move(d));
    }
    return out;
}

MaterialFacts parseMaterials(const json& result) {
    MaterialFacts m;
    m.matched = num<std::size_t>(result, "matched").value_or(0);
    for (const json& p : arrayAt(result, "materials")) {
        MaterialRow row;
        row.path = str(p, "path");
        if (p.is_object()) {
            if (auto it = p.find("value"); it != p.end()) {
                row.value = valueText(*it);
            } else if (auto base = p.find("base"); base != p.end()) {
                row.value = valueText(*base);
            }
        }
        m.rows.push_back(std::move(row));
    }
    return m;
}

ProbeFacts parseProbe(const json& result) {
    ProbeFacts p;
    if (!result.is_object() || !result.contains("node") || !result["node"].is_object()) {
        return p;
    }
    const json& n = result["node"];
    p.known = true;
    p.onScreen = boolean(n, "onScreen", false);
    p.why = str(n, "why");
    p.rectangleFrom = str(n, "rectangleFrom");
    p.heightFraction = num<float>(n, "heightFraction").value_or(0.0f);
    if (auto it = n.find("frame"); it != n.end() && it->is_object()) {
        p.left = num<float>(*it, "left").value_or(0.0f);
        p.top = num<float>(*it, "top").value_or(0.0f);
        p.right = num<float>(*it, "right").value_or(0.0f);
        p.bottom = num<float>(*it, "bottom").value_or(0.0f);
    }
    return p;
}

// ---- assets ------------------------------------------------------------------------------------------------------

AssetList parseAssetList(const json& result) {
    AssetList list;
    for (const json& a : arrayAt(result, "assets")) {
        AssetRow row;
        row.id = str(a, "id");
        row.name = str(a, "name");
        row.type = str(a, "type");
        row.source = str(a, "source");
        row.path = str(a, "path");
        if (a.is_object()) {
            if (a.contains("scope") && a["scope"].is_string()) row.scope = a["scope"].get<std::string>();
            if (a.contains("present") && a["present"].is_boolean()) row.present = a["present"].get<bool>();
            if (a.contains("bytes") && a["bytes"].is_number_unsigned()) row.bytes = a["bytes"].get<std::uint64_t>();
            if (a.contains("sha256") && a["sha256"].is_string()) row.sha256 = a["sha256"].get<std::string>();
        }
        list.rows.push_back(std::move(row));
    }
    return list;
}

std::vector<AssetRow> listReferences(const std::filesystem::path& projectFolder, std::size_t limit) {
    namespace fs = std::filesystem;
    std::vector<AssetRow> rows;
    if (projectFolder.empty()) {
        return rows;
    }
    const fs::path dir = projectFolder / "references";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return rows;
    }
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        const fs::path rel = it->path().lexically_relative(dir);
        bool hidden = false;
        for (const fs::path& part : rel) {
            hidden = hidden || (!part.empty() && part.string().front() == '.');
        }
        std::error_code fileEc;
        if (hidden || !it->is_regular_file(fileEc)) {
            continue;
        }
        AssetRow row;
        row.id = it->path().string();
        row.path = row.id;
        row.name = rel.generic_string();
        row.type = "reference";
        row.source = "project";
        row.present = true;
        const auto size = it->file_size(fileEc);
        if (!fileEc) {
            row.bytes = static_cast<std::uint64_t>(size);
        }
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(), [](const AssetRow& a, const AssetRow& b) { return a.name < b.name; });
    if (rows.size() > limit) {
        rows.resize(limit);
    }
    return rows;
}

std::vector<AssetRow> filterReferences(const std::vector<AssetRow>& rows, std::string_view query) {
    const auto lower = [](std::string_view in) {
        std::string out(in);
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    const std::string q = lower(query);
    std::vector<AssetRow> out;
    for (const AssetRow& r : rows) {
        if (q.empty() || lower(r.name).find(q) != std::string::npos) {
            out.push_back(r);
        }
    }
    return out;
}

std::string withCommas(std::uint64_t n) {
    std::string digits = std::to_string(n);
    std::string out;
    const std::size_t lead = digits.size() % 3;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i != 0 && (i - lead) % 3 == 0 && i >= lead) {
            out += ',';
        }
        out += digits[i];
    }
    return out;
}

std::string byteSize(std::uint64_t bytes) {
    const double b = static_cast<double>(bytes);
    if (bytes < 1024) {
        return fmt::format("{} B", bytes);
    }
    if (b < 1024.0 * 1024.0) {
        return fmt::format("{:.1f} KB", b / 1024.0);
    }
    if (b < 1024.0 * 1024.0 * 1024.0) {
        return fmt::format("{:.1f} MB", b / (1024.0 * 1024.0));
    }
    return fmt::format("{:.2f} GB", b / (1024.0 * 1024.0 * 1024.0));
}

std::string assetCountLabel(std::size_t shown, std::size_t listed, std::size_t limit, bool searching) {
    const bool capped = listed >= limit;
    if (searching) {
        if (capped) {
            return fmt::format("{} match (the first {}: refine the search)", withCommas(shown), withCommas(limit));
        }
        return fmt::format("{} match", withCommas(shown));
    }
    if (capped) {
        return fmt::format("{} in this project (the first {}: refine the search)", withCommas(shown), withCommas(limit));
    }
    return fmt::format("{} in this project", withCommas(shown));
}

AssetDetail parseAssetDetail(const json& result) {
    AssetDetail d;
    d.id = str(result, "id");
    d.name = str(result, "name");
    d.type = str(result, "type");
    d.source = str(result, "source");
    d.path = str(result, "path");
    for (const json& t : arrayAt(result, "tags")) {
        if (t.is_string()) {
            d.tags.push_back(t.get<std::string>());
        }
    }
    if (!result.is_object() || !result.contains("manifest") || !result["manifest"].is_object()) {
        return d;
    }
    const json& m = result["manifest"];
    d.hasManifest = true;
    if (auto size = num<std::uint64_t>(m, "size")) {
        d.size = size;
    }
    d.sha256 = str(m, "sha256");
    if (auto it = m.find("source"); it != m.end() && it->is_object()) {
        d.sourceTool = str(*it, "tool");
        d.sourceToolVersion = str(*it, "toolVersion");
        d.sourceFile = str(*it, "file");
    }
    if (auto it = m.find("import"); it != m.end() && it->is_object()) {
        const json& s = *it;
        d.hasImport = true;
        d.triangles = num<std::uint64_t>(s, "triangles");
        d.meshes = num<std::uint64_t>(s, "meshes");
        d.materials = num<std::uint64_t>(s, "materials");
        d.joints = num<std::uint64_t>(s, "joints");
        d.rigs = num<std::uint64_t>(s, "rigs");
        for (const json& n : arrayAt(s, "materialNames")) {
            if (n.is_string()) {
                d.materialNames.push_back(n.get<std::string>());
            }
        }
        for (const json& c : arrayAt(s, "clipDetail")) {
            d.clips.push_back({str(c, "name"), num<double>(c, "seconds").value_or(0.0)});
        }
        if (auto b = s.find("bounds"); b != s.end() && b->is_object()) {
            auto lo = numbers(*b, "min");
            auto hi = numbers(*b, "max");
            if (lo && hi) {
                d.bounds = std::make_pair(*lo, *hi);
            }
        }
        for (const json& w : arrayAt(s, "warnings")) {
            if (w.is_string()) {
                d.warnings.push_back(w.get<std::string>());
            }
        }
    }
    return d;
}

AssetDetail assetDetailWithout(const std::string& id, const AssetList* listed, const std::string& reason) {
    AssetDetail d;
    d.id = id;
    d.path = id;
    d.name = std::filesystem::path(id).stem().string();
    if (listed != nullptr) {
        for (const AssetRow& r : listed->rows) {
            if (r.id == id) {
                d.name = r.name;
                d.type = r.type;
                d.source = r.source;
                d.path = r.path;
            }
        }
    }
    d.readError = reason.empty() ? std::string("asset.get refused") : reason;
    return d;
}

std::vector<DetailLine> assetDetailLines(const AssetDetail& d) {
    std::vector<DetailLine> out;
    const auto line = [&](std::string label, std::string value) { out.push_back({std::move(label), std::move(value), false}); };
    const auto notYet = [&](std::string label) { out.push_back({std::move(label), {}, true}); };
    line("id", d.id);
    line("path", d.path);
    line("kind", d.type.empty() ? std::string("unknown") : d.type);
    if (!d.source.empty()) {
        line("ownership", d.source);
    }
    if (!d.readError.empty()) {
        // The session may not read it: say so, and claim nothing about an import record.
        line("asset.get", "refused: " + d.readError);
        line("import record", "unknown: this session cannot read the file");
    } else if (!d.hasManifest) {
        // A3 4.5: an unmanifested file says so; its facts are not blanks.
        line("import record", d.source == "project" ? "none: not in the project manifest"
                                                    : "external: no import record");
    } else {
        line("size", d.size ? byteSize(*d.size) : std::string("unknown"));
        if (!d.sha256.empty()) {
            line("sha256", d.sha256.substr(0, 16) + "...");
        }
        if (!d.sourceTool.empty() || !d.sourceFile.empty()) {
            line("made with", d.sourceTool + (d.sourceToolVersion.empty() ? "" : " " + d.sourceToolVersion));
            if (!d.sourceFile.empty()) {
                line("authoring file", d.sourceFile);
            }
        }
    }
    if (d.type == "model") {
        if (d.hasImport) {
            if (d.triangles) line("triangles", withCommas(*d.triangles));
            if (d.meshes) line("meshes", withCommas(*d.meshes));
            if (d.materials) {
                std::string names;
                for (std::size_t i = 0; i < d.materialNames.size() && i < 8; ++i) {
                    names += (i ? ", " : "") + d.materialNames[i];
                }
                if (d.materialNames.size() > 8) {
                    names += fmt::format(", +{}", d.materialNames.size() - 8);
                }
                line("materials", withCommas(*d.materials) + (names.empty() ? "" : " (" + names + ")"));
            }
            if (d.joints) line("rig joints, ancestors included", withCommas(*d.joints));
            for (const AssetDetail::Clip& c : d.clips) {
                line("clip", fmt::format("{} ({:.2f} s)", c.name, c.seconds));
            }
            if (d.bounds) {
                line("bounds", "[" + vectorText(d.bounds->first) + "] .. [" + vectorText(d.bounds->second) + "]");
            }
            for (const std::string& w : d.warnings) {
                line("warning", w);
            }
        } else if (d.hasManifest) {
            line("import summary", "none recorded");
        }
        notYet("hierarchy, skins and material slots"); // E18
        notYet("preview");                             // E23
    } else if (d.type == "texture" || d.type == "environment") {
        notYet("image header (dimensions, bit depth, channels)"); // E19
        notYet("preview");                                         // E23
    } else if (d.type == "audio") {
        notYet("audio header and waveform"); // E19, E23
    }
    return out;
}

// ---- used-by -----------------------------------------------------------------------------------------------------

std::filesystem::path weaklyCanonical(const std::filesystem::path& p) {
    std::error_code ec;
    auto out = std::filesystem::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : out;
}

std::filesystem::path lexicallyNormal(const std::filesystem::path& p) {
    return p.lexically_normal();
}

std::vector<std::string> usedBy(const json& sceneDocument, const std::filesystem::path& assetPath,
                                const std::filesystem::path& projectFolder, PathResolver resolve) {
    std::vector<std::string> out;
    if (assetPath.empty()) {
        return out;
    }
    const std::filesystem::path want = resolve(assetPath);
    // The 768 glTF nodes of a crowd scene name a handful of files: resolve each distinct string once.
    std::map<std::string, bool, std::less<>> verdict;
    for (const json& n : arrayAt(sceneDocument, "nodes")) {
        const std::string asset = str(n, "asset");
        if (asset.empty()) {
            continue;
        }
        auto it = verdict.find(asset);
        if (it == verdict.end()) {
            std::filesystem::path p(asset);
            if (p.is_relative()) {
                p = projectFolder / p;
            }
            it = verdict.emplace(asset, resolve(p) == want).first;
        }
        if (it->second) {
            out.push_back(str(n, "name"));
        }
    }
    return out;
}

// ---- stems -------------------------------------------------------------------------------------------------------

std::vector<StemFacts> parseStems(const json& result) {
    std::vector<StemFacts> out;
    for (const json& s : arrayAt(result, "stems")) {
        StemFacts f;
        f.key = str(s, "key");
        f.label = str(s, "label");
        f.role = str(s, "role");
        f.path = str(s, "path");
        f.offsetSeconds = num<double>(s, "offsetSeconds").value_or(0.0);
        f.gainDb = num<double>(s, "gainDb").value_or(0.0);
        f.signalCount = num<std::size_t>(s, "signalCount").value_or(0);
        if (auto it = s.find("analysis"); it != s.end() && it->is_object()) {
            const json& a = *it;
            f.analysed = boolean(a, "analysed", false);
            f.durationSeconds = num<double>(a, "durationSeconds").value_or(0.0);
            f.sampleRate = num<int>(a, "sampleRate").value_or(0);
            f.channels = num<int>(a, "channels").value_or(0);
            f.peak = num<double>(a, "peak").value_or(0.0);
            f.silent = boolean(a, "silent", false);
            for (const json& d : arrayAt(a, "diagnostics")) {
                f.diagnostics.push_back(str(d, "severity") + ": " + str(d, "message"));
            }
        }
        out.push_back(std::move(f));
    }
    return out;
}

std::map<std::string, double, std::less<>> stemLevels(const json& signalList) {
    // Each stem's absolute loudness at the playhead: `stem.<key>.rms`. Not `level`, which is measured against the stem's
    // own loudness (a quiet passage of a quiet stem reads full), and not "the first signal there is" (an onset strength
    // or a band moves when nothing is audible).
    std::map<std::string, double, std::less<>> levels;
    for (const json& s : arrayAt(signalList, "signals")) {
        const std::string name = str(s, "name");
        if (!name.starts_with("stem.") || boolean(s, "isEvent", false) || !name.ends_with(".rms")) {
            continue;
        }
        const std::string key = name.substr(5, name.size() - 5 - 4);
        if (!key.empty()) {
            levels[key] = num<double>(s, "value").value_or(0.0);
        }
    }
    return levels;
}

double meterFromRms(double rms, double gainDb) {
    const double gain = std::pow(10.0, gainDb / 20.0);
    const double linear = std::max(rms, 0.0) * gain;
    if (linear <= 1e-6) {
        return 0.0;
    }
    const double db = 20.0 * std::log10(linear);
    return std::clamp((db + 60.0) / 60.0, 0.0, 1.0); // -60 dB is empty, full scale is full
}

double advanceMeter(double shown, double heard, double dt, bool playing) {
    const double target = playing ? std::clamp(heard, 0.0, 1.0) : 0.0;
    if (target >= shown) {
        return target; // a rise is shown at once
    }
    // A fall decays smoothly (about 0.2 s per e-fold) and settles at exactly empty.
    const double next = shown * std::exp(-std::max(dt, 0.0) / 0.2);
    return next < 0.004 || target >= next ? target : next;
}

// ---- Go to Anything --------------------------------------------------------------------------------------------

std::vector<FoundItem> foundNodes(const json& findNodes) {
    std::vector<FoundItem> out;
    for (const json& n : arrayAt(findNodes, "nodes")) {
        FoundItem f;
        f.id = str(n, "name");
        f.label = f.id;
        f.detail = str(n, "kind");
        if (const std::string parent = str(n, "parent"); !parent.empty()) {
            f.detail += " \xc2\xb7 in " + parent;
        }
        out.push_back(std::move(f));
    }
    return out;
}

std::vector<FoundItem> foundAssets(const json& assetSearch) {
    std::vector<FoundItem> out;
    for (const json& a : arrayAt(assetSearch, "assets")) {
        FoundItem f;
        f.id = str(a, "id");
        f.label = str(a, "name");
        if (f.label.empty()) {
            f.label = f.id;
        }
        f.detail = str(a, "type") + " \xc2\xb7 " + str(a, "source");
        out.push_back(std::move(f));
    }
    return out;
}

} // namespace avgen::ui::inspect
