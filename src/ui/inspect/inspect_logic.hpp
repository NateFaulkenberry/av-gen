#pragma once

// Inspect's decisions, ImGui-free (ADR-2365..2368; plan section 5.3, A3 sections 4.2-4.6).
//
// Everything here is a pure function of Session results (JSON in, plain structs out) or of a small value the panel
// keeps: the outline tree built client-side from `scene.get_summary`'s `parent` fields, its visible rows (virtualised
// by the panel, lazy above 50 children, filtered client-side), the inspector's facts, the asset browser's honest
// counts, the per-kind asset detail with its "not in this build" lines, used-by matching, the stems, and Go to's rows.
// Nothing here calls the engine; the reads are inspect_model.hpp's. Tests: tests/unit/test_inspect_logic.cpp.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace avgen::ui::inspect {

// ---- the outline (A3 section 4.3) --------------------------------------------------------------------------------

struct NodeRow {
    std::string name;
    std::string kind;
    std::string parent; // empty for a root
    bool visible = true;
};

// `scene.get_summary`, the part the outline reads.
struct SceneSummary {
    std::vector<NodeRow> nodes;
    bool environmentMapLoaded = false;
};
[[nodiscard]] SceneSummary parseSummary(const nlohmann::json& result);

// Parents with more children than this are opened a page at a time ("Show 50 more of 756").
inline constexpr std::size_t kLazyChildren = 50;

// What the person has done to the outline: panel-local state, kept per project.
struct OutlineView {
    std::set<std::string, std::less<>> open;               // expanded parents
    std::map<std::string, std::size_t, std::less<>> shown; // children shown so far, for a lazy parent
    std::string search;                                     // client-side, case-insensitive, on names
    std::set<std::string, std::less<>> kinds;               // kind chips on; empty = every kind
    bool rootsOpen = true;                                  // the "Objects" header
};

class OutlineTree {
public:
    // A node whose parent is missing (or forms a cycle) is shown as a root rather than lost.
    void build(std::vector<NodeRow> nodes);
    [[nodiscard]] std::size_t size() const { return nodes_.size(); }
    [[nodiscard]] const NodeRow& node(std::size_t i) const { return nodes_[i]; }
    [[nodiscard]] std::optional<std::size_t> find(std::string_view name) const;
    [[nodiscard]] const std::vector<std::size_t>& roots() const { return roots_; }
    [[nodiscard]] const std::vector<std::size_t>& children(std::size_t i) const { return children_[i]; }
    // Root first, not including `i`.
    [[nodiscard]] std::vector<std::size_t> ancestors(std::size_t i) const;
    // "plaza_band > crowd": the parent chain, root first.
    [[nodiscard]] std::string breadcrumb(std::size_t i) const;
    // The kinds present, sorted, with their counts (the chips).
    [[nodiscard]] std::vector<std::pair<std::string, std::size_t>> kindCounts() const;

    struct Row {
        enum class Type : std::uint8_t { Node, More };
        Type type = Type::Node;
        std::size_t node = 0;       // Node: the node; More: the parent whose children continue
        int depth = 0;
        std::size_t childCount = 0; // Node: its children
        bool open = false;          // Node: expanded
        std::size_t remaining = 0;  // More: children not shown yet
    };
    // The rows to draw, in order. With a search or a kind filter the rows are the matching nodes, flat (depth 0); the
    // panel shows each one's breadcrumb. Otherwise the tree, expanded as `view` says.
    [[nodiscard]] std::vector<Row> rows(const OutlineView& view) const;
    // Opens every ancestor of `name` (and pages a lazy parent far enough to show it), so the row can be scrolled to.
    void reveal(std::string_view name, OutlineView& view) const;

private:
    std::vector<NodeRow> nodes_;
    std::unordered_map<std::string, std::size_t> index_;
    std::vector<std::size_t> roots_;
    std::vector<std::vector<std::size_t>> children_;
    std::vector<std::size_t> parentOf_; // npos for a root
};

[[nodiscard]] bool containsNoCase(std::string_view haystack, std::string_view needle);

// ---- the inspector frame (A3 section 4.3) ------------------------------------------------------------------------

