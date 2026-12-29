#pragma once

// Substance 3D Designer on the art lane (ADR-3093): the art agent's `designer.*` tools.
//
//   designer.list_materials   the Substance materials Studio can render: the project's own and the ones Substance 3D
//                             Painter installs with itself (read in place, never copied)
//   designer.info             one material's graphs, settings, presets and maps, as Designer's renderer reports them
//   designer.render           a material rendered to texture maps under the project's art/ folder
//   designer.cook             an editable Designer graph (.sbs) in the project compiled into a material (.sbsar): one
//                             under art/src, or one the agent writes through the call (art/src/designer/<name>.sbs)
//   designer.search_docs      Designer's own bundled docs (the .sbs format reference, the Python API, the samples, the
//   designer.read_doc         templates and the library graphs), searched and read in place by Studio: no process
//   designer.inspect_graph    one .sbs (a graph under art/src, or one of Designer's own packages) as a compact map: nodes, their
//                             settings, connections, exposed settings, image inputs and outputs, and what is wrong with it
//   designer.node_catalogue   the nodes a graph can use (atomic and library), searched by words, read from Designer in place
//   designer.edit_graph       targeted edits to a graph under art/src (set a setting, add or remove a node, connect, expose
//                             an input or output), checked, kept with a backup, compiled and rendered as proof
//   designer.bake_mesh_maps   ambient occlusion, curvature and thickness baked from a model in the project
//
// Every call but the docs' and designer.blend_maps (both run in Studio) runs one of the command-line tools Designer
// installs (`sbsrender`, `sbscooker`, `substance3d_baker`) in a fresh process, inside the art sandbox (ai/art_sandbox) with what Designer needs and nothing more: no window, no network
// (localhost included), no Keychain, NO GPU (IOKit is denied; the renderer runs on its CPU engine, the baker with
// `--cpu`), writes only to the project's `art/` folder and the lane's scratch folder, and Adobe's own preference, support
// and cache folders are never opened. The tools need no licence check (measured: they run with the Keychain, the
// network and Adobe's licensing helper unreachable).
//
// What Studio does around the renderer, because the renderer does not (all measured on Designer 16.1.2):
//   - it refuses a setting the material does not have: `sbsrender` silently ignores an unknown name;
//   - it creates the output folder (`sbsrender` fails without one) and asks for 8-bit PNGs (the default is 16-bit);
//   - it writes the maps under the art folder's shared names (`<name>_baseColor.png`, `_orm.png` packed R occlusion,
//     G roughness, B metallic, `_normal.png`, `_emissive.png`, `_height.png`, `_opacity.png`);
//   - it turns DirectX normal maps (Substance's convention) into the OpenGL convention glTF and AV Gen read: measured
//     against the material's own height map when it has one, otherwise taken as DirectX, and said so in the result.
//
// Nothing here reads a credential, Claude Code's folder, the Keychain or Adobe's settings. The tools' environment is built from
// nothing: no variable of Studio's own environment reaches them.

#include "ai/lane_stops.hpp"
#include "ai/art_apps.hpp"
#include "ai/designer_graph.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "core/error.hpp"
#include "scene/scene_types.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// ---- finding Designer -------------------------------------------------------------------------------------------------

inline constexpr const char* kDesignerDefaultApp = "/Applications/Adobe Substance 3D Designer/Adobe Substance 3D Designer.app";
inline constexpr const char* kPainterDefaultAssets =
    "/Applications/Adobe Substance 3D Painter/Adobe Substance 3D Painter.app/Contents/Resources/starter_assets";

// A configured Designer (`.app` bundle), else the default install. Empty when neither holds the command-line tools.
[[nodiscard]] std::filesystem::path locateDesigner(std::string_view configured);
// Painter's bundled assets folder when Painter is installed (configured, else the default). Empty when absent.
[[nodiscard]] std::filesystem::path locatePainterAssets(std::string_view configured);

// The person's material library: a folder they fill with Substance 3D Assets downloads. Read in place and never written.
struct LibraryMaterial {
    std::string name;  // "moss_dark" (the file's stem)
    std::string group; // the folder it is in ("Forest"); empty at the library's top
    std::filesystem::path file;
    std::string folders; // the folders between the library and the file ("Stone/Mossy"); empty at the top
    // The name a tool takes: "Forest/moss_dark", or "moss_dark" at the top.
    [[nodiscard]] std::string reference() const { return group.empty() ? name : group + "/" + name; }
};
// Every file under `root` with one of `extensions` (".sbsar"), recursively, skipping hidden folders and files. Sorted by
// group then name. An absent or unreadable folder gives none.
[[nodiscard]] std::vector<LibraryMaterial> listMaterialLibrary(const std::filesystem::path& root,
                                                               const std::vector<std::string>& extensions);
