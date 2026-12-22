#pragma once

// Reading, searching and editing a Substance 3D Designer graph (.sbs, plain XML) without Designer's window.
//
//   designer.inspect_graph   one .sbs as a compact map: graphs, nodes with their settings and inputs, exposed settings,
//                            image inputs and outputs, and the problems a cook would not tell
//   designer.node_catalogue  the nodes a graph can use, searched by words: the atomic nodes (blend, levels, ...) and the
//                            library graphs (clouds, histogram scan, ...) with their inputs, outputs and settings
//   designer.edit_graph      targeted edits to a graph under art/src: set a setting, add or remove a node, connect or
//                            disconnect, expose an input or an output; checked here, kept with a backup, then compiled and
//                            rendered
//
// The catalogue is read from the installed Designer's own folders (its Python API reference for the atomic nodes, its
// library packages for the library graphs) when it is first needed and kept in memory: nothing of Adobe's is copied into
// a project or the repository.
//
// Why Studio checks the graph itself: Designer's compiler is lenient. It exits 0 for a connection to a node that does not
// exist and for a misspelled setting, and it fails with "Corrupted packages" for a value of the wrong type. An edit is
// therefore refused here, with the reason, before a compiler sees it.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

// ---- the XML ----------------------------------------------------------------------------------------------------------

// One element. An .sbs holds almost only `<name v="value"/>` elements; text is kept for the few that carry it.
struct SbsXml {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<std::unique_ptr<SbsXml>> kids;
    std::string text;

    [[nodiscard]] const SbsXml* child(std::string_view n) const;
    [[nodiscard]] SbsXml* child(std::string_view n);
    [[nodiscard]] std::vector<const SbsXml*> children(std::string_view n) const;
    [[nodiscard]] std::vector<SbsXml*> children(std::string_view n);
    [[nodiscard]] std::string attr(std::string_view n) const;
    // The `v` attribute of this element, or of its child `n`.
    [[nodiscard]] std::string v() const { return attr("v"); }
    [[nodiscard]] std::string childV(std::string_view n) const;
    SbsXml& add(std::string_view n);
    SbsXml& addV(std::string_view n, std::string_view value);
    void setV(std::string_view n, std::string_view value); // sets or creates the child `n` with v
    void eraseKid(const SbsXml* kid);
};

// A strict reader: well-formed XML, no DOCTYPE or entity declaration, comments dropped. The error names line and column.
[[nodiscard]] Result<std::unique_ptr<SbsXml>> parseSbsXml(std::string_view text);
// The document with its XML declaration, one element per line, indented by one space.
[[nodiscard]] std::string writeSbsXml(const SbsXml& root);

// ---- the catalogue ----------------------------------------------------------------------------------------------------

struct SbsEnumValue {
    int value = 0;
    std::string name; // "Multiply"
};
struct SbsSetting {
    std::string id;
    std::string type; // FLOAT1..4, INTEGER1..4, BOOLEAN, STRING (an atomic node's "Int32" is INTEGER1)
    std::string def;  // the default, as text ("0.5", "0 0 0 1"); empty when unknown
    std::string label;
    std::string description;
    std::string min;
    std::string max;
    std::string group;
    bool connectable = false; // a value another node's output may feed
    std::vector<SbsEnumValue> values; // an enumerated setting's choices
    [[nodiscard]] nlohmann::json toJson(bool full) const;
};
struct SbsPort {
    std::string id;
    std::string label;
    std::string usage; // an output's usage ("baseColor"), when the graph gives one
    std::string description;
};
// A node a graph can use.
struct SbsNodeDef {
    std::string name;     // "blend", or a library graph's identifier ("clouds_2")
    bool atomic = false;  // built into Designer's engine, otherwise a library graph
    std::string package;  // a library graph's package file stem ("noise_clouds_2"); empty for an atomic node
    std::string label;
    std::string category;
    std::string description;
    std::string note;     // why it cannot be added by designer.edit_graph, when it cannot
    std::vector<SbsPort> inputs;  // image inputs
    std::vector<SbsPort> outputs;
    std::vector<SbsSetting> settings;
    [[nodiscard]] const SbsSetting* setting(std::string_view id) const;
    [[nodiscard]] const SbsPort* input(std::string_view id) const;
    [[nodiscard]] const SbsPort* output(std::string_view id) const;
    [[nodiscard]] nlohmann::json toJson(bool full) const;
};