// `scene.get_node`, read-only.
struct NodeFacts {
    std::string name;
    std::string kind;
    std::string parent;
    bool visible = true;
    std::optional<std::vector<double>> position;
    std::optional<std::vector<double>> rotationDegrees;
    std::optional<std::vector<double>> scale;
    std::optional<double> emissiveBoost;
    std::optional<double> roughnessScale;
    std::string asset;              // as the scene file names it (relative to the project folder, or absolute)
    std::optional<std::size_t> materialParts;
    std::size_t parameterCount = 0;
};
[[nodiscard]] NodeFacts parseNodeFacts(const nlohmann::json& result);
// "1.20, 0.00, -3.50": a vector as read-only text.
[[nodiscard]] std::string vectorText(const std::vector<double>& v);

// One route aimed at a node's parameters (`modulation.list`, filtered client-side to the node's prefix: the tool's
// `target` matches one path exactly, and a node has many).
struct DrivenBy {
    std::string source;
    std::string target;
    std::string op;
    double amount = 0.0;
    bool bound = true;
    bool enabled = true;
};
[[nodiscard]] std::vector<DrivenBy> drivenBy(const nlohmann::json& modulationList, std::string_view prefix);

// `material.list {node}`: its parameter rows, as "path = value".
struct MaterialRow {
    std::string path;
    std::string value;
};
struct MaterialFacts {
    std::size_t matched = 0;
    std::vector<MaterialRow> rows;
};
[[nodiscard]] MaterialFacts parseMaterials(const nlohmann::json& result);

// `render.probe {node}`: where the node sits in the frame, 0..1 from the top-left.
struct ProbeFacts {
    bool known = false;
    bool onScreen = false;
    std::string why;           // "outside the frame", "entirely behind the camera"
    float left = 0, top = 0, right = 0, bottom = 0;
    float heightFraction = 0;
    std::string rectangleFrom; // "geometry" or "bounds"
};
[[nodiscard]] ProbeFacts parseProbe(const nlohmann::json& result);

// ---- assets (A3 section 4.3, the asset browser and detail) -------------------------------------------------------

struct AssetRow {
    std::string id;
    std::string name;
    std::string type;   // model, environment, texture, audio, scene
    std::string source; // project, builtin, external
    std::string path;
    // Programme 115's asset-root fields. Bound by presence: absent in this build, and never invented.
    std::optional<std::string> scope;
    std::optional<bool> present;
    std::optional<std::uint64_t> bytes;
    std::optional<std::string> sha256;
};
struct AssetList {
    std::vector<AssetRow> rows;
};
[[nodiscard]] AssetList parseAssetList(const nlohmann::json& result);

// The files in `<projectFolder>/references/` (what the person attached to a Create message), as rows of type
// "reference": id and path are the absolute path, name the path inside references/. Hidden files are left out, subfolders
// are walked, the list is sorted by name and stops at `limit`. A missing folder is an empty list.
[[nodiscard]] std::vector<AssetRow> listReferences(const std::filesystem::path& projectFolder, std::size_t limit);
// The rows whose name contains `query`, ignoring case; every row when the query is empty.
[[nodiscard]] std::vector<AssetRow> filterReferences(const std::vector<AssetRow>& rows, std::string_view query);

// The count line for the project's own assets: "4 in this project", "3 match", and the cap when a list reaches it.
[[nodiscard]] std::string assetCountLabel(std::size_t shown, std::size_t listed, std::size_t limit,
                                          bool searching = false);
// 1234567 -> "1,234,567".
[[nodiscard]] std::string withCommas(std::uint64_t n);
// 12400000 -> "11.8 MB".
[[nodiscard]] std::string byteSize(std::uint64_t bytes);