// `<app>/Contents/MacOS/<tool>`.
[[nodiscard]] std::filesystem::path designerTool(const std::filesystem::path& app, std::string_view tool);
// CFBundleShortVersionString from the bundle's Info.plist ("16.1.2"), or empty.
[[nodiscard]] std::string designerVersion(const std::filesystem::path& app);

// ---- what sbsrender says about a material ----------------------------------------------------------------------------

struct SbsarInput {
    std::string id;
    std::string type; // FLOAT1..4, INTEGER1..4, STRING, IMAGE
    [[nodiscard]] bool isImage() const { return type == "IMAGE"; }
    // How many numbers a value has (FLOAT3: 3); 0 for STRING and IMAGE.
    [[nodiscard]] int arity() const;
    [[nodiscard]] bool isInteger() const;
};
struct SbsarOutput {
    std::string id;
    std::string usage; // "baseColor", "normal", ... ; empty when the graph gives none
};
struct SbsarGraph {
    std::string url;  // "pkg://rock_face"
    std::string name; // "rock_face"
    std::vector<SbsarInput> inputs; // without $outputsize and $randomseed
    std::vector<SbsarOutput> outputs;
    std::vector<std::string> presets;
    [[nodiscard]] const SbsarInput* input(std::string_view id) const;
    [[nodiscard]] const SbsarOutput* output(std::string_view id) const;
    [[nodiscard]] nlohmann::json toJson() const;
};
// `sbsrender info`'s text ("GRAPH-URL pkg://x", "  INPUT id TYPE", "  OUTPUT id usage", "  PRESET name").
[[nodiscard]] Result<std::vector<SbsarGraph>> parseSbsrenderInfo(std::string_view text);
// The JSON `sbsrender render` prints after its log lines: graph -> output id -> {file, usages}.
struct RenderedOutput {
    std::string graph;
    std::string id;
    std::vector<std::string> usages;
    std::filesystem::path file;
};
[[nodiscard]] Result<std::vector<RenderedOutput>> parseSbsrenderResult(std::string_view text);

// ---- the maps ---------------------------------------------------------------------------------------------------------

enum class NormalConvention : std::uint8_t { OpenGL, DirectX, Unknown };
[[nodiscard]] const char* normalConventionName(NormalConvention c);
// Which way a normal map's green points, read against the height map it was made with: a surface that rises toward the
// bottom of the image leans its normal up the image, which is +green in OpenGL and -green in DirectX. Unknown when the
// images disagree in size or the relation is too weak to call (a flat map).
[[nodiscard]] NormalConvention measureNormalConvention(const scene::TextureData& normal, const scene::TextureData& height);
// Green inverted in place (DirectX <-> OpenGL). Rgba8 only.
void flipNormalGreen(scene::TextureData& normal);
// R occlusion, G roughness, B metallic, A opaque. A missing map is its glTF default (occlusion 1, roughness 1, metallic
// 0); `glossiness`, when given and roughness is not, stands in inverted. All present maps must share one size.
[[nodiscard]] Result<scene::TextureData> packOrm(const scene::TextureData* occlusion, const scene::TextureData* roughness,
                                                 const scene::TextureData* metallic, const scene::TextureData* glossiness);
// The shared map file suffix for a Substance output usage ("baseColor" -> "baseColor", "ambientOcclusion" -> "orm"),
// or empty when the usage is not one AV Gen reads.
[[nodiscard]] std::string mapSuffixForUsage(std::string_view usage);

// ---- an agent-written graph -------------------------------------------------------------------------------------------

// The largest .sbs designer.cook takes.
inline constexpr std::size_t kSbsMaxBytes = 2u << 20;
// Whether `xml` is an .sbs designer.cook may compile, before any Designer process sees it: well-formed XML (no DOCTYPE or
// entity declarations), one <package> root, at most kSbsMaxBytes, and every file it refers to (a dependency's filename, a
// resource's filepath) either one of Designer's own packages (`sbs://...`), the package itself (`?himself`), or a file
// inside the project; never a `..` step, never a `file:` URL. `sbsFile` is where the graph is (relative references are
// read from its folder). The error names the line.
[[nodiscard]] Result<void> checkSbsGraph(std::string_view xml, const std::filesystem::path& sbsFile,
                                         const std::filesystem::path& project);