class DesignerCatalogue {
public:
    // `resources` is the installed Designer's Contents/Resources folder.
    explicit DesignerCatalogue(std::filesystem::path resources) : dir_(std::move(resources)) {}
    // Reads the folders once (a few seconds for the library); later calls return at once.
    [[nodiscard]] Result<void> ensureLoaded();
    // Entries whose name, label, category, description or package hold the query's words, best first.
    // kind: "atomic", "library" or empty for both. {results, total, shown}
    [[nodiscard]] Result<nlohmann::json> search(const std::string& query, const std::string& kind, int maxResults);
    // One node in full. `package` narrows a library graph two packages share a name for.
    [[nodiscard]] Result<nlohmann::json> detail(const std::string& name, const std::string& package);
    // For the editor and the checker. Null when not found. A name shared by several library graphs is found by package.
    [[nodiscard]] const SbsNodeDef* atomic(std::string_view name) const;
    [[nodiscard]] const SbsNodeDef* library(std::string_view package, std::string_view graph) const;
    [[nodiscard]] std::vector<const SbsNodeDef*> libraryByName(std::string_view graph) const;
    [[nodiscard]] std::size_t atomicCount() const { return atomic_.size(); }
    [[nodiscard]] std::size_t libraryCount() const { return library_.size(); }
    [[nodiscard]] const std::filesystem::path& packagesDir() const { return packages_; }

private:
    std::filesystem::path dir_;
    std::filesystem::path packages_;
    std::mutex mutex_;
    bool loaded_ = false;
    std::vector<SbsNodeDef> atomic_;
    std::vector<SbsNodeDef> library_;
};

// A graph's own interface read from its XML: image inputs, outputs and settings. Used for a library graph's catalogue entry
// and for the graphs of the package being edited.
[[nodiscard]] SbsNodeDef sbsGraphInterface(const SbsXml& graph);

// ---- a graph's own map ------------------------------------------------------------------------------------------------

struct SbsProblem {
    std::string severity; // "error" or "warning"
    std::string graph;
    std::string where; // "node 1200", "output basecolor"
    std::string message;
    [[nodiscard]] nlohmann::json toJson() const;
    bool operator==(const SbsProblem&) const = default;
};

// What is wrong with a graph that a cook would not say: a connection to a node or an output that is not there, an input
// the node does not have, a value where an image is wanted, a cycle, a setting the node does not have, a value of the wrong
// type, a node reading an exposed setting that does not exist, a duplicate id. `catalogue` may be null: the checks that
// need a node's definition are then skipped.
[[nodiscard]] std::vector<SbsProblem> checkSbs(const SbsXml& root, DesignerCatalogue* catalogue);

struct SbsInspectOptions {
    std::string graph;         // only this graph (default: all)
    std::size_t nodeOffset = 0; // the first node to list, for a graph too big for one answer
    std::size_t maxBytes = 24000;
};
// {package, dependencies, graphs: [{id, type, settings, imageInputs, outputs, nodes, ...}], problems, truncated}
[[nodiscard]] Result<nlohmann::json> inspectSbs(const SbsXml& root, const SbsInspectOptions& options, DesignerCatalogue* catalogue);

// ---- editing ----------------------------------------------------------------------------------------------------------

// A new package with one empty material graph called `name`, ready for edits.
[[nodiscard]] std::string newSbsPackage(const std::string& name);

struct SbsEditResult {
    std::string xml;       // the edited document
    nlohmann::json report; // {applied: [...], created: {alias: id}, problems: [...]}
    std::vector<SbsProblem> introduced; // problems the edit added (an error among them: the edit was refused)
};
// Applies `ops` in order to the graph `graph` of the package in `root` (empty: its only graph). Every op is checked as it
// is applied; the first that cannot be applied stops the edit with a message naming it. The result is checked as a whole:
// a problem the edit introduced refuses it.
[[nodiscard]] Result<SbsEditResult> editSbs(SbsXml& root, const std::string& graph, const nlohmann::json& ops,
                                           DesignerCatalogue* catalogue);

} // namespace avgen::ai