// `asset.get`, with its manifest entry and import summary.
struct AssetDetail {
    std::string id;
    std::string name;
    std::string type;
    std::string source;
    std::string path;
    std::vector<std::string> tags;
    bool hasManifest = false; // a project asset with an import record
    std::optional<std::uint64_t> size;
    std::string sha256;
    std::string sourceTool;   // manifest.source.tool ("Blender"), empty when unknown
    std::string sourceToolVersion;
    std::string sourceFile;   // manifest.source.file: the authoring file
    // The import summary (models).
    bool hasImport = false;
    std::optional<std::uint64_t> triangles;
    std::optional<std::uint64_t> meshes;
    std::optional<std::uint64_t> materials;
    std::optional<std::uint64_t> joints; // rig joints, ancestors included (the summary counts them that way)
    std::optional<std::uint64_t> rigs;
    std::vector<std::string> materialNames;
    struct Clip {
        std::string name;
        double seconds = 0.0;
    };
    std::vector<Clip> clips;
    std::optional<std::pair<std::vector<double>, std::vector<double>>> bounds; // min, max
    std::vector<std::string> warnings;
    // asset.get refused (a path outside the session's read roots, say): the facts above are only what the asset list
    // or the scene already knew, and this says why there are no more. Never filled in by guessing.
    std::string readError;
};
[[nodiscard]] AssetDetail parseAssetDetail(const nlohmann::json& result);
// The detail Inspect can still show when asset.get refuses: the asset list's record for `id` if it has one, else the
// id as a path. `reason` is the refusal.
[[nodiscard]] AssetDetail assetDetailWithout(const std::string& id, const AssetList* listed, const std::string& reason);

// One line of an asset detail: a label and a value, or a line saying the fact is not in this build.
struct DetailLine {
    std::string label;
    std::string value;
    bool notInBuild = false;
};
// The per-kind lines (A3's table): model -> id, path, size, sha256, source and the import summary with "rig joints,
// ancestors included"; texture and environment -> id, path and size; everything else -> id, path. The hierarchy, the
// image header and the preview (E18/E19/E23) are "not in this build" lines, never empty facts. An external file with
// no manifest says so instead of showing blanks.
[[nodiscard]] std::vector<DetailLine> assetDetailLines(const AssetDetail& detail);

// ---- used-by (the gated fallback, A3 section 4.6 rule 5) ---------------------------------------------------------

// The nodes whose `asset` (as the scene document names it, relative to `projectFolder` or absolute) is `assetPath`.
// Paths are compared after resolution through `resolve` (weakly canonical in the app, so a symlinked asset folder
// still matches; the identity in tests). In document order.
using PathResolver = std::filesystem::path (*)(const std::filesystem::path&);
[[nodiscard]] std::vector<std::string> usedBy(const nlohmann::json& sceneDocument, const std::filesystem::path& assetPath,
                                              const std::filesystem::path& projectFolder, PathResolver resolve);
[[nodiscard]] std::filesystem::path weaklyCanonical(const std::filesystem::path& p);
[[nodiscard]] std::filesystem::path lexicallyNormal(const std::filesystem::path& p);

// ---- stems (A3 section 4.3) ----------------------------------------------------------------------------------------

struct StemFacts {
    std::string key;
    std::string label;
    std::string role;
    std::string path;
    double offsetSeconds = 0.0;
    double gainDb = 0.0;
    double durationSeconds = 0.0;
    int sampleRate = 0;
    int channels = 0;
    double peak = 0.0;
    bool silent = false;
    bool analysed = false;
    std::size_t signalCount = 0;
    std::vector<std::string> diagnostics; // "warning: ..."
};
[[nodiscard]] std::vector<StemFacts> parseStems(const nlohmann::json& result);
// `signal.list {query: "stem."}`: each stem's loudness at the playhead (its `stem.<key>.rms`), keyed by stem key.
[[nodiscard]] std::map<std::string, double, std::less<>> stemLevels(const nlohmann::json& signalList);
// The meter's position 0..1 for an RMS heard through the stem's gain: -60 dB empty, 0 dB full.
[[nodiscard]] double meterFromRms(double rms, double gainDb);
// One step of a meter bar: what is shown now, what is heard, the frame time and whether the transport is playing. Nothing is
// heard unless it plays; a rise shows at once, a fall decays and ends at exactly 0.
[[nodiscard]] double advanceMeter(double shown, double heard, double dt, bool playing);

// ---- Go to Anything: @ nodes and # assets (A3 section 7, A4's palette) ----------------------------------------

struct FoundItem {
    std::string id;     // node name, or asset id
    std::string label;
    std::string detail; // kind, or "model · project"
};
[[nodiscard]] std::vector<FoundItem> foundNodes(const nlohmann::json& findNodes);
[[nodiscard]] std::vector<FoundItem> foundAssets(const nlohmann::json& assetSearch);

} // namespace avgen::ui::inspect