// sbscooker's complaint, short: its error lines without the tool's own prefixes and the lines it adds after every
// failure, paths made relative to the project (and Designer's packages folder written sbs://), at most three lines and
// a few hundred characters, with the line and column when it gave them. Empty when it printed no error (or, with
// `withWarnings`, no error or warning).
[[nodiscard]] std::string tidyCookerMessage(const std::string& out, const std::string& err, const std::filesystem::path& project,
                                            const std::filesystem::path& packages = {},
                                            bool withWarnings = false);

// ---- Designer's bundled docs ------------------------------------------------------------------------------------------

// Designer's own documentation, read in place from the installed bundle's Resources folder: no process, no network, and
// nothing copied anywhere. Pages:
//   reference/sbs_reference         the .sbs (XML) format reference
//   python/<path>                   the Python API (HTML, as text)
//   samples/<name>                  the Python samples that build graphs
//   templates/<name>                the material templates (.sbs), icons left out
//   library/<name>                  the library graphs (.sbs): searched by name, graph identifiers and description
class DesignerDocs {
public:
    explicit DesignerDocs(std::filesystem::path resources) : dir_(std::move(resources)) {}
    // Pages whose path, title or text hold the query's words, best first: {page, title, snippet}.
    [[nodiscard]] Result<nlohmann::json> search(const std::string& query, const std::string& section, int maxResults);
    // One page's text from `offset`, at most 24 KB: {page, title, text, nextOffset (null at the end)}.
    [[nodiscard]] Result<nlohmann::json> page(const std::string& path, std::size_t offset);
    [[nodiscard]] static const std::vector<std::string>& sections();

private:
    struct Page {
        std::string path;
        std::string title;
        std::filesystem::path file;
        std::string text;  // empty for a library graph until it is read
        std::string lower; // what search looks at, lower case
        bool lazy = false; // a library graph: text read when the page is
    };
    Result<void> load();
    std::filesystem::path dir_;
    std::mutex mutex_;
    bool loaded_ = false;
    std::vector<Page> pages_;
    std::map<std::string, std::size_t> byPath_;
};
// `<app>/Contents/Resources`.
[[nodiscard]] std::filesystem::path designerResources(const std::filesystem::path& app);
// An HTML page as plain text: no tags, scripts or styles; entities decoded; paragraphs on their own lines.
[[nodiscard]] std::string htmlToText(std::string_view html);

// ---- the tools --------------------------------------------------------------------------------------------------------

struct DesignerToolSpec {
    std::string name; // "designer.render"
    std::string title;
    std::string description;
    bool readOnly = false;
    bool launchesApp = false; // starts a Designer tool: refused during a show, cut off when one starts
};
[[nodiscard]] const std::vector<DesignerToolSpec>& designerToolSpecs();
[[nodiscard]] const DesignerToolSpec* findDesignerTool(std::string_view name);
[[nodiscard]] bool isDesignerTool(std::string_view name);
// Registry entries with schemas and annotations. Their bodies refuse: they run only on Studio's art lane.
[[nodiscard]] std::vector<Tool> designerToolDefinitions();

// ---- the lane ---------------------------------------------------------------------------------------------------------

struct DesignerConfig {
    std::filesystem::path app;           // the Designer `.app` bundle; empty: not found
    std::filesystem::path painterAssets; // Painter's starter_assets; empty: Painter not installed
    std::filesystem::path materialLibrary; // the person's own folder of .sbsar files, read in place; empty: none
    std::filesystem::path home;          // the person's home: the sandbox denies reading it
    std::filesystem::path tempParent;    // where the lane's scratch folder is made
    std::chrono::milliseconds callTimeout{std::chrono::minutes{5}};
    int cpuCount = 0; // 0: the machine's cores less two
    bool operator==(const DesignerConfig&) const = default;
};

struct DesignerStatus {
    bool available = false;
    bool installed = false;
    std::string reason; // empty when available
    std::string version;
    nlohmann::json capabilities = nlohmann::json::object(); // {cpuOnly, maxSize, bundledMaterials}
    [[nodiscard]] nlohmann::json toJson() const;
    // As the art lane's availability set lists it: no window, CPU only, no licence port.
    [[nodiscard]] AppStatus appStatus() const;
};

class DesignerLane {
public:
    DesignerLane() = default;
    ~DesignerLane(); // stop()
    DesignerLane(const DesignerLane&) = delete;
    DesignerLane& operator=(const DesignerLane&) = delete;

    // A new configuration ends any run and drops the scratch folder.
    void configure(DesignerConfig config);
    [[nodiscard]] DesignerConfig config() const;
    [[nodiscard]] DesignerStatus status() const;
    // One `designer.*` tool for the open project. `cancelled` is polled: when it turns true the run's process group is
    // killed and the call ends Cancelled with nothing half-written in the art folder.
    [[nodiscard]] api::CallResult call(const std::string& tool, const nlohmann::json& arguments,
                                       const std::filesystem::path& project, const std::function<bool()>& cancelled);
    // Any thread: kills a running Designer tool now. True when one was running.
    bool cancelRunning();
    // Ends any run and removes the scratch folder.
    void stop();
    // Tests: the scratch folder of this configuration (empty before the first call); the sandbox profile it last wrote.
    [[nodiscard]] std::filesystem::path scratch() const;
    [[nodiscard]] Result<std::string> profileFor(const std::filesystem::path& project,
                                                 const std::string& runMark = {});

private:
    struct Run {
        int exitCode = -1;
        bool cutOff = false;
        bool timedOut = false;
        std::string out;
        std::string err;
    };
    [[nodiscard]] Result<void> ensureScratchLocked();
    [[nodiscard]] Result<Run> runTool(std::string_view tool, const std::vector<std::string>& args,
                                      const std::filesystem::path& project, const std::function<bool()>& cancelled);
    [[nodiscard]] Result<std::vector<SbsarGraph>> infoFor(const std::filesystem::path& sbsar,
                                                         const std::filesystem::path& project,
                                                         const std::function<bool()>& cancelled);
    // What a compiled material does when it is used: every graph in it rendered at the smallest size, each of its outputs
    // read back. A graph is `good` when all of its outputs came out as images; `bad` lists the others with what was wrong.
    struct CookVerdict {
        std::vector<std::string> good;
        std::vector<std::pair<std::string, std::string>> bad; // graph name, what was wrong
    };
    [[nodiscard]] Result<CookVerdict> verifyMaterial(const std::filesystem::path& sbsar, const std::filesystem::path& project,
                                                    const std::function<bool()>& cancelled);
    [[nodiscard]] Result<std::filesystem::path> resolveMaterial(const std::string& ref,
                                                               const std::filesystem::path& project) const;
    api::CallResult listMaterials(const nlohmann::json& arguments, const std::filesystem::path& project) const;
    api::CallResult info(const nlohmann::json& arguments, const std::filesystem::path& project,
                         const std::function<bool()>& cancelled);
    api::CallResult render(const nlohmann::json& arguments, const std::filesystem::path& project,
                           const std::function<bool()>& cancelled);
    api::CallResult cook(const nlohmann::json& arguments, const std::filesystem::path& project,
                         const std::function<bool()>& cancelled);
    api::CallResult blend(const nlohmann::json& arguments, const std::filesystem::path& project) const;
    api::CallResult docs(const std::string& tool, const nlohmann::json& arguments);
    api::CallResult inspectGraph(const nlohmann::json& arguments, const std::filesystem::path& project);
    api::CallResult nodeCatalogue(const nlohmann::json& arguments);
    api::CallResult editGraph(const nlohmann::json& arguments, const std::filesystem::path& project,
                              const std::function<bool()>& cancelled);
    // A material's graph rendered small, every output read back: output id -> its 8-bit RGBA pixels.
    [[nodiscard]] Result<std::map<std::string, scene::TextureData>> proofRender(const std::filesystem::path& sbsar,
                                                                                const std::string& graph,
                                                                                const std::filesystem::path& project,
                                                                                const std::function<bool()>& cancelled);
    api::CallResult bake(const nlohmann::json& arguments, const std::filesystem::path& project,
                         const std::function<bool()>& cancelled);

    mutable std::mutex mutex_;
    DesignerConfig config_;
    std::filesystem::path scratch_;
    int runs_ = 0;
    int bundled_ = 0; // Painter's .sbsar count, at configure
    int library_ = 0; // the person's library's .sbsar count, at configure
    std::shared_ptr<DesignerDocs> docs_; // Designer's bundled docs, at configure
    std::shared_ptr<DesignerCatalogue> catalogue_; // Designer's node definitions, read on first use
    struct CachedInfo {
        std::uintmax_t bytes = 0;
        std::int64_t modified = 0;
        std::vector<SbsarGraph> graphs;
    };
    std::map<std::string, CachedInfo> info_; // by resolved path
    // What a cancel reaches, under its own mutex so a cancel never waits behind a run.
    LaneStops stops_; // ADR-3382
    mutable std::mutex handleMutex_;
    pid_t running_ = -1; // the run's process group
    std::string runningMark_; // and its mark (ai/run_processes)
};

} // namespace avgen::ai
