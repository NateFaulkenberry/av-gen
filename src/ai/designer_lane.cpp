#include "ai/designer_lane.hpp"

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"
#include "assets/contact_sheet.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::string_view kLiveWhy = "a Designer run takes the machine's CPU, which stalls the live frame";
constexpr std::size_t kOutputCap = 256u << 10;
constexpr int kMinSize = 32;
constexpr int kMaxSize = 4096;
constexpr int kDefaultSize = 2048;
const std::regex kNamePattern{"^[a-z0-9][a-z0-9_-]{0,63}$"};

std::atomic<int> gScratchCounter{0};

bool executable(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

fs::path resolvedPath(const fs::path& p) {
    std::error_code ec;
    fs::path out = fs::weakly_canonical(p, ec);
    return ec ? p : out;
}

bool inside(const fs::path& p, const fs::path& root) {
    const auto [r, q] = std::mismatch(root.begin(), root.end(), p.begin(), p.end());
    return r == root.end();
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string_view s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return std::string(s.substr(b, e - b));
}

std::string readCapped(const fs::path& p, std::size_t cap) {
    std::ifstream in(p, std::ios::binary);
    std::string s;
    s.resize(cap);
    in.read(s.data(), static_cast<std::streamsize>(cap));
    s.resize(static_cast<std::size_t>(in.gcount()));
    return s;
}

// The renderer's log lines worth showing a person or an agent: its own errors and warnings, without the GPU probe's
// complaints (the GPU is denied on purpose).
std::string problemsOf(const std::string& out, const std::string& err) {
    std::string lines;
    std::istringstream all(err + "\n" + out);
    std::string line;
    while (std::getline(all, line)) {
        const std::string l = lower(line);
        if (l.find("error") == std::string::npos && l.find("warning") == std::string::npos) {
            continue;
        }
        if (l.find("adapter") != std::string::npos || l.find("laya") != std::string::npos ||
            l.find("minimal requirements") != std::string::npos || l.find("gpu") != std::string::npos ||
            l.find("deprecated") != std::string::npos) {
            continue;
        }
        lines += trim(line) + "\n";
        if (lines.size() > 2000) {
            lines += "...\n";
            break;
        }
    }
    return trim(lines);
}

ToolAnnotations writeAnnotations() {
    ToolAnnotations a;
    a.mutatesSession = true; // files under art/: outside the snapshot domain, so not undoable (as a save)
    a.idempotent = false;
    a.undoable = false;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.expensive = true;
    a.permissions = {"write", "subprocess"};
    return withLive(a, LiveShow::Never, kLiveWhy);
}

// Writes maps in Studio itself, with no Designer process: seconds of CPU, so not during a show, and nothing to cut off.
ToolAnnotations blendAnnotations() {
    ToolAnnotations a;
    a.mutatesSession = true; // files under art/, as for a render
    a.idempotent = true;
    a.undoable = false;
    a.requiresMainThread = false;
    a.expensive = true;
    a.permissions = {"read", "write"};
    return withLive(a, LiveShow::Never, "it writes texture maps for seconds; run it before or after the show");
}

ToolAnnotations infoAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.permissions = {"read", "subprocess"};
    return withLive(a, LiveShow::Never, kLiveWhy);
}

ToolAnnotations listAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = false;
    a.permissions = {"read"};
    return withLive(a, LiveShow::Safe);
}

json materialSchema() {
    return schema::string("A material from designer.list_materials: \"library:Forest/moss_dark\" for one in the person's "
                          "material library (its group and name, or just its name), \"painter:materials/Stone/rock_face\" "
                          "for one Substance 3D Painter installs, or an .sbsar inside the project, relative to the project "
                          "folder (\"art/materials/brick/brick.sbsar\").");
}

json nameSchema(const char* what) {
    return schema::string(fmt::format("{} Lower case letters, digits, '_' and '-' (\"wet_cobble\").", what));
}

json inputSchemaFor(std::string_view tool) {
    if (tool == "designer.list_materials") {
        return schema::object(
            {{"query", schema::string("Words to look for in a material's name or folder (\"rust\", \"stone wall\")")},
             {"category", schema::string("Only this group", {"materials", "procedurals", "generators", "effects", "alphas",
                                                               "textures", "project", "library"})},
             {"limit", schema::integer("At most this many (default 50)", 1, 300)}});
    }
    if (tool == "designer.info") {
        return schema::object({{"material", materialSchema()}}, {"material"});
    }
    if (tool == "designer.render") {
        json params = schema::object({}, {}, true);
        params["description"] =
            "Settings by the identifiers designer.info lists: a number, a list of numbers for a vector or colour "
            "(FLOAT3: [r, g, b] in 0..1), or text for a STRING. A name the material does not have is refused.";
        json inputs = schema::object({}, {}, true);
        inputs["description"] = "Images for the material's IMAGE inputs, by identifier: a PNG, JPEG, TGA or EXR inside the "
                                "project (\"art/work/crate/maps/crate_curvature.png\").";
        json maps = schema::array(schema::string("A map"), "Only these maps (default: every map the material makes that AV "
                                                           "Gen reads). Shared names: baseColor, orm, normal, emissive, "
                                                           "height, opacity; or an output identifier from designer.info.");
        return schema::object(
            {{"material", materialSchema()},
             {"name", nameSchema("What to call the result: the folder and the start of every file name.")},
             {"asset", nameSchema("Optional: the maps belong to this one model, so they go to art/work/<asset>/maps/ "
                                  "instead of art/materials/<name>/.")},
             {"graph", schema::string("Which graph, for a material with several (its name or URL from designer.info)")},
             {"size", schema::integer("Width and height in pixels, a power of two (default 2048; 1024 for small props)",
                                      kMinSize, kMaxSize)},
             {"seed", schema::integer("Random seed: a different seed gives a different variation", 0, 1000000)},
             {"preset", schema::string("A preset from designer.info, applied before params")},
             {"params", params},
             {"inputs", inputs},
             {"maps", maps},
             {"normalFormat",
              schema::string("How the material writes its normal map (default auto: measured, else DirectX, Substance's "
                             "convention). The file written is always OpenGL, as AV Gen reads it.",
                             {"auto", "directx", "opengl"})}},
            {"material", "name"});
    }
    if (tool == "designer.cook") {
        return schema::object(
            {{"name", nameSchema("With xml: the graph's name, so its source is art/src/designer/<name>.sbs and the "
                                 "material art/materials/<name>/<name>.sbsar.")},
             {"xml", schema::string("The whole graph as Designer's .sbs XML (<?xml ...?> then <package>), at most 2 MB. "
                                    "The designer-authoring skill has a minimal graph; designer.read_doc has the format.")},
             {"sbs", schema::string("Instead of name and xml: a graph already under art/src "
                                    "(\"art/src/designer/tiles.sbs\")")}});
    }
    if (tool == "designer.inspect_graph") {
        return schema::object(
            {{"sbs", schema::string("The graph: an .sbs under art/src (\"art/src/designer/tiles.sbs\"), or one of Designer's "
                                    "own packages as \"designer:grunge_spots\" (read where it is, to model a graph on)")},
             {"graph", schema::string("Only this graph of the package (its identifier); default: all of them")},
             {"offset", schema::integer("For a graph with many nodes: the first node to list (the answer's nextNodeOffset)", 0,
                                        1000000)}},
            {"sbs"});
    }
    if (tool == "designer.node_catalogue") {
        return schema::object(
            {{"query", schema::string("Words to look for in a node's name, label, category or description (\"blur\", \"cloud noise\", "
                                      "\"mask\"); leave out to list the atomic nodes")},
             {"kind", schema::string("Only atomic nodes (built into Designer: blend, levels, blur, ...) or library graphs "
                                     "(clouds, grunge, histogram scan, ...)",
                                     {"atomic", "library"})},
             {"node", schema::string("Instead of a search: one node in full, by name (\"blend\", \"clouds_2\")")},
             {"package", schema::string("With node: the package, when a library graph's name is in several")},
             {"nodes", schema::array(schema::object({{"node", schema::string("The node's name")},
                                                   {"package", schema::string("Its package, when a name is in several")}},
                                                  {"node"}),
                                     "Instead of a search: several nodes in full in one call (up to 8)")},
             {"limit", schema::integer("At most this many results (default 20)", 1, 100)}});
    }
    if (tool == "designer.edit_graph") {
        json edit = schema::object({{"op", schema::string("The edit",
                                                          {"set_param", "set_default", "add_node", "remove_node", "connect",
                                                           "disconnect", "expose_input", "expose_output", "bind_param", "remove_output"})}},
                                   {"op"}, true);
        edit["description"] =
            "One edit, an object with \"op\" and: set_param {node, name, value}; set_default {setting, value}; add_node "
            "{type (atomic) or library (+ package), as, params {name: value}, inputs {input: \"node\" or \"node.output\"}}; "
            "remove_node {node}; connect {node, input, from}; disconnect {node, input}; expose_input {id, type (float, "
            "float2..4, int, bool, image_color, image_gray), default, min, max, group, as}; expose_output {id, from, usage}; remove_output {id} (an exposed output goes with its output node); "
            "bind_param {node, name, setting} (the node's setting follows an exposed setting). A node is its id from "
            "designer.inspect_graph, or the name given with \"as\" earlier in the same call.";
        return schema::object(
            {{"sbs", schema::string("The graph to edit: an .sbs under art/src (\"art/src/designer/tiles.sbs\")")},
             {"name", nameSchema("Instead of sbs: make a new empty graph called this, art/src/designer/<name>.sbs "
                                 "(refused when it exists), and edit it.")},
             {"graph", schema::string("Which graph of a package with several (its identifier)")},
             {"edits", schema::array(edit, "The edits, applied in order; the first that cannot be applied stops the call and "
                                           "nothing is written")},
             {"check", schema::boolean("Only check the edits and report: write and compile nothing (default false)")},
             {"render", schema::boolean("After compiling, render the graph small and report what each output looks like and "
                                        "whether it changed (default true)")}},
            {"edits"});
    }
    if (tool == "designer.search_docs") {
        return schema::object(
            {{"query", schema::string("Words to search for (\"paraminput defaultWidget\", \"compInstance outputBridging\", "
                                      "\"clouds\")")},
             {"section", schema::string("Optional: only this part of the docs",
                                        {"reference", "python", "samples", "templates", "library"})},
             {"maxResults", schema::integer("At most this many pages (default 10)", 1, 50)}},
            {"query"});
    }
    if (tool == "designer.read_doc") {
        return schema::object({{"page", schema::string("A page from designer.search_docs (\"reference/sbs_reference\", "
                                                       "\"library/clouds_1\")")},
                               {"offset", schema::integer("Optional: where to continue a long page (its nextOffset)", 0,
                                                          100000000)}},
                              {"page"});
    }
    if (tool == "designer.bake_mesh_maps") {
        json maps = schema::array(
            schema::string("A map", {"ambientOcclusion", "curvature", "thickness", "worldNormal", "position"}),
            "Which maps (default ambientOcclusion and curvature). worldNormal and position feed a generator's "
            "world_space_normals and position inputs (triplanar grunge).");
        return schema::object(
            {{"mesh", schema::string("The low-poly model to bake for, inside the project: GLB, FBX or OBJ with UVs "
                                     "(\"art/work/crate/mesh_low.glb\")")},
             {"high", schema::string("Optional: a high-poly model of the same object to bake detail from")},
             {"asset", nameSchema("The asset's name: maps go to art/work/<asset>/maps/<asset>_<map>.png.")},
             {"maps", maps},
             {"size", schema::integer("Width and height in pixels, a power of two (default 1024)", kMinSize, kMaxSize)}},
            {"mesh", "asset"});
    }
    if (tool == "designer.blend_maps") {
        const auto mapSet = [](const char* what) {
            json set = schema::object({}, {}, true);
            set["description"] = std::string(what) +
                                 ": map name to PNG inside the project, as designer.render's result lists them (baseColor, "
                                 "orm, normal, height, emissive, opacity)";
            return set;
        };
        return schema::object(
            {{"name", nameSchema("What to call the result: the start of every file name.")},
             {"asset", nameSchema("Optional: the model the maps are for, so they go to art/work/<asset>/maps/ instead of "
                                  "art/materials/<name>/.")},
             {"under", mapSet("The map set where the mask is black")},
             {"over", mapSet("The map set where the mask is white (the wear, the dirt)")},
             {"mask", schema::string("A greyscale PNG inside the project, the size of the maps: a generator's output "
                                     "(\"art/work/crate/maps/crate_wear_output.png\")")},
             {"strength", schema::number("How much of the over set shows where the mask is white, 0..1 (default 1)", 0.0, 1.0)},
             {"invert", schema::boolean("Swap black and white in the mask (default false)")}},
            {"name", "under", "over", "mask"});
    }
    return schema::object({});
}

int log2Size(int size) {
    int l = 0;
    while ((1 << (l + 1)) <= size) {
        ++l;
    }
    return l;
}

bool powerOfTwo(int v) { return v > 0 && (v & (v - 1)) == 0; }

// One process, waited for; stdout and stderr to files. The group is killed on cancel or time-out, and whatever left it is
// found by the run's `mark` and killed when the run is over.
Result<int> spawnAndWait(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                         const fs::path& outFile, const fs::path& errFile, std::chrono::milliseconds timeout,
                         const std::function<bool()>& cancelled, const std::string& mark, pid_t& running,
                         std::string& runningMark, std::mutex& runningMutex, bool& cutOff,
                         bool& timedOut) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, outFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, errFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
    posix_spawn_file_actions_addchdir(&actions, cwd.c_str());
#else
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<std::string> a = argv;
    std::vector<std::string> e = env;
    std::vector<char*> ca;
    for (std::string& s : a) {
        ca.push_back(s.data());
    }
    ca.push_back(nullptr);
    std::vector<char*> ce;
    for (std::string& s : e) {
        ce.push_back(s.data());
    }
    ce.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, a[0].c_str(), &actions, &attr, ca.data(), ce.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        return fail("cannot start '{}': {}", a[0], std::strerror(rc));
    }
    {
        const std::lock_guard lock(runningMutex);
        running = pid;
        runningMark = mark;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    bool killed = false;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            break;
        }
        if (!killed) {
            if (cancelled && cancelled()) {
                cutOff = true;
            } else if (std::chrono::steady_clock::now() > deadline) {
                timedOut = true;
            }
            if (cutOff || timedOut) {
                (void)::killpg(pid, SIGKILL);
                killed = true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    {
        const std::lock_guard lock(runningMutex);
        (void)::killpg(pid, SIGKILL); // anything it left behind in its group
        if (running == pid) {
            running = -1;
        } else if (running == -2) {
            cutOff = true; // cancelRunning() reached it
            running = -1;
        }
        runningMark.clear();
    }
    (void)stopRunProcesses(RunProcesses{.mark = mark});
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

std::vector<std::string> designerEnvironment(const fs::path& scratch) {
    return {
        "HOME=" + (scratch / "home").string(),
        "TMPDIR=" + (scratch / "tmp").string() + "/",
        "PATH=/usr/bin:/bin",
        "LANG=en_US.UTF-8",
    };
}

// Adobe's own folders, which a Designer run never opens.
std::vector<fs::path> adobeFolders(const fs::path& home) {
    return {home / "Library" / "Application Support" / "Adobe", home / "Documents" / "Adobe",
            home / "Library" / "Caches" / "Adobe"};
}

bool quotable(const std::string& s) {
    return std::none_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return c == '"' || c == '\\' || u < 0x20 || u == 0x7f;
    });
}

api::CallResult refused(ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), std::move(details)});
}

Result<scene::TextureData> loadMap(const fs::path& p) { return assets::loadImage(p, false); }

// An image a run of the renderer wrote (ai/run_files): never one a link stands in for.
Result<scene::TextureData> loadRunMap(const fs::path& p) {
    if (auto ok = checkRunFile(p); !ok) {
        return std::unexpected(ok.error());
    }
    return loadMap(p);
}

// Into the project's art folder: never through a link left there.
Result<void> savePng(const fs::path& project, const fs::path& p, const scene::TextureData& t) {
    if (auto ok = clearArtTarget(project, p); !ok) {
        return ok;
    }
    return assets::writePng(p, t.width, t.height, std::span<const std::uint8_t>(t.data.data(), t.data.size()));
}

Result<void> saveText(const fs::path& project, const fs::path& p, const std::string& text) {
    if (auto ok = clearArtTarget(project, p); !ok) {
        return ok;
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out.flush()) {
        return fail("cannot write '{}'", p.string());
    }
    return {};
}

Result<void> copyFile(const fs::path& project, const fs::path& from, const fs::path& to) {
    for (auto ok : {checkRunFile(from), clearArtTarget(project, to)}) {
        if (!ok) {
            return ok;
        }
    }
    std::error_code ec;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        return fail("cannot write '{}': {}", to.string(), ec.message());
    }
    return {};
}

json producedJson(const std::vector<ProducedFile>& produced) {
    json out = json::array();
    for (const ProducedFile& f : produced) {
        out.push_back(f.toJson());
    }
    return out;
}

} // namespace

// ---- finding ----------------------------------------------------------------------------------------------------------

fs::path designerTool(const fs::path& app, std::string_view tool) { return app / "Contents" / "MacOS" / std::string(tool); }

fs::path locateDesigner(std::string_view configured) {
    const fs::path app = configured.empty() ? fs::path(kDesignerDefaultApp) : fs::path(std::string(configured));
    return executable(designerTool(app, "sbsrender")) ? app : fs::path{};
}

fs::path locatePainterAssets(std::string_view configured) {
    const fs::path dir = configured.empty() ? fs::path(kPainterDefaultAssets) : fs::path(std::string(configured));
    std::error_code ec;
    return fs::is_directory(dir, ec) ? dir : fs::path{};
}

std::vector<LibraryMaterial> listMaterialLibrary(const fs::path& root, const std::vector<std::string>& extensions) {
    std::vector<LibraryMaterial> out;
    if (root.empty()) {
        return out;
    }
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string leaf = it->path().filename().string();
        if (leaf.empty() || leaf.front() == '.') { // hidden folders (.alg_meta) and files (._name) are not materials
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        // A link is never followed: a material is a plain file of the library itself.
        if (it->symlink_status(ec).type() != fs::file_type::regular) {
            continue;
        }
        const std::string ext = lower(it->path().extension().string());
        if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end()) {
            continue;
        }
        const fs::path rel = it->path().parent_path().lexically_relative(root);
        LibraryMaterial m;
        m.name = it->path().stem().string();
        m.folders = rel == fs::path(".") ? std::string{} : rel.generic_string();
        m.group = rel == fs::path(".") ? std::string{} : it->path().parent_path().filename().string();
        m.file = it->path();
        out.push_back(std::move(m));
    }
    std::sort(out.begin(), out.end(), [](const LibraryMaterial& a, const LibraryMaterial& b) {
        return std::tie(a.group, a.name, a.folders) < std::tie(b.group, b.name, b.folders);
    });
    return out;
}

std::string designerVersion(const fs::path& app) {
    const std::string plist = readCapped(app / "Contents" / "Info.plist", 256u << 10);
    const std::size_t key = plist.find("<key>CFBundleShortVersionString</key>");
    if (key == std::string::npos) {
        return {};
    }
    const std::size_t open = plist.find("<string>", key);
    const std::size_t close = plist.find("</string>", open);
    if (open == std::string::npos || close == std::string::npos) {
        return {};
    }
    return trim(std::string_view(plist).substr(open + 8, close - open - 8));
}

// ---- sbsrender's reports ----------------------------------------------------------------------------------------------

int SbsarInput::arity() const {
    if (type.size() > 5 && (type.rfind("FLOAT", 0) == 0 || type.rfind("INTEGER", 0) == 0)) {
        const char last = type.back();
        if (last >= '1' && last <= '4') {
            return last - '0';
        }
    }
    return 0;
}

bool SbsarInput::isInteger() const { return type.rfind("INTEGER", 0) == 0; }

const SbsarInput* SbsarGraph::input(std::string_view id) const {
    for (const SbsarInput& i : inputs) {
        if (i.id == id) {
            return &i;
        }
    }
    return nullptr;
}

const SbsarOutput* SbsarGraph::output(std::string_view id) const {
    for (const SbsarOutput& o : outputs) {
        if (o.id == id) {
            return &o;
        }
    }
    return nullptr;
}

json SbsarGraph::toJson() const {
    json settings = json::array();
    json images = json::array();
    for (const SbsarInput& i : inputs) {
        if (i.isImage()) {
            images.push_back(i.id);
        } else {
            settings.push_back(json{{"id", i.id}, {"type", i.type}});
        }
    }
    json outs = json::array();
    for (const SbsarOutput& o : outputs) {
        const std::string suffix = mapSuffixForUsage(o.usage);
        outs.push_back(json{{"id", o.id}, {"usage", o.usage}, {"map", suffix.empty() ? o.id : suffix}});
    }
    return json{{"graph", name}, {"url", url}, {"settings", settings}, {"imageInputs", images}, {"outputs", outs},
                {"presets", presets}};
}

Result<std::vector<SbsarGraph>> parseSbsrenderInfo(std::string_view text) {
    std::vector<SbsarGraph> graphs;
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim(line);
        if (t.rfind("GRAPH-URL ", 0) == 0) {
            SbsarGraph g;
            g.url = trim(t.substr(10));
            const std::size_t slash = g.url.find_last_of('/');
            g.name = slash == std::string::npos ? g.url : g.url.substr(slash + 1);
            graphs.push_back(std::move(g));
            continue;
        }
        if (graphs.empty()) {
            continue;
        }
        SbsarGraph& g = graphs.back();
        if (t.rfind("INPUT ", 0) == 0) {
            std::istringstream words(t.substr(6));
            SbsarInput i;
            words >> i.id >> i.type;
            if (!i.id.empty() && i.id.front() != '$') {
                g.inputs.push_back(std::move(i));
            }
        } else if (t.rfind("OUTPUT ", 0) == 0) {
            std::istringstream words(t.substr(7));
            SbsarOutput o;
            words >> o.id >> o.usage;
            if (!o.id.empty()) {
                g.outputs.push_back(std::move(o));
            }
        } else if (t.rfind("PRESET ", 0) == 0) {
            g.presets.push_back(trim(t.substr(7)));
        }
    }
    if (graphs.empty()) {
        return fail("the renderer described no graph in this file");
    }
    return graphs;
}

Result<std::vector<RenderedOutput>> parseSbsrenderResult(std::string_view text) {
    // The report is the JSON array after the log lines: from the first line that is exactly "[".
    std::size_t start = std::string_view::npos;
    for (std::size_t p = 0; p < text.size();) {
        const std::size_t nl = text.find('\n', p);
        const std::string_view l = text.substr(p, nl == std::string_view::npos ? std::string_view::npos : nl - p);
        if (trim(l) == "[") {
            start = p;
            break;
        }
        if (nl == std::string_view::npos) {
            break;
        }
        p = nl + 1;
    }
    if (start == std::string_view::npos) {
        return fail("the renderer printed no report");
    }
    json report = json::parse(text.substr(start), nullptr, false);
    if (report.is_discarded() || !report.is_array()) {
        return fail("the renderer's report is not JSON");
    }
    std::vector<RenderedOutput> out;
    for (const json& g : report) {
        for (const json& o : g.value("outputs", json::array())) {
            RenderedOutput r;
            r.graph = g.value("identifier", std::string{});
            r.id = o.value("identifier", std::string{});
            for (const json& u : o.value("usages", json::array())) {
                if (u.is_string()) {
                    r.usages.push_back(u.get<std::string>());
                }
            }
            r.file = o.value("value", std::string{});
            if (!r.id.empty() && !r.file.empty()) {
                out.push_back(std::move(r));
            }
        }
    }
    return out;
}

// ---- the maps ---------------------------------------------------------------------------------------------------------

const char* normalConventionName(NormalConvention c) {
    switch (c) {
    case NormalConvention::OpenGL:
        return "opengl";
    case NormalConvention::DirectX:
        return "directx";
    case NormalConvention::Unknown:
        break;
    }
    return "unknown";
}

NormalConvention measureNormalConvention(const scene::TextureData& normal, const scene::TextureData& height) {
    if (normal.width != height.width || normal.height != height.height || normal.width < 8 || normal.height < 8 ||
        normal.bytesPerPixel() != 4 || height.bytesPerPixel() != 4 || normal.data.size() < normal.width * normal.height * 4u ||
        height.data.size() < height.width * height.height * 4u) {
        return NormalConvention::Unknown;
    }
    const std::uint32_t w = normal.width;
    const std::uint32_t h = normal.height;
    const std::uint32_t step = std::max<std::uint32_t>(1, std::min(w, h) / 256);
    double sg = 0, sd = 0, sgg = 0, sdd = 0, sgd = 0;
    double n = 0;
    for (std::uint32_t y = 1; y + 1 < h; y += step) {
        for (std::uint32_t x = 0; x < w; x += step) {
            const double g = normal.data[(static_cast<std::size_t>(y) * w + x) * 4 + 1] / 255.0 * 2.0 - 1.0;
            const double below = height.data[(static_cast<std::size_t>(y + 1) * w + x) * 4];
            const double above = height.data[(static_cast<std::size_t>(y - 1) * w + x) * 4];
            const double d = (below - above) / 255.0; // + : the surface rises toward the bottom of the image
            sg += g;
            sd += d;
            sgg += g * g;
            sdd += d * d;
            sgd += g * d;
            n += 1;
        }
    }
    const double cov = sgd / n - (sg / n) * (sd / n);
    const double vg = sgg / n - (sg / n) * (sg / n);
    const double vd = sdd / n - (sd / n) * (sd / n);
    if (vg <= 1e-9 || vd <= 1e-12) {
        return NormalConvention::Unknown;
    }
    const double r = cov / std::sqrt(vg * vd);
    if (r > 0.2) {
        return NormalConvention::OpenGL;
    }
    if (r < -0.2) {
        return NormalConvention::DirectX;
    }
    return NormalConvention::Unknown;
}

void flipNormalGreen(scene::TextureData& normal) {
    if (normal.bytesPerPixel() != 4) {
        return;
    }
    for (std::size_t i = 1; i < normal.data.size(); i += 4) {
        normal.data[i] = static_cast<std::uint8_t>(255 - normal.data[i]);
    }
}

Result<scene::TextureData> packOrm(const scene::TextureData* occlusion, const scene::TextureData* roughness,
                                   const scene::TextureData* metallic, const scene::TextureData* glossiness) {
    const scene::TextureData* first = nullptr;
    for (const scene::TextureData* t : {occlusion, roughness, metallic, glossiness}) {
        if (t == nullptr) {
            continue;
        }
        if (t->bytesPerPixel() != 4) {
            return fail("a map to pack is not 8-bit");
        }
        if (first == nullptr) {
            first = t;
        } else if (t->width != first->width || t->height != first->height) {
            return fail("the maps to pack differ in size ({}x{} and {}x{})", first->width, first->height, t->width, t->height);
        }
    }
    if (first == nullptr) {
        return fail("there is no occlusion, roughness or metallic map to pack");
    }
    scene::TextureData out;
    out.width = first->width;
    out.height = first->height;
    out.format = scene::TextureFormat::Rgba8Unorm;
    out.data.resize(static_cast<std::size_t>(out.width) * out.height * 4);
    for (std::size_t p = 0, n = static_cast<std::size_t>(out.width) * out.height; p < n; ++p) {
        out.data[p * 4 + 0] = occlusion != nullptr ? occlusion->data[p * 4] : 255;
        out.data[p * 4 + 1] = roughness != nullptr    ? roughness->data[p * 4]
                              : glossiness != nullptr ? static_cast<std::uint8_t>(255 - glossiness->data[p * 4])
                                                      : 255;
        out.data[p * 4 + 2] = metallic != nullptr ? metallic->data[p * 4] : 0;
        out.data[p * 4 + 3] = 255;
    }
    return out;
}

std::string mapSuffixForUsage(std::string_view usage) {
    if (usage == "baseColor" || usage == "diffuse") {
        return usage == "baseColor" ? "baseColor" : std::string{};
    }
    if (usage == "ambientOcclusion" || usage == "roughness" || usage == "metallic" || usage == "glossiness") {
        return "orm";
    }
    if (usage == "normal" || usage == "emissive" || usage == "height" || usage == "opacity") {
        return std::string(usage);
    }
    return {};
}

// ---- an agent-written graph -------------------------------------------------------------------------------------------

namespace {

struct XmlFault {
    std::size_t line = 0;
    std::string what;
};

// One reference an .sbs makes to a file: a dependency's filename or a resource's filepath, with its line.
struct SbsReference {
    std::string element;
    std::string value;
    std::size_t line = 0;
};

bool xmlNameChar(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_' || c == '-' || c == '.' || c == ':' || u >= 0x80;
}

// `&...;` at text[i]: a known entity or a character reference. Returns its length, or 0 when it is not one.
std::size_t entityLength(std::string_view text, std::size_t i) {
    const std::size_t end = text.find(';', i);
    if (end == std::string_view::npos || end - i > 12) {
        return 0;
    }
    const std::string_view name = text.substr(i + 1, end - i - 1);
    if (name == "amp" || name == "lt" || name == "gt" || name == "quot" || name == "apos") {
        return end - i + 1;
    }
    if (name.size() >= 2 && name[0] == '#') {
        const bool hex = name[1] == 'x' || name[1] == 'X';
        const std::string_view digits = name.substr(hex ? 2 : 1);
        if (digits.empty()) {
            return 0;
        }
        for (const char c : digits) {
            if (!(hex ? std::isxdigit(static_cast<unsigned char>(c)) : std::isdigit(static_cast<unsigned char>(c)))) {
                return 0;
            }
        }
        return end - i + 1;
    }
    return 0;
}

std::string decodeEntities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        const std::size_t n = entityLength(s, i);
        if (n == 0) {
            out += s[i];
            continue;
        }
        const std::string_view name = s.substr(i + 1, n - 2);
        if (name == "amp") {
            out += '&';
        } else if (name == "lt") {
            out += '<';
        } else if (name == "gt") {
            out += '>';
        } else if (name == "quot") {
            out += '"';
        } else if (name == "apos") {
            out += '\'';
        } else {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const unsigned long cp = std::strtoul(std::string(name.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10);
            if (cp < 0x80) {
                out += static_cast<char>(cp);
            } else if (cp < 0x800) {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out += static_cast<char>(0xE0 | (cp >> 12));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }
        i += n - 1;
    }
    return out;
}

// A strict, small XML reader: enough to say whether a file is well-formed, which element is the root, and what the
// file-naming elements of an .sbs hold. No DOCTYPE, so no entity of the file's own: nothing is expanded or fetched.
std::optional<XmlFault> scanXml(std::string_view x, std::string& root, std::vector<SbsReference>& refs) {
    std::size_t line = 1;
    std::size_t i = 0;
    std::vector<std::string> stack;
    bool rootSeen = false;
    const auto advance = [&](std::size_t to) {
        for (; i < to && i < x.size(); ++i) {
            if (x[i] == '\n') {
                ++line;
            }
        }
    };
    const auto fault = [&](std::string what) { return XmlFault{line, std::move(what)}; };
    // A byte order mark is allowed.
    if (x.substr(0, 3) == "\xEF\xBB\xBF") {
        i = 3;
    }
    while (i < x.size()) {
        const char c = x[i];
        if (c != '<') {
            if (c == '&') {
                if (entityLength(x, i) == 0) {
                    return fault("a '&' that starts no entity (write &amp;)");
                }
            } else if (stack.empty() && !std::isspace(static_cast<unsigned char>(c))) {
                return fault("text outside the root element");
            }
            advance(i + 1);
            continue;
        }
        const std::string_view rest = x.substr(i);
        if (rest.substr(0, 4) == "<!--") {
            const std::size_t end = x.find("-->", i + 4);
            if (end == std::string_view::npos) {
                return fault("a comment that is never closed");
            }
            advance(end + 3);
            continue;
        }
        if (rest.substr(0, 9) == "<![CDATA[") {
            if (stack.empty()) {
                return fault("CDATA outside the root element");
            }
            const std::size_t end = x.find("]]>", i + 9);
            if (end == std::string_view::npos) {
                return fault("a CDATA section that is never closed");
            }
            advance(end + 3);
            continue;
        }
        if (rest.substr(0, 2) == "<!") {
            return fault(rest.substr(0, 9) == "<!DOCTYPE" ? "a DOCTYPE: an .sbs has none, and none is read"
                                                          : "a declaration (<!...): an .sbs has none");
        }
        if (rest.substr(0, 2) == "<?") {
            const std::size_t end = x.find("?>", i + 2);
            if (end == std::string_view::npos) {
                return fault("a processing instruction that is never closed");
            }
            advance(end + 2);
            continue;
        }
        const bool closing = rest.substr(0, 2) == "</";
        std::size_t j = i + (closing ? 2 : 1);
        const std::size_t nameStart = j;
        while (j < x.size() && xmlNameChar(x[j])) {
            ++j;
        }
        const std::string name(x.substr(nameStart, j - nameStart));
        if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0])) || name[0] == '-' || name[0] == '.') {
            return fault("a '<' that starts no element (write &lt;)");
        }
        if (closing) {
            while (j < x.size() && std::isspace(static_cast<unsigned char>(x[j]))) {
                ++j;
            }
            if (j >= x.size() || x[j] != '>') {
                return fault(fmt::format("</{}> is not closed with '>'", name));
            }
            if (stack.empty() || stack.back() != name) {
                return fault(stack.empty() ? fmt::format("</{}> closes nothing", name)
                                           : fmt::format("</{}> where </{}> was expected", name, stack.back()));
            }
            stack.pop_back();
            advance(j + 1);
            continue;
        }
        if (stack.empty()) {
            if (rootSeen) {
                return fault("a second root element: an .sbs has one, <package>");
            }
            rootSeen = true;
            root = name;
        }
        const std::size_t tagLine = line;
        std::set<std::string> seen;
        bool selfClosing = false;
        for (;;) {
            const std::size_t ws = j;
            while (j < x.size() && std::isspace(static_cast<unsigned char>(x[j]))) {
                ++j;
            }
            if (j >= x.size()) {
                return fault(fmt::format("<{}> is never closed with '>'", name));
            }
            if (x[j] == '>') {
                break;
            }
            if (x[j] == '/' && j + 1 < x.size() && x[j + 1] == '>') {
                selfClosing = true;
                ++j;
                break;
            }
            if (j == ws) {
                return fault(fmt::format("<{}> has no space before an attribute", name));
            }
            const std::size_t an = j;
            while (j < x.size() && xmlNameChar(x[j])) {
                ++j;
            }
            const std::string attr(x.substr(an, j - an));
            if (attr.empty()) {
                return fault(fmt::format("<{}> has a stray '{}'", name, std::string(1, x[j])));
            }
            while (j < x.size() && std::isspace(static_cast<unsigned char>(x[j]))) {
                ++j;
            }
            if (j >= x.size() || x[j] != '=') {
                return fault(fmt::format("the attribute {} of <{}> has no value", attr, name));
            }
            ++j;
            while (j < x.size() && std::isspace(static_cast<unsigned char>(x[j]))) {
                ++j;
            }
            if (j >= x.size() || (x[j] != '"' && x[j] != '\'')) {
                return fault(fmt::format("the value of {} in <{}> is not in quotes", attr, name));
            }
            const char q = x[j];
            const std::size_t vs = j + 1;
            const std::size_t ve = x.find(q, vs);
            if (ve == std::string_view::npos) {
                return fault(fmt::format("the value of {} in <{}> is never closed", attr, name));
            }
            const std::string_view value = x.substr(vs, ve - vs);
            for (std::size_t k = 0; k < value.size(); ++k) {
                if (value[k] == '<') {
                    return fault(fmt::format("a '<' inside the value of {} in <{}> (write &lt;)", attr, name));
                }
                if (value[k] == '&' && entityLength(value, k) == 0) {
                    return fault(fmt::format("a '&' that starts no entity in the value of {} in <{}> (write &amp;)", attr, name));
                }
            }
            if (!seen.insert(attr).second) {
                return fault(fmt::format("<{}> has the attribute {} twice", name, attr));
            }
            // The elements that name a file: a dependency's filename, a resource's filepath (and any element that
            // holds a URL to a file).
            if (attr == "v" && ((name == "filename" && !stack.empty() && stack.back() == "dependency") ||
                                (name == "filepath"))) {
                refs.push_back(SbsReference{name, decodeEntities(value), tagLine});
            } else if (attr == "v" && lower(std::string(value.substr(0, 5))) == "file:") {
                refs.push_back(SbsReference{name, decodeEntities(value), tagLine});
            }
            j = ve + 1;
        }
        if (!selfClosing) {
            stack.push_back(name);
        }
        advance(j + 1);
    }
    if (!stack.empty()) {
        return fault(fmt::format("<{}> is never closed", stack.back()));
    }
    if (!rootSeen) {
        return XmlFault{line, "no element at all"};
    }
    return std::nullopt;
}

} // namespace

Result<void> checkSbsGraph(std::string_view xml, const fs::path& sbsFile, const fs::path& project) {
    if (xml.size() > kSbsMaxBytes) {
        return fail("the graph is {:.1f} MB; designer.cook takes at most {} MB", static_cast<double>(xml.size()) / (1 << 20),
                    kSbsMaxBytes >> 20);
    }
    if (trim(xml).empty()) {
        return fail("the graph is empty");
    }
    if (trim(xml).front() != '<') {
        return fail("the graph is not XML: an .sbs is the XML Designer saves, starting <?xml ...?> then <package>");
    }
    std::string root;
    std::vector<SbsReference> refs;
    if (const auto f = scanXml(xml, root, refs)) {
        return fail("the graph is not well-formed XML: line {}: {}", f->line, f->what);
    }
    if (root != "package") {
        return fail("the root element is <{}>; an .sbs has one root, <package>", root);
    }
    const fs::path proj = resolvedPath(project);
    const fs::path base = resolvedPath(sbsFile).parent_path();
    for (const SbsReference& r : refs) {
        const std::string& v = r.value;
        const auto refused = [&](const std::string& why) {
            return fail("line {}: <{} v=\"{}\"> {}", r.line, r.element, v, why);
        };
        // A `..` step, either slash.
        {
            std::string norm = v;
            std::replace(norm.begin(), norm.end(), '\\', '/');
            std::istringstream parts(norm);
            std::string part;
            while (std::getline(parts, part, '/')) {
                if (part == "..") {
                    return refused("steps out with '..': refer to Designer's packages as sbs://<name>.sbs, or to a file "
                                   "in the project from below the graph's folder");
                }
            }
        }
        if (v == "?himself" || v.empty()) {
            continue;
        }
        const std::string scheme = lower(v.substr(0, v.find(':') == std::string::npos ? 0 : v.find(':') + 1));
        if (scheme == "sbs:") {
            if (v.rfind("sbs://", 0) != 0) {
                return refused("is not a Designer package (sbs://<name>.sbs)");
            }
            continue;
        }
        if (!scheme.empty() && scheme.size() > 2) { // "c:" would be a drive, which macOS has not
            return refused(fmt::format("refers through {}; only Designer's own packages (sbs://) and files in the project "
                                       "are allowed",
                                       scheme));
        }
        const fs::path given{v};
        const fs::path full = resolvedPath(given.is_absolute() ? given : base / given);
        if (!inside(full, proj)) {
            return refused("is outside the project: only Designer's own packages (sbs://) and files in the project are "
                           "allowed");
        }
    }
    return {};
}

// The identifiers of the graphs a .sbs holds, in order.
static std::vector<std::string> graphIdsOf(const std::string& xml) {
    std::vector<std::string> ids;
    for (std::size_t at = xml.find("<graph>"); at != std::string::npos; at = xml.find("<graph>", at + 1)) {
        const std::size_t end = xml.find("</graph>", at);
        const std::size_t tag = xml.find("<identifier v=\"", at);
        if (tag == std::string::npos || (end != std::string::npos && tag > end)) {
            continue;
        }
        const std::size_t from = tag + 15;
        const std::size_t close = xml.find('"', from);
        if (close != std::string::npos && close > from) {
            ids.push_back(xml.substr(from, close - from));
        }
    }
    return ids;
}

std::string tidyCookerMessage(const std::string& out, const std::string& err, const fs::path& project,
                              const fs::path& packages, bool withWarnings) {
    // The error blocks: a line tagged [ERROR], and the untagged lines that continue it.
    struct Kept {
        std::string text;
        bool detail; // continues the line before it
    };
    std::vector<Kept> lines;
    std::vector<Kept> generic;
    bool inError = false;
    std::istringstream all(err + "\n" + out);
    std::string raw;
    std::vector<std::pair<std::string, std::string>> paths; // prefix -> what to write instead
    for (const fs::path& p : {resolvedPath(project), project}) {
        if (!p.empty()) {
            paths.emplace_back(p.string() + "/", "");
        }
    }
    for (const fs::path& p : {resolvedPath(packages), packages}) {
        if (!p.empty()) {
            paths.emplace_back(p.string() + "/", "sbs://");
        }
    }
    static const std::regex kTag{R"(^(\[[A-Za-z]+\])(\[[^\]]*\])*)"};
    static const std::regex kLineCol{R"(\(line=(\d+), column=(\d+)\))"};
    while (std::getline(all, raw)) {
        std::smatch m;
        std::string line = raw;
        bool detail = true;
        if (std::regex_search(line, m, kTag, std::regex_constants::match_continuous)) {
            inError = lower(m.str(1)) == "[error]" || (withWarnings && lower(m.str(1)) == "[warning]");
            line = line.substr(static_cast<std::size_t>(m.length(0)));
            detail = !line.empty() && std::isspace(static_cast<unsigned char>(line.front()));
        }
        if (!inError) {
            continue;
        }
        line = trim(line);
        if (line.empty()) {
            continue;
        }
        for (const auto& [prefix, with] : paths) {
            for (std::size_t at = line.find(prefix); at != std::string::npos; at = line.find(prefix, at + with.size())) {
                line.replace(at, prefix.size(), with);
            }
        }
        line = std::regex_replace(line, kLineCol, "(line $1, column $2)");
        for (const char* noise : {" (uid=0)"}) {
            for (std::size_t at = line.find(noise); at != std::string::npos; at = line.find(noise)) {
                line.erase(at, std::strlen(noise));
            }
        }
        static const std::regex kCount{R"( \[\d+\]$)"}; // the warning's own copy of a line ends with a count
        line = std::regex_replace(line, kCount, "");
        if (lower(line).rfind("reading xml error:", 0) == 0) {
            line = trim(line.substr(18));
        }
        // Lines the cooker adds after every failure say nothing about this one.
        const std::string l = lower(line);
        if (l.find("failed to create package") != std::string::npos || l.find("cannot open the package") != std::string::npos ||
            l.find("cooking fail") != std::string::npos || l.find("built-in packages location") != std::string::npos ||
            l.rfind("xml read error", 0) == 0) {
            if (l.rfind("xml read error", 0) != 0) {
                generic.push_back(Kept{line, false});
            }
            continue;
        }
        const bool seen = std::any_of(lines.begin(), lines.end(), [&](const Kept& k) { return k.text == line; });
        if (!seen) {
            lines.push_back(Kept{line, detail && !lines.empty()});
        }
    }
    if (lines.empty()) {
        lines = generic;
    }
    // At most three problems, each with its details.
    std::string msg;
    std::size_t problems = 0;
    std::size_t total = 0;
    for (const Kept& k : lines) {
        total += k.detail ? 0 : 1;
    }
    for (const Kept& k : lines) {
        if (!k.detail) {
            ++problems;
        }
        if (problems > 3) {
            break;
        }
        std::string t = k.text;
        if (t.size() > 160) {
            t = t.substr(0, 157) + "...";
        }
        msg += msg.empty() ? t : (k.detail ? ": " : "; ") + t;
    }
    if (total > 3) {
        msg += fmt::format(" (and {} more)", total - 3);
    }
    return msg;
}

// ---- Designer's bundled docs ------------------------------------------------------------------------------------------

namespace {

constexpr std::size_t kDocPageCap = 24u << 10;

// An .sbs as a page: icon and thumbnail data left out, one element per line from the graph level down.
std::string sbsAsText(std::string text) {
    static const std::regex kData{R"(<strdata v="[^"]{64,}"/>)"};
    text = std::regex_replace(text, kData, "<strdata v=\"(image data left out)\"/>");
    std::string out;
    out.reserve(text.size() + text.size() / 16);
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '<' && i > 0 && text[i - 1] == '>' && i + 1 < text.size() && text[i + 1] != '/') {
            out += '\n';
        }
        out += text[i];
    }
    return out;
}

std::string firstMatch(const std::string& text, const std::regex& re) {
    std::smatch m;
    return std::regex_search(text, m, re) ? m.str(1) : std::string{};
}

} // namespace

fs::path designerResources(const fs::path& app) { return app / "Contents" / "Resources"; }

std::string htmlToText(std::string_view html) {
    std::string out;
    out.reserve(html.size() / 2);
    bool pre = false;
    bool space = false;
    const auto newline = [&] {
        while (!out.empty() && out.back() == ' ') {
            out.pop_back();
        }
        if (!out.empty() && out.back() != '\n') {
            out += '\n';
        }
        space = false;
    };
    std::size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            const std::size_t end = html.find('>', i);
            if (end == std::string_view::npos) {
                break;
            }
            std::string tag = lower(std::string(html.substr(i + 1, end - i - 1)));
            const bool closing = !tag.empty() && tag[0] == '/';
            std::string name = tag.substr(closing ? 1 : 0);
            name = name.substr(0, name.find_first_of(" \t\n/"));
            if (!closing && (name == "script" || name == "style")) {
                const std::size_t close = lower(std::string(html.substr(end))).find("</" + name);
                i = close == std::string::npos ? html.size() : end + close;
                const std::size_t gt = html.find('>', i);
                i = gt == std::string_view::npos ? html.size() : gt + 1;
                continue;
            }
            if (name == "pre") {
                pre = !closing;
                newline();
            } else if (name == "br" || name == "p" || name == "div" || name == "li" || name == "tr" || name == "dt" ||
                       name == "dd" || name == "table" || name == "ul" || name == "ol" || name == "dl" ||
                       name == "section" || name == "title" ||
                       (name.size() == 2 && name[0] == 'h' && std::isdigit(static_cast<unsigned char>(name[1])))) {
                newline();
            } else if (name == "td" || name == "th") {
                out += ' ';
            }
            i = end + 1;
            continue;
        }
        if (html[i] == '&') {
            std::size_t n = entityLength(html, i);
            std::string named;
            if (n == 0) {
                const std::size_t semi = html.find(';', i);
                if (semi != std::string_view::npos && semi - i <= 8) {
                    named = std::string(html.substr(i + 1, semi - i - 1));
                    static const std::map<std::string, std::string> kNamed{
                        {"nbsp", " "}, {"mdash", "—"}, {"ndash", "–"}, {"hellip", "…"}, {"para", "¶"},
                        {"copy", "©"}, {"rsquo", "’"}, {"lsquo", "‘"}, {"rdquo", "”"},
                        {"ldquo", "“"}};
                    const auto it = kNamed.find(named);
                    if (it != kNamed.end()) {
                        out += it->second;
                        space = false;
                        i = semi + 1;
                        continue;
                    }
                }
                out += '&';
                ++i;
                continue;
            }
            out += decodeEntities(html.substr(i, n));
            space = false;
            i += n;
            continue;
        }
        const char c = html[i];
        if (pre) {
            out += c;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (!out.empty() && out.back() != '\n' && !space) {
                out += ' ';
                space = true;
            }
        } else {
            out += c;
            space = false;
        }
        ++i;
    }
    // At most one blank line in a row.
    std::string tidy;
    tidy.reserve(out.size());
    int newlines = 0;
    for (const char c : out) {
        newlines = c == '\n' ? newlines + 1 : 0;
        if (newlines <= 2) {
            tidy += c;
        }
    }
    return trim(tidy);
}

const std::vector<std::string>& DesignerDocs::sections() {
    static const std::vector<std::string> s{"reference", "python", "samples", "templates", "library"};
    return s;
}

Result<void> DesignerDocs::load() {
    // Under mutex_.
    if (loaded_) {
        return {};
    }
    std::error_code ec;
    const auto add = [&](Page p) {
        p.lower = lower(p.path + "\n" + p.title + "\n" + p.text);
        byPath_[p.path] = pages_.size();
        pages_.push_back(std::move(p));
    };
    const fs::path ref = dir_ / "documentation" / "sbs_reference.md";
    if (fs::is_regular_file(ref, ec)) {
        add(Page{"reference/sbs_reference", "The .sbs file format (XML)", ref, readCapped(ref, 4u << 20), {}, false});
    }
    const fs::path html = dir_ / "documentation" / "pythonapi" / "html";
    if (fs::is_directory(html, ec)) {
        static const std::regex kTitle{R"(<title>([^<]*)</title>)", std::regex::icase};
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(html, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            const std::string first = it->path().lexically_relative(html).begin()->string();
            if (it->is_directory() && (first == "_sources" || first == "_static" || first.front() == '.')) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file() && it->path().extension() == ".html") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            const fs::path rel = f.lexically_relative(html);
            const std::string name = rel.generic_string();
            if (name == "genindex.html" || name == "search.html" || name == "py-modindex.html") {
                continue;
            }
            std::string relPath = fs::path(rel).replace_extension().generic_string();
            if (relPath.rfind("pythonapi/", 0) == 0) {
                relPath = relPath.substr(10);
            }
            const std::string raw = readCapped(f, 4u << 20);
            add(Page{"python/" + relPath, htmlToText(firstMatch(raw, kTitle)), f, htmlToText(raw), {}, false});
        }
    }
    const fs::path samples = dir_ / "python" / "samples";
    if (fs::is_directory(samples, ec)) {
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(samples, ec)) {
            if (e.is_regular_file() && e.path().extension() == ".py" && e.path().filename() != "__init__.py") {
                files.push_back(e.path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            add(Page{"samples/" + f.stem().string(), f.filename().string(), f, readCapped(f, 1u << 20), {}, false});
        }
    }
    static const std::regex kGraphId{R"(<graph>\s*<identifier v="([^"]*)\")"};
    static const std::regex kDescription{R"(<description v="([^"]*)\")"};
    static const std::regex kLabel{R"(<label v="([^"]*)\")"};
    const fs::path templates = dir_ / "templates";
    if (fs::is_directory(templates, ec)) {
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(templates, ec)) {
            if (e.is_regular_file() && e.path().extension() == ".sbs") {
                files.push_back(e.path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            Page p{"templates/" + f.stem().string(), {}, f, {}, {}, true};
            const std::string head = readCapped(f, 64u << 10);
            p.title = decodeEntities(firstMatch(head, kLabel));
            p.lower = lower(p.path + "\n" + p.title + "\n" + decodeEntities(firstMatch(head, kDescription)) + "\n" +
                            firstMatch(head, kGraphId));
            byPath_[p.path] = pages_.size();
            pages_.push_back(std::move(p));
        }
    }
    const fs::path packages = dir_ / "packages";
    if (fs::is_directory(packages, ec)) {
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(packages, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            if (it->is_regular_file() && it->path().extension() == ".sbs") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            Page p{"library/" + f.lexically_relative(packages).replace_extension().generic_string(), {}, f, {}, {}, true};
            // The graphs' names and the first description: what a search by surface or pattern needs, without reading
            // the library's 127 MB.
            const std::string head = readCapped(f, 64u << 10);
            std::string ids;
            for (std::sregex_iterator it(head.begin(), head.end(), kGraphId), end; it != end; ++it) {
                ids += (*it)[1].str() + " ";
            }
            p.title = decodeEntities(firstMatch(head, kLabel));
            p.lower = lower(p.path + "\n" + p.title + "\n" + ids + "\n" + decodeEntities(firstMatch(head, kDescription)));
            byPath_[p.path] = pages_.size();
            pages_.push_back(std::move(p));
        }
    }
    if (pages_.empty()) {
        return fail("Substance 3D Designer's documentation was not found in '{}'", dir_.string());
    }
    loaded_ = true;
    return {};
}

Result<json> DesignerDocs::search(const std::string& query, const std::string& section, int maxResults) {
    const std::lock_guard lock(mutex_);
    if (!section.empty() && std::find(sections().begin(), sections().end(), section) == sections().end()) {
        return fail("there is no section '{}': reference, python, samples, templates or library", section);
    }
    if (auto l = load(); !l) {
        return std::unexpected(l.error());
    }
    std::vector<std::string> words;
    {
        std::string w;
        for (const char c : query + " ") {
            const auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u) || c == '_' || c == '.' || c == '$') {
                w += static_cast<char>(std::tolower(u));
            } else if (!w.empty()) {
                while (!w.empty() && w.back() == '.') {
                    w.pop_back();
                }
                if (!w.empty()) {
                    words.push_back(w);
                }
                w.clear();
            }
        }
    }
    if (words.empty()) {
        return fail("the query has no words");
    }
    struct Hit {
        double score;
        std::size_t page;
    };
    std::vector<Hit> hits;
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        const Page& p = pages_[i];
        if (!section.empty() && p.path.rfind(section + "/", 0) != 0) {
            continue;
        }
        double score = 0;
        bool all = true;
        const std::string lowerTitle = lower(p.title);
        for (const std::string& w : words) {
            std::size_t count = 0;
            for (std::size_t at = p.lower.find(w); at != std::string::npos && count < 20; at = p.lower.find(w, at + w.size())) {
                ++count;
            }
            if (count == 0) {
                all = false;
                break;
            }
            score += static_cast<double>(count);
            if (lowerTitle.find(w) != std::string::npos) {
                score += 25;
            }
            if (p.path.find(w) != std::string::npos) {
                score += 15;
            }
        }
        if (all && score > 0) {
            hits.push_back({score, i});
        }
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    json out = json::array();
    for (std::size_t k = 0; k < hits.size() && static_cast<int>(k) < maxResults; ++k) {
        const Page& p = pages_[hits[k].page];
        std::string snippet;
        if (!p.lazy) {
            const std::string lowerText = lower(p.text);
            const std::size_t at = lowerText.find(words.front());
            if (at != std::string::npos) {
                const std::size_t from = at > 120 ? at - 120 : 0;
                snippet = p.text.substr(from, 300);
            }
        } else {
            snippet = p.lower.substr(p.lower.find('\n') + 1, 300);
        }
        out.push_back(json{{"page", p.path}, {"title", p.title}, {"snippet", snippet}});
    }
    return json{{"results", out}, {"total", hits.size()}};
}

Result<json> DesignerDocs::page(const std::string& path, std::size_t offset) {
    const std::lock_guard lock(mutex_);
    if (auto l = load(); !l) {
        return std::unexpected(l.error());
    }
    std::string key = path;
    for (const char* ext : {".html", ".md", ".py", ".sbs"}) {
        const std::size_t n = std::strlen(ext);
        if (key.size() > n && key.compare(key.size() - n, n, ext) == 0) {
            key.resize(key.size() - n);
        }
    }
    const auto it = byPath_.find(key);
    if (it == byPath_.end()) {
        return fail("there is no page '{}' in Designer's docs: find one with designer.search_docs", path);
    }
    Page& p = pages_[it->second];
    std::string text;
    if (p.lazy) {
        std::error_code ec;
        const std::uintmax_t bytes = fs::file_size(p.file, ec);
        // Read in place each time: the library is not kept in memory.
        text = sbsAsText(readCapped(p.file, ec ? 0 : static_cast<std::size_t>(std::min<std::uintmax_t>(bytes, 32u << 20))));
    } else {
        text = p.text;
    }
    const std::size_t from = std::min(offset, text.size());
    const std::string part = text.substr(from, kDocPageCap);
    const std::size_t next = from + part.size();
    return json{{"page", p.path}, {"title", p.title}, {"text", part},
                {"nextOffset", next < text.size() ? json(next) : json(nullptr)}};
}

// ---- the tools --------------------------------------------------------------------------------------------------------

const std::vector<DesignerToolSpec>& designerToolSpecs() {
    static const std::vector<DesignerToolSpec> specs{
        {"designer.list_materials", "List Substance materials",
         "The Substance materials Studio can render into texture maps: the ones in the person's own material library "
         "(source library: .sbsar files they downloaded; look here first), the ones in the project (art/materials, cooked "
         "graphs) and the ones Substance 3D Painter installs with itself (stone, metal, wood, fabric, ground, plastic, "
         "damage, procedural patterns, generators). Search by words or a group. Each entry's `material` is what "
         "designer.info and designer.render take.",
         true, false},
        {"designer.info", "Describe a Substance material",
         "One material's graphs, its settings (identifier and type: FLOAT1..4, INTEGER1..4, STRING), its image inputs, "
         "its presets and the maps it makes. Read this before designer.render: a setting name is never guessed. The "
         "renderer reports no ranges: most FLOAT1 settings are 0..1 amounts and colours are 0..1.",
         true, true},
        {"designer.render", "Render a Substance material to texture maps",
         "Render a material, with chosen settings, preset, seed and size, to texture maps in the project: "
         "art/materials/<name>/ for a material not tied to one model (tileable), or art/work/<asset>/maps/ for one "
         "model's. Files use the shared names <name>_baseColor.png, <name>_orm.png (R occlusion, G roughness, B "
         "metallic), <name>_normal.png (OpenGL, as AV Gen reads it), <name>_emissive.png, <name>_height.png. Runs on the "
         "CPU in AV Gen's sandbox, no window: about 15 s at 1024, a minute at 2048. Studio keeps the material and its "
         "settings as art/src/designer/<name>.recipe.json, the source: call designer.render again with its arguments "
         "to remake or vary the maps. Then put the maps on a model in Blender and export the GLB. A run is cut off when "
         "a show starts.",
         false, true},
        {"designer.cook", "Compile a Designer graph",
         "Compile an editable Designer graph (.sbs) into a material (.sbsar) in art/materials/<name>/, which "
         "designer.info and designer.render then take. Either write the graph: name and xml (the whole .sbs XML), which "
         "Studio keeps as art/src/designer/<name>.sbs, the source; or name one already under art/src with sbs. Only for "
         "a surface no library material can make. Studio checks the XML first (well-formed, at most 2 MB, files only "
         "from Designer's own packages, sbs://, or inside the project); a graph that does not compile comes back with "
         "the compiler's reason, often with the line and column. When the compiler reports an error but the material "
         "still renders, it is kept and the errors come back as warnings; graphs of a package that do not work are "
         "dropped and named in droppedGraphs, the working ones kept in graphs.",
         false, true},
        {"designer.bake_mesh_maps", "Bake maps from a model",
         "Bake ambient occlusion, curvature, thickness, world-space normals or position from a model in the project (GLB, "
         "FBX or OBJ with UVs), on the "
         "CPU, into art/work/<asset>/maps/<asset>_<map>.png. Feed them to a generator's image inputs with "
         "designer.render (edge wear, dirt in cavities) or use them directly in Blender.",
         false, true},
        {"designer.blend_maps", "Mix two texture map sets by a mask",
         "Mix two map sets by a greyscale mask: the under set where the mask is black, the over set where it is white "
         "(the normal map renormalised), into <name>_<map>.png in art/work/<asset>/maps/ or art/materials/<name>/. For "
         "wear that follows one model: bake ambientOcclusion and curvature with designer.bake_mesh_maps, render a "
         "generator such as painter:generators/mg_metal_edge_wear or mg_dirt with them as image inputs and maps "
         "[\"output\"], render the clean and the worn material at the same size, then blend them with the generator's "
         "output as the mask. Every map must be the mask's size. Runs in AV Gen on the CPU; Studio keeps the settings "
         "as art/src/designer/<name>.recipe.json.",
         false, false},
        {"designer.inspect_graph", "Read a Designer graph",
         "One Designer graph file (.sbs) as a compact map: for each graph its exposed settings (type, default, range), image "
         "inputs and outputs (with usage), and every node with its id, type, the settings set on it (\"=name\" when it follows "
         "an exposed setting), the node outputs it reads and its output ids; plus the problems Designer's compiler would not "
         "tell you (a connection to a node that does not exist, an input a node does not have, an image where a value is "
         "wanted, a loop, a misspelled setting, a value of the wrong type). Read this before designer.edit_graph, and to learn "
         "from one of Designer's own packages (\"designer:grunge_spots\"). A graph with many nodes comes in parts: pass "
         "nextNodeOffset as offset.",
         true, false},
        {"designer.node_catalogue", "Search the nodes a graph can use",
         "The nodes you can put in a Designer graph, read from the installed Designer: the atomic nodes (blend, levels, blur, "
         "gradient, warp, uniform colour, ...) and the library graphs (clouds, grunge, histogram scan, edge detect, ...). Search "
         "by words, or give node for one in full: its image inputs, its outputs and every setting with its type, default and "
         "choices. Use the names and setting names exactly as written, with designer.edit_graph.",
         true, false},
        {"designer.edit_graph", "Edit a Designer graph",
         "Change a graph under art/src in small, checked steps instead of rewriting its XML: set a node's setting, change an "
         "exposed setting's default, add or remove a node (an atomic node, or a library graph), connect or disconnect an "
         "input, expose a setting, an image input or an output, bind a node's setting to an exposed one. Studio checks the "
         "result itself (nodes and outputs that exist, inputs a node has, types that match, no loop, setting names and value "
         "types) and refuses an edit that would break the graph, saying why; nothing is written then. Otherwise the previous "
         "file is kept beside it as <name>.sbs1, the graph is compiled into art/materials/<name>/ and rendered small, and the "
         "result says what each output looks like and whether it changed: look at it, because a compile that succeeds does not "
         "mean the picture is right. With name instead of sbs it starts a new empty graph. With check true it only reports.",
         false, true},
        {"designer.search_docs", "Search Designer's docs",
         "Search the docs Substance 3D Designer installs, read in place: the .sbs graph format reference, the Python "
         "API, the Python samples that build graphs, the material templates and the library graphs (by name and "
         "description). Use it before writing a graph for designer.cook. Answers page names to read with "
         "designer.read_doc.",
         true, false},
        {"designer.read_doc", "Read a Designer docs page",
         "One page of Designer's installed docs, as text: the format reference (reference/sbs_reference), a Python API "
         "page, a sample, or a template or library graph's XML (templates/<name>, library/<name>) to model a graph on. "
         "A long page comes in parts: pass nextOffset as offset.",
         true, false},
    };
    return specs;
}

const DesignerToolSpec* findDesignerTool(std::string_view name) {
    for (const DesignerToolSpec& s : designerToolSpecs()) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

bool isDesignerTool(std::string_view name) { return findDesignerTool(name) != nullptr; }

std::vector<Tool> designerToolDefinitions() {
    std::vector<Tool> out;
    for (const DesignerToolSpec& s : designerToolSpecs()) {
        Tool t;
        t.definition.name = s.name;
        t.definition.title = s.title;
        t.definition.description = s.description;
        t.definition.inputSchema = inputSchemaFor(s.name);
        t.definition.annotations = !s.readOnly ? (s.launchesApp ? writeAnnotations() : blendAnnotations())
                                   : s.launchesApp ? infoAnnotations()
                                                   : listAnnotations();
        t.execute = [name = s.name](const json&, ToolContext&) {
            return ToolResult::failure(ToolErrorCode::Unavailable,
                                       fmt::format("'{}' runs only on AV Gen Studio's art lane, for its art agent", name));
        };
        out.push_back(std::move(t));
    }
    return out;
}

// ---- the lane ---------------------------------------------------------------------------------------------------------

AppStatus DesignerStatus::appStatus() const {
    AppStatus a;
    a.app = "designer";
    a.title = artAppTitle("designer");
    a.available = available;
    a.installed = installed;
    a.reason = reason;
    a.version = version;
    a.window = AppWindow::None;
    a.needsGpu = false;
    a.capabilities = capabilities;
    return a;
}

json DesignerStatus::toJson() const {
    return json{{"app", "designer"}, {"available", available}, {"installed", installed}, {"reason", reason},
                {"version", version}, {"capabilities", capabilities}};
}

DesignerLane::~DesignerLane() { stop(); }

void DesignerLane::configure(DesignerConfig config) {
    {
        const std::lock_guard lock(mutex_);
        if (config == config_) {
            return;
        }
    }
    stop();
    // The sandbox profile names the library: a path it cannot quote is left out rather than made to fail every run.
    if (!config.materialLibrary.empty() && !quotable(resolvedPath(config.materialLibrary).string())) {
        config.materialLibrary.clear();
    }
    // Counted once here: status() is asked for on every tool offer.
    int bundled = 0;
    if (!config.painterAssets.empty()) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(config.painterAssets, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            if (it->is_directory() && it->path().filename().string().front() == '.') {
                it.disable_recursion_pending();
                continue;
            }
            if (it->path().extension() == ".sbsar") {
                ++bundled;
            }
        }
    }
    const int library = static_cast<int>(listMaterialLibrary(config.materialLibrary, {".sbsar"}).size());
    const std::lock_guard lock(mutex_);
    config_ = std::move(config);
    bundled_ = bundled;
    library_ = library;
    info_.clear();
    docs_ = config_.app.empty() ? nullptr : std::make_shared<DesignerDocs>(designerResources(resolvedPath(config_.app)));
    catalogue_ = config_.app.empty() ? nullptr : std::make_shared<DesignerCatalogue>(designerResources(resolvedPath(config_.app)));
}

DesignerConfig DesignerLane::config() const {
    const std::lock_guard lock(mutex_);
    return config_;
}

DesignerStatus DesignerLane::status() const {
    DesignerConfig c;
    {
        const std::lock_guard lock(mutex_);
        c = config_;
    }
    DesignerStatus s;
    s.installed = !c.app.empty();
    if (!artSandboxSupported()) {
        s.reason = "Substance 3D Designer runs only inside the macOS sandbox (sandbox-exec), which this machine does not have";
    } else if (c.app.empty()) {
        s.reason = "Substance 3D Designer was not found: install it with Adobe Creative Cloud";
    } else {
        for (const char* tool : {"sbsrender", "sbscooker", "substance3d_baker"}) {
            if (!executable(designerTool(c.app, tool))) {
                s.reason = fmt::format("this Substance 3D Designer has no '{}' command-line tool", tool);
                break;
            }
        }
        if (s.reason.empty() && (c.home.empty() || c.tempParent.empty())) {
            s.reason = "the art lane has no home or temporary folder to sandbox";
        }
        if (s.reason.empty() && (!quotable(resolvedPath(c.app).string()) ||
                                 (!c.painterAssets.empty() && !quotable(resolvedPath(c.painterAssets).string())))) {
            s.reason = "Substance 3D Designer's folder has a character the sandbox cannot name";
        }
    }
    s.available = s.reason.empty();
    if (s.installed) {
        s.version = designerVersion(c.app);
    }
    int bundled = 0;
    int library = 0;
    {
        const std::lock_guard lock(mutex_);
        bundled = bundled_;
        library = library_;
    }
    s.capabilities = json{{"cpuOnly", true}, {"maxSize", kMaxSize}, {"bundledMaterials", bundled}, {"libraryMaterials", library}};
    return s;
}

fs::path DesignerLane::scratch() const {
    const std::lock_guard lock(mutex_);
    return scratch_;
}

bool DesignerLane::cancelRunning() {
    stops_.stop(); // before the kill, so whoever sees the process die sees why
    std::string mark;
    {
        const std::lock_guard lock(handleMutex_);
        if (running_ <= 0) {
            return false;
        }
        (void)::killpg(running_, SIGKILL);
        running_ = -2; // tells the waiting run it was cut off
        mark = runningMark_;
    }
    // What left the group. A short look, as this may be the main thread: the run's own thread takes the time it needs.
    (void)stopRunProcesses(RunProcesses{.mark = mark}, std::chrono::milliseconds{100});
    return true;
}

void DesignerLane::stop() {
    (void)cancelRunning();
    const std::lock_guard lock(mutex_);
    if (!scratch_.empty()) {
        std::error_code ec;
        fs::remove_all(scratch_, ec);
        scratch_.clear();
    }
}

Result<void> DesignerLane::ensureScratchLocked() {
    std::error_code ec;
    if (!scratch_.empty() && fs::is_directory(scratch_, ec)) {
        return {};
    }
    const fs::path dir = config_.tempParent / fmt::format("avgen-art-designer-{}-{}", ::getpid(), gScratchCounter.fetch_add(1));
    fs::remove_all(dir, ec);
    if (::mkdir(dir.c_str(), 0700) != 0) {
        return fail("cannot make Designer's scratch folder '{}': {}", dir.string(), std::strerror(errno));
    }
    scratch_ = resolvedPath(dir);
    for (const char* sub : {"home", "tmp", "runs"}) {
        fs::create_directories(scratch_ / sub, ec);
    }
    return {};
}

Result<std::string> DesignerLane::profileFor(const fs::path& project, const std::string& runMark) {
    DesignerConfig c;
    fs::path scratch;
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return std::unexpected(s.error());
        }
        c = config_;
        scratch = scratch_;
    }
    const fs::path home = resolvedPath(c.home);
    const fs::path proj = resolvedPath(project);
    for (const fs::path& adobe : adobeFolders(home)) {
        const fs::path a = resolvedPath(adobe);
        if (inside(proj, a) || inside(a, proj)) {
            return fail("the project folder overlaps '{}', which a Designer run never opens", a.string());
        }
    }
    ArtSandbox box;
    box.home = c.home;
    box.project = project;
    box.art = project / "art";
    box.scratch = scratch;
    const fs::path app = resolvedPath(c.app);
    box.readRoots.push_back(app);
    if (!c.painterAssets.empty()) {
        box.readRoots.push_back(resolvedPath(c.painterAssets));
    }
    {
        // The person's material library: read, never written (the profile has no write rule for it).
        std::error_code ec;
        if (!c.materialLibrary.empty() && fs::is_directory(c.materialLibrary, ec)) {
            box.readRoots.push_back(resolvedPath(c.materialLibrary));
        }
    }
    for (const char* tool : {"sbsrender", "sbscooker", "substance3d_baker"}) {
        box.executables.push_back(resolvedPath(designerTool(app, tool)));
    }
    box.names = {c.app};
    box.runMark = runMark;
    box.denyGpu = true; // the renderer runs on its CPU engine and the baker with --cpu; the GPU belongs to the show
    for (const fs::path& a : adobeFolders(home)) {
        box.neverOpen.push_back(a);
    }
    // Adobe's preference files sit loose in ~/Library/Preferences (com.adobe.*.plist): closed by name prefix.
    box.neverOpenPrefixes.push_back(home / "Library" / "Preferences" / "com.adobe.");
    return artSandboxProfile(box);
}

Result<DesignerLane::Run> DesignerLane::runTool(std::string_view tool, const std::vector<std::string>& args,
                                                const fs::path& project, const std::function<bool()>& cancelled) {
    std::error_code ec;
    fs::create_directories(project / "art", ec);
    const std::string mark = newRunMark();
    auto profile = profileFor(project, mark);
    if (!profile) {
        return std::unexpected(profile.error());
    }
    fs::path runDir;
    DesignerConfig c;
    {
        const std::lock_guard lock(mutex_);
        c = config_;
        runDir = scratch_ / "runs" / fmt::format("{}", ++runs_);
    }
    fs::create_directories(runDir, ec);
    const fs::path profilePath = runDir / "sandbox.sb";
    {
        std::ofstream out(profilePath, std::ios::binary | std::ios::trunc);
        out << *profile;
        if (!out) {
            return fail("cannot write the sandbox profile");
        }
    }
    std::vector<std::string> argv{designerTool(resolvedPath(c.app), tool).string()};
    argv.insert(argv.end(), args.begin(), args.end());
    Run run;
    auto rc = spawnAndWait(sandboxedArgv(profilePath, argv), designerEnvironment(scratch()), runDir, runDir / "stdout.txt",
                           runDir / "stderr.txt", c.callTimeout, cancelled, mark, running_, runningMark_, handleMutex_, run.cutOff,
                           run.timedOut);
    if (!rc) {
        return std::unexpected(rc.error());
    }
    run.exitCode = *rc;
    bool over = false;
    run.out = readRunFile(runDir / "stdout.txt", kOutputCap, over).value_or(std::string{});
    run.err = readRunFile(runDir / "stderr.txt", kOutputCap, over).value_or(std::string{});
    return run;
}

Result<std::vector<SbsarGraph>> DesignerLane::infoFor(const fs::path& sbsar, const fs::path& project,
                                                     const std::function<bool()>& cancelled) {
    struct stat st{};
    if (::stat(sbsar.c_str(), &st) != 0) {
        return fail("there is no material at '{}'", sbsar.string());
    }
    const std::int64_t modified = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1'000'000'000 + st.st_mtimespec.tv_nsec;
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = info_.find(sbsar.string());
            it != info_.end() && it->second.bytes == static_cast<std::uintmax_t>(st.st_size) && it->second.modified == modified) {
            return it->second.graphs;
        }
    }
    auto run = runTool("sbsrender", {"info", sbsar.string()}, project, cancelled);
    if (!run) {
        return std::unexpected(run.error());
    }
    if (run->cutOff) {
        return fail("cut off");
    }
    if (run->exitCode != 0) {
        const std::string why = problemsOf(run->out, run->err);
        return fail("the renderer could not read the material (exit {}){}", run->exitCode, why.empty() ? "" : ": " + why);
    }
    auto graphs = parseSbsrenderInfo(run->out);
    if (!graphs) {
        return std::unexpected(graphs.error());
    }
    const std::lock_guard lock(mutex_);
    info_[sbsar.string()] = CachedInfo{static_cast<std::uintmax_t>(st.st_size), modified, *graphs};
    return *graphs;
}

Result<DesignerLane::CookVerdict> DesignerLane::verifyMaterial(const fs::path& sbsar, const fs::path& project,
                                                               const std::function<bool()>& cancelled) {
    auto graphs = infoFor(sbsar, project, cancelled);
    if (!graphs) {
        return std::unexpected(graphs.error());
    }
    fs::path dir;
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return std::unexpected(s.error());
        }
        dir = scratch_ / "verify" / fmt::format("{}", ++runs_);
    }
    std::error_code ec;
    CookVerdict verdict;
    for (const SbsarGraph& g : *graphs) {
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        // The smallest size the renderer takes (16 x 16), every output of the graph, its settings at their defaults.
        auto run = runTool("sbsrender",
                           {"render", "--engine", "neon", "--output-bit-depth", "8", "--output-format", "png", "--output-name",
                            "{outputNodeName}", "--input-graph", g.url, "--cpu-count", "2", "--memory-budget", "2000",
                            "--set-value", "$outputsize@4,4", "--output-path", dir.string(), sbsar.string()},
                           project, cancelled);
        if (!run) {
            fs::remove_all(dir, ec);
            return std::unexpected(run.error());
        }
        if (run->cutOff || run->timedOut) {
            fs::remove_all(dir, ec);
            return fail(run->cutOff ? "cut off" : "the check render ran too long");
        }
        std::string why;
        auto outputs = run->exitCode == 0 ? parseSbsrenderResult(run->out) : Result<std::vector<RenderedOutput>>{};
        if (run->exitCode != 0) {
            why = "it could not be rendered";
        } else if (!outputs) {
            why = "it could not be rendered";
        } else {
            for (const SbsarOutput& want : g.outputs) {
                const auto at = std::find_if(outputs->begin(), outputs->end(), [&](const RenderedOutput& o) { return o.id == want.id; });
                if (at == outputs->end() || !inside(resolvedPath(at->file), resolvedPath(dir))) {
                    why = fmt::format("its output '{}' was not made", want.id);
                    break;
                }
                auto img = loadRunMap(at->file);
                if (!img || img->width == 0 || img->data.size() < 4) {
                    why = fmt::format("its output '{}' could not be read", want.id);
                    break;
                }
                // What the renderer writes for an output that is wired to nothing: transparent black, every channel zero.
                // A real map that is black is opaque, so it is not mistaken for this.
                if (std::all_of(img->data.begin(), img->data.end(), [](std::uint8_t b) { return b == 0; })) {
                    why = fmt::format("its output '{}' is not connected to anything", want.id);
                    break;
                }
            }
            if (why.empty() && g.outputs.empty()) {
                why = "it has no outputs";
            }
        }
        if (why.empty()) {
            verdict.good.push_back(g.name);
        } else {
            verdict.bad.emplace_back(g.name, why);
        }
    }
    fs::remove_all(dir, ec);
    return verdict;
}

Result<fs::path> DesignerLane::resolveMaterial(const std::string& ref, const fs::path& project) const {
    if (ref.rfind("painter:", 0) == 0) {
        fs::path assets;
        {
            const std::lock_guard lock(mutex_);
            assets = config_.painterAssets;
        }
        if (assets.empty()) {
            return fail("Substance 3D Painter is not installed, so its materials are not available");
        }
        const fs::path root = resolvedPath(assets);
        const fs::path full = resolvedPath(root / (ref.substr(8) + ".sbsar"));
        std::error_code ec;
        if (!inside(full, root) || !fs::is_regular_file(full, ec)) {
            return fail("there is no material '{}': pick one from designer.list_materials", ref);
        }
        return full;
    }
    // The person's library: "library:Forest/moss_dark", "Forest/moss_dark" or "moss_dark" (anything that is not a .sbsar
    // path). Read where it is; a name is only ever matched against the library's own listing, so no path leaves it.
    {
        fs::path library;
        {
            const std::lock_guard lock(mutex_);
            library = config_.materialLibrary;
        }
        const bool explicitLibrary = ref.rfind("library:", 0) == 0;
        const std::string wanted = explicitLibrary ? ref.substr(8) : ref;
        if (explicitLibrary || (lower(fs::path(ref).extension().string()) != ".sbsar" && !library.empty())) {
            if (library.empty()) {
                return fail("there is no material library: the person has not chosen one in Settings, so '{}' is not available",
                            ref);
            }
            const fs::path root = resolvedPath(library);
            std::vector<LibraryMaterial> hits;
            for (const LibraryMaterial& m : listMaterialLibrary(library, {".sbsar"})) {
                if (m.reference() == wanted || m.folders + "/" + m.name == wanted) {
                    hits.insert(hits.begin(), m);
                    break;
                }
                if (m.name == wanted) {
                    hits.push_back(m);
                }
            }
            if (hits.size() > 1 && hits.front().reference() != wanted && hits.front().folders + "/" + hits.front().name != wanted) {
                return fail("several library materials are named '{}': give the group too, like '{}'", wanted,
                            hits.front().reference());
            }
            if (!hits.empty()) {
                const fs::path full = resolvedPath(hits.front().file);
                if (inside(full, root)) {
                    return full;
                }
            }
            if (explicitLibrary) {
                return fail("there is no library material '{}': pick one from designer.list_materials", wanted);
            }
            // A bare name that is not in the library falls through to the project's paths.
        }
    }
    const fs::path given{ref};
    const fs::path root = resolvedPath(project);
    const fs::path full = resolvedPath(given.is_absolute() ? given : root / given);
    std::error_code ec;
    if (!inside(full, root)) {
        return fail("the material '{}' is not inside the project folder", ref);
    }
    if (full.extension() != ".sbsar" || !fs::is_regular_file(full, ec)) {
        return fail("there is no .sbsar '{}' in the project", ref);
    }
    return full;
}

api::CallResult DesignerLane::call(const std::string& tool, const json& arguments, const fs::path& project,
                                   const std::function<bool()>& asked) {
    const std::function<bool()> cancelled = stops_.during(asked);
    if (!isDesignerTool(tool)) {
        return refused(ToolErrorCode::NotFound, fmt::format("'{}' is not a Designer tool", tool));
    }
    if (const DesignerStatus s = status(); !s.available) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Designer is not available: " + s.reason,
                       "use Blender materials instead, and say why in the report");
    }
    if (!arguments.is_object()) {
        return refused(ToolErrorCode::InvalidArguments, "the arguments must be an object");
    }
    if (tool == "designer.search_docs" || tool == "designer.read_doc") {
        try {
            return docs(tool, arguments); // reads Designer's bundle only: no project needed
        } catch (const json::exception& e) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("an argument has the wrong type: {}", e.what()));
        }
    }
    if (tool == "designer.node_catalogue" ||
        (tool == "designer.inspect_graph" && arguments.value("sbs", std::string{}).rfind("designer:", 0) == 0)) {
        try {
            return tool == "designer.node_catalogue" ? nodeCatalogue(arguments) : inspectGraph(arguments, project);
        } catch (const json::exception& e) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("an argument has the wrong type: {}", e.what()));
        }
    }
    if (project.empty()) {
        return refused(ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio",
                       "the person must open or create a project first");
    }
    if (projectFolderGone(project)) {
        return refused(ToolErrorCode::FailedPrecondition, projectGoneMessage(project));
    }
    try {
        if (tool == "designer.inspect_graph") {
            return inspectGraph(arguments, project);
        }
        if (tool == "designer.edit_graph") {
            return editGraph(arguments, project, cancelled);
        }
        if (tool == "designer.list_materials") {
            return listMaterials(arguments, project);
        }
        if (tool == "designer.info") {
            return info(arguments, project, cancelled);
        }
        if (tool == "designer.render") {
            return render(arguments, project, cancelled);
        }
        if (tool == "designer.cook") {
            return cook(arguments, project, cancelled);
        }
        if (tool == "designer.blend_maps") {
            return blend(arguments, project);
        }
        return bake(arguments, project, cancelled);
    } catch (const json::exception& e) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("an argument has the wrong type: {}", e.what()));
    }
}

api::CallResult DesignerLane::docs(const std::string& tool, const json& arguments) {
    std::shared_ptr<DesignerDocs> docs;
    {
        const std::lock_guard lock(mutex_);
        docs = docs_;
    }
    if (docs == nullptr) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Designer's docs are not available");
    }
    const bool search = tool == "designer.search_docs";
    if (!arguments.contains(search ? "query" : "page")) {
        return refused(ToolErrorCode::InvalidArguments, search ? "give a query" : "give a page from designer.search_docs");
    }
    Result<json> r = search ? docs->search(arguments.at("query").get<std::string>(), arguments.value("section", std::string{}),
                                           std::clamp(arguments.value("maxResults", 10), 1, 50))
                            : docs->page(arguments.at("page").get<std::string>(),
                                         arguments.value("offset", static_cast<std::size_t>(0)));
    if (!r) {
        return refused(ToolErrorCode::NotFound, r.error().message);
    }
    api::CallResult out;
    out.result = std::move(*r);
    out.summary = search ? fmt::format("{} page(s) of Designer's docs found", out.result.value("total", 0))
                         : fmt::format("read '{}'", out.result.value("page", std::string{}));
    return out;
}

api::CallResult DesignerLane::listMaterials(const json& arguments, const fs::path& project) const {
    const std::string query = lower(arguments.value("query", std::string{}));
    const std::string category = arguments.value("category", std::string{});
    const int limit = std::clamp(arguments.value("limit", 50), 1, 300);
    std::vector<std::string> words;
    {
        std::istringstream in(query);
        std::string w;
        while (in >> w) {
            words.push_back(w);
        }
    }
    const auto matches = [&](const std::string& hay) {
        const std::string h = lower(hay);
        return std::all_of(words.begin(), words.end(), [&](const std::string& w) { return h.find(w) != std::string::npos; });
    };
    json found = json::array();
    int matched = 0;
    const auto add = [&](json entry, const std::string& hay) {
        if (!matches(hay)) {
            return;
        }
        ++matched;
        if (static_cast<int>(found.size()) < limit) {
            found.push_back(std::move(entry));
        }
    };
    const auto walk = [](const fs::path& root, const std::function<void(const fs::path&)>& visit) {
        std::error_code ec;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; it != end;
             it.increment(ec)) {
            if (ec) {
                break;
            }
            if (it->is_directory() && it->path().filename().string().front() == '.') {
                it.disable_recursion_pending();
                continue;
            }
            if (it->path().extension() == ".sbsar") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            visit(f);
        }
    };
    fs::path library;
    {
        const std::lock_guard lock(mutex_);
        library = config_.materialLibrary;
    }
    if (!library.empty() && (category.empty() || category == "library")) {
        for (const LibraryMaterial& m : listMaterialLibrary(library, {".sbsar"})) {
            const std::string ref = "library:" + m.reference();
            add(json{{"material", ref}, {"name", m.name}, {"category", "library"}, {"group", m.group}, {"source", "library"}},
                m.folders + " " + m.name);
        }
    }
    if (category.empty() || category == "project") {
        const fs::path art = project / "art";
        std::error_code ec;
        if (fs::is_directory(art, ec)) {
            walk(art, [&](const fs::path& f) {
                const std::string rel = f.lexically_relative(project).generic_string();
                add(json{{"material", rel}, {"name", f.stem().string()}, {"category", "project"}, {"source", "project"}}, rel);
            });
        }
    }
    fs::path assets;
    {
        const std::lock_guard lock(mutex_);
        assets = config_.painterAssets;
    }
    if (!assets.empty() && category != "project") {
        walk(assets, [&](const fs::path& f) {
            const fs::path rel = f.lexically_relative(assets);
            const std::string cat = rel.begin() != rel.end() ? rel.begin()->string() : std::string{};
            if (!category.empty() && cat != category) {
                return;
            }
            std::string group;
            if (std::distance(rel.begin(), rel.end()) > 2) {
                group = std::next(rel.begin())->string();
            }
            fs::path ref = rel;
            ref.replace_extension();
            add(json{{"material", "painter:" + ref.generic_string()}, {"name", f.stem().string()}, {"category", cat},
                     {"group", group}, {"source", "painter"}},
                rel.generic_string());
        });
    }
    api::CallResult r;
    r.result = json{{"materials", found}, {"matched", matched}};
    r.summary = fmt::format("{} material{}", matched, matched == 1 ? "" : "s");
    std::string note;
    if (assets.empty()) {
        note = "Substance 3D Painter is not installed, so only the project's own materials are listed";
    }
    {
        std::error_code ec;
        if (!library.empty() && !fs::is_directory(library, ec)) {
            note += std::string(note.empty() ? "" : "; ") + "the material library folder was not found, so none of it is listed";
        }
    }
    if (!note.empty()) {
        r.result["note"] = note;
    }
    return r;
}

api::CallResult DesignerLane::info(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    if (!arguments.contains("material")) {
        return refused(ToolErrorCode::InvalidArguments, "name a material", "pick one from designer.list_materials");
    }
    auto sbsar = resolveMaterial(arguments.at("material").get<std::string>(), project);
    if (!sbsar) {
        return refused(ToolErrorCode::NotFound, sbsar.error().message, "pick one from designer.list_materials");
    }
    auto graphs = infoFor(*sbsar, project, cancelled);
    if (!graphs) {
        if (cancelled && cancelled()) {
            return refused(ToolErrorCode::Cancelled, "designer.info was cut off: AV Gen stopped the Designer run",
                           "do not retry it now");
        }
        return refused(ToolErrorCode::Internal, graphs.error().message);
    }
    json out = json::array();
    for (const SbsarGraph& g : *graphs) {
        out.push_back(g.toJson());
    }
    api::CallResult r;
    r.result = json{{"material", arguments.at("material")}, {"graphs", out},
                    {"note", "Sizes and seeds are designer.render's size and seed. The renderer reports no ranges."}};
    r.summary = fmt::format("{} graph{}", graphs->size(), graphs->size() == 1 ? "" : "s");
    return r;
}

api::CallResult DesignerLane::render(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    const std::string name = arguments.value("name", std::string{});
    if (!std::regex_match(name, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable name", name),
                       "lower case letters, digits, '_' and '-', starting with a letter or digit");
    }
    const std::string asset = arguments.value("asset", std::string{});
    if (!asset.empty() && !std::regex_match(asset, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable asset name", asset));
    }
    const int size = arguments.value("size", kDefaultSize);
    if (size < kMinSize || size > kMaxSize || !powerOfTwo(size)) {
        return refused(ToolErrorCode::OutOfRange, fmt::format("size {} is not a power of two from {} to {}", size, kMinSize, kMaxSize));
    }
    const std::string normalFormat = arguments.value("normalFormat", std::string("auto"));
    if (normalFormat != "auto" && normalFormat != "directx" && normalFormat != "opengl") {
        return refused(ToolErrorCode::InvalidArguments, "normalFormat is auto, directx or opengl");
    }
    if (!arguments.contains("material")) {
        return refused(ToolErrorCode::InvalidArguments, "name a material", "pick one from designer.list_materials");
    }
    auto sbsar = resolveMaterial(arguments.at("material").get<std::string>(), project);
    if (!sbsar) {
        return refused(ToolErrorCode::NotFound, sbsar.error().message, "pick one from designer.list_materials");
    }
    auto graphs = infoFor(*sbsar, project, cancelled);
    if (!graphs) {
        if (cancelled && cancelled()) {
            return refused(ToolErrorCode::Cancelled, "designer.render was cut off: AV Gen stopped the Designer run",
                           "do not retry it now");
        }
        return refused(ToolErrorCode::Internal, graphs.error().message);
    }
    const SbsarGraph* graph = &graphs->front();
    if (arguments.contains("graph")) {
        const std::string want = arguments.at("graph").get<std::string>();
        graph = nullptr;
        for (const SbsarGraph& g : *graphs) {
            if (g.name == want || g.url == want) {
                graph = &g;
            }
        }
        if (graph == nullptr) {
            return refused(ToolErrorCode::NotFound, fmt::format("the material has no graph '{}'", want), "see designer.info");
        }
    }

    // ---- check every name before anything runs: the renderer ignores what it does not know ----
    json findings = json::array();
    std::vector<std::string> args{"render", "--engine", "neon", "--output-bit-depth", "8", "--output-format", "png",
                                  "--output-name", "{outputNodeName}", "--input-graph", graph->url};
    int cpus = 0;
    {
        const std::lock_guard lock(mutex_);
        cpus = config_.cpuCount;
    }
    if (cpus <= 0) {
        cpus = std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 2);
    }
    args.insert(args.end(), {"--cpu-count", std::to_string(cpus), "--memory-budget", "2000"});
    const int l = log2Size(size);
    args.insert(args.end(), {"--set-value", fmt::format("$outputsize@{},{}", l, l)});
    if (arguments.contains("seed")) {
        args.insert(args.end(), {"--set-value", fmt::format("$randomseed@{}", arguments.at("seed").get<int>())});
    }
    if (arguments.contains("preset")) {
        const std::string preset = arguments.at("preset").get<std::string>();
        if (std::find(graph->presets.begin(), graph->presets.end(), preset) == graph->presets.end()) {
            findings.push_back(json{{"field", "preset"}, {"message", fmt::format("no preset '{}'", preset)}});
        } else {
            args.insert(args.end(), {"--use-preset", preset});
        }
    }
    if (arguments.contains("params")) {
        for (const auto& [key, value] : arguments.at("params").items()) {
            const SbsarInput* in = graph->input(key);
            if (in == nullptr || in->isImage()) {
                findings.push_back(json{{"field", "params/" + key},
                                        {"message", in == nullptr ? "the material has no setting by this name"
                                                                  : "an image input: pass it in inputs"}});
                continue;
            }
            std::string text;
            if (in->type == "STRING") {
                if (!value.is_string()) {
                    findings.push_back(json{{"field", "params/" + key}, {"message", "expects text"}});
                    continue;
                }
                text = value.get<std::string>();
            } else {
                std::vector<double> numbers;
                if (value.is_number()) {
                    numbers.push_back(value.get<double>());
                } else if (value.is_array() && std::all_of(value.begin(), value.end(), [](const json& v) { return v.is_number(); })) {
                    for (const json& v : value) {
                        numbers.push_back(v.get<double>());
                    }
                }
                if (static_cast<int>(numbers.size()) != in->arity() || std::any_of(numbers.begin(), numbers.end(), [](double d) {
                        return !std::isfinite(d);
                    })) {
                    findings.push_back(json{{"field", "params/" + key},
                                            {"message", fmt::format("{} expects {} number{}", in->type, in->arity(),
                                                                    in->arity() == 1 ? "" : "s")}});
                    continue;
                }
                for (std::size_t i = 0; i < numbers.size(); ++i) {
                    text += (i == 0 ? "" : ",") + (in->isInteger() ? fmt::format("{}", static_cast<long long>(std::lround(numbers[i])))
                                                                   : fmt::format("{}", numbers[i]));
                }
            }
            if (text.find('\n') != std::string::npos) {
                findings.push_back(json{{"field", "params/" + key}, {"message", "text with a line break"}});
                continue;
            }
            args.insert(args.end(), {"--set-value", key + "@" + text});
        }
    }
    if (arguments.contains("inputs")) {
        const fs::path root = resolvedPath(project);
        for (const auto& [key, value] : arguments.at("inputs").items()) {
            const SbsarInput* in = graph->input(key);
            if (in == nullptr || !in->isImage()) {
                findings.push_back(json{{"field", "inputs/" + key}, {"message", "the material has no image input by this name"}});
                continue;
            }
            const fs::path given{value.get<std::string>()};
            const fs::path full = resolvedPath(given.is_absolute() ? given : root / given);
            std::error_code ec;
            const std::string ext = lower(full.extension().string());
            if (!inside(full, root) || !fs::is_regular_file(full, ec) ||
                (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".tga" && ext != ".exr")) {
                findings.push_back(json{{"field", "inputs/" + key},
                                        {"message", "not a PNG, JPEG, TGA or EXR file inside the project"}});
                continue;
            }
            args.insert(args.end(), {"--set-entry", key + "@" + full.string()});
        }
    }
    // Which outputs to render: the ones asked for, else every one AV Gen reads (else all, for a graph without usages).
    std::set<std::string> wanted;
    if (arguments.contains("maps")) {
        for (const json& m : arguments.at("maps")) {
            const std::string map = m.get<std::string>();
            bool hit = false;
            for (const SbsarOutput& o : graph->outputs) {
                const std::string suffix = mapSuffixForUsage(o.usage);
                if (o.id == map || (!suffix.empty() && suffix == map)) {
                    wanted.insert(o.id);
                    hit = true;
                }
            }
            if (!hit) {
                findings.push_back(json{{"field", "maps"}, {"message", fmt::format("the material makes no '{}' map", map)}});
            }
        }
    } else {
        bool anyUsage = false;
        const bool hasRoughness = std::any_of(graph->outputs.begin(), graph->outputs.end(),
                                              [](const SbsarOutput& o) { return o.usage == "roughness"; });
        for (const SbsarOutput& o : graph->outputs) {
            if (o.usage == "glossiness" && hasRoughness) {
                continue; // roughness says the same, the right way up
            }
            if (!mapSuffixForUsage(o.usage).empty()) {
                wanted.insert(o.id);
                anyUsage = true;
            }
        }
        if (!anyUsage) {
            for (const SbsarOutput& o : graph->outputs) {
                wanted.insert(o.id);
            }
        }
    }
    // The height map is rendered whenever a normal map is, to measure which way the normal points.
    bool wantsNormal = false;
    for (const SbsarOutput& o : graph->outputs) {
        if (wanted.contains(o.id) && o.usage == "normal") {
            wantsNormal = true;
        }
    }
    std::string heightId;
    for (const SbsarOutput& o : graph->outputs) {
        if (o.usage == "height") {
            heightId = o.id;
        }
    }
    const bool measureNormal = wantsNormal && normalFormat == "auto" && !heightId.empty();
    for (const SbsarOutput& o : graph->outputs) {
        if (wanted.contains(o.id) || (measureNormal && o.id == heightId)) {
            args.insert(args.end(), {"--input-graph-output", o.id});
        }
    }
    if (!findings.empty()) {
        json valid = json::array();
        for (const SbsarInput& in : graph->inputs) {
            valid.push_back(in.id);
        }
        return refused(ToolErrorCode::InvalidArguments,
                       fmt::format("{} argument{} the material cannot take; nothing was rendered", findings.size(),
                                   findings.size() == 1 ? "" : "s"),
                       "use the identifiers designer.info lists", json{{"findings", findings}, {"settings", valid},
                                                                       {"presets", graph->presets}});
    }

    // ---- render into scratch, then write the shared maps into the art folder ----
    fs::path renderDir;
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return refused(ToolErrorCode::Internal, s.error().message);
        }
        renderDir = scratch_ / "renders" / fmt::format("{}-{}", name, runs_ + 1);
    }
    std::error_code ec;
    fs::remove_all(renderDir, ec);
    fs::create_directories(renderDir, ec); // the renderer does not make its output folder
    args.insert(args.end(), {"--output-path", renderDir.string(), sbsar->string()});

    const fs::path outRel = asset.empty() ? fs::path("art") / "materials" / name : fs::path("art") / "work" / asset / "maps";
    const fs::path stem{name};
    const ArtFolderState before = scanArtFolder(project);
    const auto began = std::chrono::steady_clock::now();
    auto run = runTool("sbsrender", args, project, cancelled);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    const auto cleanup = [&] {
        std::error_code e;
        fs::remove_all(renderDir, e);
    };
    if (!run) {
        cleanup();
        return refused(ToolErrorCode::Internal, "Designer could not be started: " + run.error().message);
    }
    if (run->cutOff) {
        cleanup();
        return refused(ToolErrorCode::Cancelled, "designer.render was cut off: AV Gen stopped the Designer run",
                       "do not retry it now", json{{"produced", json::array()}, {"cutOff", true}});
    }
    if (run->timedOut) {
        cleanup();
        return refused(ToolErrorCode::Busy, "designer.render ran too long and was stopped",
                       "render at a smaller size, or fewer maps");
    }
    const std::string problems = problemsOf(run->out, run->err);
    if (run->exitCode != 0) {
        cleanup();
        return refused(ToolErrorCode::Internal,
                       fmt::format("the renderer failed (exit {}){}", run->exitCode, problems.empty() ? "" : ": " + problems));
    }
    auto outputs = parseSbsrenderResult(run->out);
    if (!outputs) {
        cleanup();
        return refused(ToolErrorCode::Internal, outputs.error().message);
    }

    std::map<std::string, scene::TextureData> byUsage; // the first output of each usage
    bool heightOnly = false;
    std::vector<std::pair<std::string, fs::path>> extras;  // outputs AV Gen has no slot for, by id
    for (const RenderedOutput& o : *outputs) {
        const fs::path file = resolvedPath(o.file);
        if (!inside(file, resolvedPath(renderDir))) {
            continue;
        }
        const std::string usage = o.usages.empty() ? std::string{} : o.usages.front();
        if (!mapSuffixForUsage(usage).empty() && !byUsage.contains(usage)) {
            auto img = loadRunMap(o.file);
            if (!img) {
                cleanup();
                return refused(ToolErrorCode::Internal, fmt::format("cannot read the rendered '{}': {}", o.id, img.error().message));
            }
            byUsage.emplace(usage, std::move(*img));
            if (usage == "height" && !wanted.contains(o.id)) {
                heightOnly = true; // rendered to measure the normal map with, not written
            }
        } else if (wanted.contains(o.id)) {
            extras.emplace_back(o.id, o.file);
        }
    }

    const fs::path outDir = project / outRel;
    json maps = json::object();
    const auto written = [&](const std::string& map, const std::string& file) { maps[map] = (outRel / file).generic_string(); };
    std::string normalNote;
    const auto write = [&](const std::string& usage, const std::string& suffix) -> Result<void> {
        const auto it = byUsage.find(usage);
        if (it == byUsage.end()) {
            return {};
        }
        const std::string file = fmt::format("{}_{}.png", stem.string(), suffix);
        if (auto w = savePng(project, outDir / file, it->second); !w) {
            return w;
        }
        written(suffix, file);
        return {};
    };
    Result<void> ok{};
    if (byUsage.contains("baseColor")) {
        ok = write("baseColor", "baseColor");
    }
    if (ok && byUsage.contains("normal")) {
        scene::TextureData& normal = byUsage.at("normal");
        NormalConvention was = NormalConvention::DirectX;
        if (normalFormat == "opengl") {
            was = NormalConvention::OpenGL;
            normalNote = "written as the material made it (OpenGL, as asked)";
        } else if (normalFormat == "directx") {
            normalNote = "turned from DirectX to OpenGL (DirectX, as asked)";
        } else if (measureNormal && byUsage.contains("height")) {
            const NormalConvention m = measureNormalConvention(normal, byUsage.at("height"));
            if (m == NormalConvention::Unknown) {
                normalNote = "turned from DirectX to OpenGL (the height map was too flat to measure it; DirectX is Substance's "
                             "convention)";
            } else {
                was = m;
                normalNote = m == NormalConvention::OpenGL ? "already OpenGL (measured against the height map), written as is"
                                                           : "turned from DirectX to OpenGL (measured against the height map)";
            }
        } else {
            normalNote = "turned from DirectX to OpenGL (the material has no height map to measure it against; DirectX is "
                         "Substance's convention: if the surface looks lit from below, render again with normalFormat "
                         "opengl)";
        }
        if (was == NormalConvention::DirectX) {
            flipNormalGreen(normal);
        }
        ok = write("normal", "normal");
    }
    const bool wantsOrm = byUsage.contains("ambientOcclusion") || byUsage.contains("roughness") ||
                          byUsage.contains("metallic") || byUsage.contains("glossiness");
    if (ok && wantsOrm) {
        const auto get = [&](const char* u) -> const scene::TextureData* {
            const auto it = byUsage.find(u);
            return it == byUsage.end() ? nullptr : &it->second;
        };
        auto orm = packOrm(get("ambientOcclusion"), get("roughness"), get("metallic"), get("glossiness"));
        if (!orm) {
            ok = std::unexpected(orm.error());
        } else {
            const std::string file = fmt::format("{}_orm.png", stem.string());
            ok = savePng(project, outDir / file, *orm);
            if (ok) {
                written("orm", file);
            }
        }
    }
    for (const char* u : {"emissive", "opacity"}) {
        if (ok) {
            ok = write(u, u);
        }
    }
    if (ok && byUsage.contains("height") && !heightOnly) {
        ok = write("height", "height");
    }
    for (const auto& [id, file] : extras) {
        if (!ok) {
            break;
        }
        const std::string out = fmt::format("{}_{}.png", stem.string(), id);
        ok = copyFile(project, file, outDir / out);
        if (ok) {
            written(id, out);
        }
    }
    cleanup();
    if (!ok) {
        return refused(ToolErrorCode::Internal, "cannot write the maps: " + ok.error().message);
    }

    // What made these maps, beside them: the next step (Blender, a re-render) reads it.
    json handoff{{"step", "designer.render"},
                 {"material", arguments.at("material")},
                 {"graph", graph->name},
                 {"size", size},
                 {"maps", maps},
                 {"normal", "opengl"},
                 {"units", "tileable 0..1 UV"}};
    for (const char* k : {"seed", "preset", "params", "inputs"}) {
        if (arguments.contains(k)) {
            handoff[k] = arguments.at(k);
        }
    }
    if (!asset.empty()) {
        handoff["asset"] = asset;
    }
    (void)saveText(project, outDir / "handoff.json", handoff.dump(2) + "\n");
    // A small picture for the person to see: the material as a lit plane, then its maps, in art/preview/ where Create
    // shows it as a result card. Failing to write it never fails the render.
    {
        std::vector<const scene::TextureData*> tiles;
        scene::TextureData lit;
        const auto find = [&](const char* u) -> const scene::TextureData* {
            const auto it = byUsage.find(u);
            return it == byUsage.end() ? nullptr : &it->second;
        };
        if (const scene::TextureData* base = find("baseColor")) {
            lit = assets::litPlane(*base, find("normal"), 256);
            tiles.push_back(&lit);
        }
        for (const char* u : {"baseColor", "normal", "roughness", "metallic", "ambientOcclusion", "height", "emissive",
                              "opacity"}) {
            if (const scene::TextureData* t = find(u); t != nullptr && !(std::string(u) == "height" && heightOnly)) {
                tiles.push_back(t);
            }
        }
        if (!tiles.empty()) {
            const scene::TextureData sheet = assets::contactSheet(tiles, 256, std::min<std::size_t>(tiles.size(), 4));
            const fs::path previewDir = project / "art" / "preview";
            (void)savePng(project, previewDir / (name + "_designer.png"), sheet);
        }
    }
    // The recipe is the source: the library material and every setting, as the call gave them, so a later
    // designer.render with its arguments makes these maps again. Never a copy of the library material itself.
    const fs::path recipeRel = fs::path("art") / "src" / "designer" / (name + ".recipe.json");
    {
        json replay = json::object();
        for (const char* k : {"material", "name", "asset", "graph", "size", "seed", "preset", "params", "inputs", "maps",
                              "normalFormat"}) {
            if (arguments.contains(k)) {
                replay[k] = arguments.at(k);
            }
        }
        const json recipe{{"tool", "designer.render"}, {"arguments", replay}, {"graph", graph->name}, {"maps", maps}};
        if (!saveText(project, project / recipeRel, recipe.dump(2) + "\n")) {
            return refused(ToolErrorCode::Internal, "cannot write the recipe " + recipeRel.generic_string());
        }
    }
    std::vector<std::string> removed;
    const std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);

    api::CallResult r;
    r.result = json{{"maps", maps}, {"folder", outRel.generic_string()}, {"size", size}, {"seconds", seconds},
                    {"produced", producedJson(produced)}, {"removed", removed}, {"source", recipeRel.generic_string()}};
    if (!normalNote.empty()) {
        r.result["normal"] = normalNote;
    }
    if (!problems.empty()) {
        r.result["rendererWarnings"] = problems;
    }
    std::string list;
    for (const auto& [k, v] : maps.items()) {
        list += (list.empty() ? "" : ", ") + k;
    }
    r.summary = fmt::format("rendered {} at {} in {:.0f} s: {}", outRel.generic_string(), size, seconds, list);
    return r;
}

api::CallResult DesignerLane::cook(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    const bool byPath = arguments.contains("sbs");
    const bool byText = arguments.contains("xml");
    if (byPath == byText) {
        return refused(ToolErrorCode::InvalidArguments,
                       byPath ? "give either sbs (a graph already under art/src) or name and xml (a graph to write), not both"
                              : "give either sbs (a graph under art/src) or name and xml (the graph's XML, which Studio "
                                "keeps as art/src/designer/<name>.sbs)");
    }
    const fs::path root = resolvedPath(project);
    const fs::path srcRoot = root / "art" / "src";
    fs::path full;
    std::string text;
    std::string stem;
    std::error_code ec;
    if (byPath) {
        const std::string given = arguments.at("sbs").get<std::string>();
        const fs::path g{given};
        full = resolvedPath(g.is_absolute() ? g : root / g);
        if (!inside(full, srcRoot) || full.extension() != ".sbs") {
            return refused(ToolErrorCode::InvalidArguments,
                           fmt::format("'{}' is not an .sbs under the project's art/src folder", given),
                           "write the graph with name and xml, or name one under art/src/designer/");
        }
        if (!fs::is_regular_file(full, ec)) {
            return refused(ToolErrorCode::NotFound, fmt::format("there is no .sbs '{}' in the project", given));
        }
        if (fs::file_size(full, ec) > kSbsMaxBytes) {
            return refused(ToolErrorCode::InvalidArguments,
                           fmt::format("'{}' is larger than {} MB, the most designer.cook takes", given, kSbsMaxBytes >> 20));
        }
        text = readCapped(full, kSbsMaxBytes + 1);
        stem = lower(full.stem().string());
        if (!std::regex_match(stem, kNamePattern)) {
            return refused(ToolErrorCode::InvalidArguments,
                           fmt::format("'{}' is not a usable material name: rename the .sbs with lower case letters, digits, "
                                       "'_' and '-'",
                                       full.stem().string()));
        }
    } else {
        stem = arguments.value("name", std::string{});
        if (!std::regex_match(stem, kNamePattern)) {
            return refused(ToolErrorCode::InvalidArguments,
                           stem.empty() ? std::string("a graph written with xml needs a name")
                                        : fmt::format("'{}' is not a usable name", stem),
                           "lower case letters, digits, '_' and '-' (\"terracotta_tiles\")");
        }
        text = arguments.at("xml").get<std::string>();
        full = srcRoot / "designer" / (stem + ".sbs");
    }
    if (auto ok = checkSbsGraph(text, full, root); !ok) {
        return refused(ToolErrorCode::InvalidArguments, ok.error().message, "fix the graph and compile it again");
    }
    const fs::path sbsRel = full.lexically_relative(root);
    if (byText) {
        const fs::path tmp = full.parent_path() / ("." + stem + ".sbs.tmp");
        if (!saveText(root, tmp, text)) {
            fs::remove(tmp, ec);
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}'", sbsRel.generic_string()));
        }
        fs::rename(tmp, full, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}'", sbsRel.generic_string()));
        }
    }
    const fs::path outRel = fs::path("art") / "materials" / stem;
    fs::create_directories(project / outRel, ec);
    const ArtFolderState before = scanArtFolder(project);
    auto run = runTool("sbscooker", {"--output-path", resolvedPath(project / outRel).string(), "--output-name", stem,
                                     full.string()},
                       project, cancelled);
    if (!run) {
        return refused(ToolErrorCode::Internal, "Designer could not be started: " + run.error().message);
    }
    std::vector<std::string> removed;
    std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    const auto dropProduced = [&] {
        for (const ProducedFile& f : produced) {
            fs::remove(project / f.path, ec);
        }
        produced.clear();
    };
    if (run->cutOff) {
        dropProduced();
        return refused(ToolErrorCode::Cancelled, "designer.cook was cut off: AV Gen stopped the Designer run", "do not retry it now",
                       json{{"cutOff", true}, {"produced", json::array()}, {"source", sbsRel.generic_string()}});
    }
    const fs::path packages = designerResources(resolvedPath(config().app)) / "packages";
    const std::string why = tidyCookerMessage(run->out, run->err, project, packages);
    const fs::path sbsar = project / outRel / (stem + ".sbsar");
    const auto failed = [&](const std::string& message) {
        dropProduced();
        return refused(ToolErrorCode::InvalidArguments, message, "fix the graph in the source and compile it again",
                       json{{"source", sbsRel.generic_string()}, {"produced", json::array()}});
    };
    if (run->exitCode != 0 || !fs::is_regular_file(sbsar, ec)) {
        return failed(why.empty() ? fmt::format("the graph did not compile (the compiler stopped with code {})", run->exitCode)
                                  : "the graph did not compile: " + why);
    }
    // The cooker prints an error and still exits 0 for a graph it only half understood (a connection to a node that is
    // not there). Whether the material is usable is not in the message: it is what the material does, so each graph is
    // rendered once, small, and the ones whose outputs come out are kept.
    json dropped = json::array();
    std::vector<std::string> keptGraphs;
    // What it printed: errors, tidied; or, with none, its warnings (a library node asked for an output it does not have
    // only warns, and the output is then blank).
    const std::string note = why.empty() ? tidyCookerMessage(run->out, run->err, project, packages, true) : why;
    if (!note.empty()) {
        auto verdict = verifyMaterial(sbsar, project, cancelled);
        if (!verdict) {
            if (cancelled && cancelled()) {
                dropProduced();
                return refused(ToolErrorCode::Cancelled, "designer.cook was cut off: AV Gen stopped the Designer run",
                               "do not retry it now", json{{"cutOff", true}, {"produced", json::array()}, {"source", sbsRel.generic_string()}});
            }
            return failed("the graph did not compile: " + note);
        }
        // A graph the compiler left out of the material is as lost as one that renders nothing.
        for (const std::string& id : graphIdsOf(text)) {
            const bool listed = std::any_of(verdict->good.begin(), verdict->good.end(), [&](const std::string& g) { return g == id; }) ||
                                std::any_of(verdict->bad.begin(), verdict->bad.end(), [&](const auto& b) { return b.first == id; });
            if (!listed) {
                verdict->bad.emplace_back(id, "the compiler left it out");
            }
        }
        if (verdict->good.empty()) {
            std::string detail;
            for (const auto& [graph, what] : verdict->bad) {
                detail += fmt::format(" '{}': {}.", graph, what);
            }
            return failed("the graph did not compile: " + note + (detail.empty() ? std::string{} : ". Nothing usable came out:" + detail));
        }
        if (!verdict->bad.empty()) {
            // Compile again without the broken graphs, so the material holds only graphs that work. The source the agent
            // wrote is left as it is, to fix; the copy sits beside it so its relative dependencies still resolve.
            std::string trimmed = text;
            for (const auto& [graph, what] : verdict->bad) {
                const std::string tag = "<identifier v=\"" + graph + "\"/>";
                for (std::size_t at = trimmed.find("<graph>"); at != std::string::npos; at = trimmed.find("<graph>", at + 1)) {
                    const std::size_t end = trimmed.find("</graph>", at);
                    const std::size_t id = trimmed.find(tag, at);
                    if (end != std::string::npos && id != std::string::npos && id < end) {
                        trimmed.erase(at, end + 8 - at);
                        break;
                    }
                }
                dropped.push_back(json{{"graph", graph}, {"why", what}});
            }
            const fs::path copy = full.parent_path() / ("." + stem + ".kept.sbs");
            (void)saveText(root, copy, trimmed);
            auto again = runTool("sbscooker", {"--output-path", resolvedPath(project / outRel).string(), "--output-name", stem,
                                               copy.string()},
                                 project, cancelled);
            fs::remove(copy, ec);
            if (!again || again->cutOff || again->exitCode != 0 || !fs::is_regular_file(sbsar, ec)) {
                return failed("the graph did not compile: " + note);
            }
            auto second = verifyMaterial(sbsar, project, cancelled);
            if (!second || !second->bad.empty() || second->good.empty()) {
                return failed("the graph did not compile: " + note);
            }
            keptGraphs = second->good;
            produced = producedFiles(project, before, scanArtFolder(project), &removed);
        }
    }
    api::CallResult r;
    r.result = json{{"material", (outRel / (stem + ".sbsar")).generic_string()},
                    {"source", sbsRel.generic_string()},
                    {"produced", producedJson(produced)}};
    if (!note.empty()) {
        r.result["warnings"] = note; // what the compiler said about a material that was checked and works
    }
    if (!dropped.empty()) {
        r.result["graphs"] = keptGraphs;
        r.result["droppedGraphs"] = dropped;
    }
    r.summary = fmt::format("compiled {} into {}", sbsRel.generic_string(), (outRel / (stem + ".sbsar")).generic_string());
    return r;
}

api::CallResult DesignerLane::bake(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    const std::string asset = arguments.value("asset", std::string{});
    if (!std::regex_match(asset, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable asset name", asset));
    }
    const int size = arguments.value("size", 1024);
    if (size < kMinSize || size > kMaxSize || !powerOfTwo(size)) {
        return refused(ToolErrorCode::OutOfRange, fmt::format("size {} is not a power of two from {} to {}", size, kMinSize, kMaxSize));
    }
    const fs::path root = resolvedPath(project);
    const auto meshArg = [&](const char* key) -> Result<fs::path> {
        const fs::path given{arguments.at(key).get<std::string>()};
        const fs::path full = resolvedPath(given.is_absolute() ? given : root / given);
        const std::string ext = lower(full.extension().string());
        std::error_code ec;
        if (!inside(full, root) || !fs::is_regular_file(full, ec) ||
            (ext != ".glb" && ext != ".gltf" && ext != ".fbx" && ext != ".obj")) {
            return fail("there is no GLB, glTF, FBX or OBJ '{}' in the project", given.string());
        }
        return full;
    };
    if (!arguments.contains("mesh")) {
        return refused(ToolErrorCode::InvalidArguments, "name the model to bake for");
    }
    auto mesh = meshArg("mesh");
    if (!mesh) {
        return refused(ToolErrorCode::NotFound, mesh.error().message);
    }
    std::optional<fs::path> high;
    if (arguments.contains("high")) {
        auto h = meshArg("high");
        if (!h) {
            return refused(ToolErrorCode::NotFound, h.error().message);
        }
        high = *h;
    }
    static const std::map<std::string, std::string> kBakers{{"ambientOcclusion", "AmbientOcclusion.Raytraced"},
                                                             {"curvature", "Curvature.Raytraced"},
                                                             {"thickness", "Thickness.Raytraced"},
                                                             {"worldNormal", "Normal.TangentToWorld"},
                                                             {"position", "Position.Rasterised"}};
    // These two read the low model alone: they take no high-poly scene and refuse the option for one.
    static const std::set<std::string> kLowOnly{"worldNormal", "position"};
    std::vector<std::string> maps{"ambientOcclusion", "curvature"};
    if (arguments.contains("maps")) {
        maps.clear();
        for (const json& m : arguments.at("maps")) {
            const std::string map = m.get<std::string>();
            if (!kBakers.contains(map)) {
                return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a map the baker makes", map),
                               "ambientOcclusion, curvature, thickness, worldNormal or position");
            }
            maps.push_back(map);
        }
    }
    const fs::path outRel = fs::path("art") / "work" / asset / "maps";
    std::error_code ec;
    fs::create_directories(project / outRel, ec);
    const ArtFolderState before = scanArtFolder(project);
    json written = json::object();
    std::string problems;
    for (const std::string& map : maps) {
        const std::string fileStem = fmt::format("{}_{}", asset, map == "ambientOcclusion" ? "ao" : map);
        std::vector<std::string> args{kBakers.at(map), "--cpu", "--inputs", mesh->string(), "--output_path",
                                      resolvedPath(project / outRel).string(), "--output_name", fileStem,
                                      "--output_format", "png", "--output_size", fmt::format("{},{}", size, size)};
        if (kLowOnly.contains(map)) {
            // nothing more: no high-poly scene
        } else if (high) {
            args.insert(args.end(), {"--high_scene_paths", high->string()});
        } else {
            args.insert(args.end(), {"--use_lowdef_as_highdef", "true"});
        }
        auto run = runTool("substance3d_baker", args, project, cancelled);
        if (!run) {
            return refused(ToolErrorCode::Internal, "Designer's baker could not be started: " + run.error().message);
        }
        if (run->cutOff) {
            std::vector<std::string> removed;
            for (const ProducedFile& f : producedFiles(project, before, scanArtFolder(project), &removed)) {
                fs::remove(project / f.path, ec);
            }
            return refused(ToolErrorCode::Cancelled, "designer.bake_mesh_maps was cut off: AV Gen stopped the Designer run",
                           "do not retry it now", json{{"cutOff", true}, {"produced", json::array()}});
        }
        const std::string p = problemsOf(run->out, run->err);
        const fs::path file = project / outRel / (fileStem + ".png");
        if (run->exitCode != 0 || !fs::is_regular_file(file, ec)) {
            return refused(ToolErrorCode::Internal,
                           fmt::format("the {} bake failed (exit {}){}", map, run->exitCode, p.empty() ? "" : ": " + p),
                           "check the model has UVs, or try another format");
        }
        if (!p.empty()) {
            problems += p + "\n";
        }
        written[map] = (outRel / (fileStem + ".png")).generic_string();
    }
    std::vector<std::string> removed;
    const std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    api::CallResult r;
    r.result = json{{"maps", written}, {"size", size}, {"produced", producedJson(produced)}};
    if (!problems.empty()) {
        r.result["warnings"] = trim(problems);
    }
    r.summary = fmt::format("baked {} map{} for {}", written.size(), written.size() == 1 ? "" : "s", asset);
    return r;
}

api::CallResult DesignerLane::blend(const json& arguments, const fs::path& project) const {
    const std::string name = arguments.value("name", std::string{});
    if (!std::regex_match(name, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable name", name),
                       "lower case letters, digits, '_' and '-', starting with a letter or digit");
    }
    const std::string asset = arguments.value("asset", std::string{});
    if (!asset.empty() && !std::regex_match(asset, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable asset name", asset));
    }
    for (const char* k : {"under", "over", "mask"}) {
        if (!arguments.contains(k)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is needed", k));
        }
    }
    if (!arguments.at("under").is_object() || !arguments.at("over").is_object()) {
        return refused(ToolErrorCode::InvalidArguments, "under and over are map sets: map name to PNG");
    }
    const double strength = arguments.value("strength", 1.0);
    if (!(strength >= 0.0 && strength <= 1.0)) {
        return refused(ToolErrorCode::OutOfRange, "strength is from 0 to 1");
    }
    const bool invert = arguments.value("invert", false);

    // Every image is a PNG inside the project, and every one the mask's size.
    const fs::path root = resolvedPath(project);
    const auto image = [&](const std::string& field, const std::string& given) -> Result<scene::TextureData> {
        const fs::path g{given};
        const fs::path full = resolvedPath(g.is_absolute() ? g : root / g);
        std::error_code ec;
        if (!inside(full, root) || !fs::is_regular_file(full, ec) || lower(full.extension().string()) != ".png") {
            return fail("{}: there is no PNG '{}' in the project", field, given);
        }
        auto t = loadMap(full);
        if (!t) {
            return fail("{}: '{}' cannot be read: {}", field, given, t.error().message);
        }
        if (t->format == scene::TextureFormat::Rgba32Float) {
            return fail("{}: '{}' is not an 8-bit or 16-bit PNG", field, given);
        }
        return t;
    };
    static const std::vector<std::string> kMaps{"baseColor", "orm", "normal", "height", "emissive", "opacity"};
    const auto known = [](const std::string& m) { return std::find(kMaps.begin(), kMaps.end(), m) != kMaps.end(); };
    auto mask = image("mask", arguments.at("mask").get<std::string>());
    if (!mask) {
        return refused(ToolErrorCode::NotFound, mask.error().message);
    }
    std::map<std::string, scene::TextureData> under;
    std::map<std::string, scene::TextureData> over;
    for (auto* set : {&under, &over}) {
        const char* field = set == &under ? "under" : "over";
        for (const auto& [m, v] : arguments.at(field).items()) {
            if (!known(m)) {
                return refused(ToolErrorCode::InvalidArguments, fmt::format("{}: '{}' is not a map name", field, m),
                               "baseColor, orm, normal, height, emissive or opacity");
            }
            auto t = image(fmt::format("{}/{}", field, m), v.get<std::string>());
            if (!t) {
                return refused(ToolErrorCode::NotFound, t.error().message);
            }
            if (t->width != mask->width || t->height != mask->height) {
                return refused(ToolErrorCode::InvalidArguments,
                               fmt::format("{}/{} is {}x{} and the mask is {}x{}", field, m, t->width, t->height,
                                           mask->width, mask->height),
                               "render both map sets at the mask's size, then blend");
            }
            (*set)[m] = std::move(*t);
        }
    }
    if (under.empty()) {
        return refused(ToolErrorCode::InvalidArguments, "the under set names no map");
    }

    const fs::path outRel = asset.empty() ? fs::path("art") / "materials" / name : fs::path("art") / "work" / asset / "maps";
    const fs::path outDir = project / outRel;
    std::error_code ec;
    const ArtFolderState before = scanArtFolder(project);
    const std::size_t pixels = static_cast<std::size_t>(mask->width) * mask->height;
    json maps = json::object();
    std::vector<std::string> notes;
    for (const std::string& m : kMaps) {
        const auto u = under.find(m);
        if (u == under.end()) {
            if (over.contains(m)) {
                notes.push_back(fmt::format("over/{} has no under map to blend with and was left out", m));
            }
            continue;
        }
        scene::TextureData out = u->second;
        if (const auto o = over.find(m); o != over.end()) {
            const std::vector<std::uint8_t>& a = u->second.data;
            const std::vector<std::uint8_t>& b = o->second.data;
            for (std::size_t i = 0; i < pixels; ++i) {
                double w = mask->data[i * 4] / 255.0;
                w = (invert ? 1.0 - w : w) * strength;
                if (m == "normal") {
                    double n[3];
                    for (int c = 0; c < 3; ++c) {
                        const double na = a[i * 4 + c] / 127.5 - 1.0;
                        const double nb = b[i * 4 + c] / 127.5 - 1.0;
                        n[c] = na + (nb - na) * w;
                    }
                    const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    for (int c = 0; c < 3; ++c) {
                        const double v = len > 1e-6 ? n[c] / len : (c == 2 ? 1.0 : 0.0);
                        out.data[i * 4 + c] = static_cast<std::uint8_t>(std::clamp(std::lround((v + 1.0) * 127.5), 0L, 255L));
                    }
                } else {
                    for (int c = 0; c < 4; ++c) {
                        const double v = a[i * 4 + c] + (b[i * 4 + c] - a[i * 4 + c]) * w;
                        out.data[i * 4 + c] = static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
                    }
                }
            }
        }
        const std::string file = fmt::format("{}_{}.png", name, m);
        if (auto w = savePng(project, outDir / file, out); !w) {
            return refused(ToolErrorCode::Internal, "cannot write the maps: " + w.error().message);
        }
        maps[m] = (outRel / file).generic_string();
    }

    // The recipe is the source, as for a render: the call's arguments as given.
    const fs::path recipeRel = fs::path("art") / "src" / "designer" / (name + ".recipe.json");
    {
        json replay = json::object();
        for (const char* k : {"name", "asset", "under", "over", "mask", "strength", "invert"}) {
            if (arguments.contains(k)) {
                replay[k] = arguments.at(k);
            }
        }
        if (!saveText(project, project / recipeRel,
                      json{{"tool", "designer.blend_maps"}, {"arguments", replay}, {"maps", maps}}.dump(2) + "\n")) {
            return refused(ToolErrorCode::Internal, "cannot write the recipe " + recipeRel.generic_string());
        }
    }
    std::vector<std::string> removed;
    const std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    api::CallResult r;
    r.result = json{{"maps", maps}, {"folder", outRel.generic_string()}, {"size", mask->width},
                    {"produced", producedJson(produced)}, {"source", recipeRel.generic_string()}};
    if (!notes.empty()) {
        r.result["notes"] = notes;
    }
    std::string list;
    for (const auto& [k, v] : maps.items()) {
        list += (list.empty() ? "" : ", ") + k;
    }
    r.summary = fmt::format("blended {} in {}: {}", name, outRel.generic_string(), list);
    return r;
}

// ---- reading and editing a graph --------------------------------------------------------------------------------------

namespace {

constexpr std::size_t kDesignerPackageMaxBytes = 16u << 20;

// An .sbs the agent names under the project's art/src folder, as designer.cook takes one.
Result<fs::path> sbsUnderArtSrc(const std::string& given, const fs::path& project) {
    const fs::path root = resolvedPath(project);
    const fs::path g{given};
    const fs::path full = resolvedPath(g.is_absolute() ? g : root / g);
    if (!inside(full, root / "art" / "src") || full.extension() != ".sbs") {
        return fail("'{}' is not an .sbs under the project's art/src folder", given);
    }
    return full;
}

// Whole-image statistics of one rendered output.
json outputStats(const scene::TextureData& t) {
    std::array<double, 4> sum{};
    const std::size_t px = static_cast<std::size_t>(t.width) * t.height;
    for (std::size_t i = 0; i < px && i * 4 + 3 < t.data.size(); ++i) {
        for (std::size_t c = 0; c < 4; ++c) {
            sum[c] += t.data[i * 4 + c];
        }
    }
    json mean = json::array();
    for (const double v : sum) {
        mean.push_back(px == 0 ? 0.0 : std::round(v / static_cast<double>(px) / 255.0 * 1000.0) / 1000.0);
    }
    return json{{"mean", mean}};
}

} // namespace

api::CallResult DesignerLane::nodeCatalogue(const json& arguments) {
    std::shared_ptr<DesignerCatalogue> cat;
    {
        const std::lock_guard lock(mutex_);
        cat = catalogue_;
    }
    if (cat == nullptr) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Designer's node definitions are not available");
    }
    api::CallResult out;
    if (arguments.contains("nodes")) {
        const json& list = arguments.at("nodes");
        if (!list.is_array() || list.empty() || list.size() > 8) {
            return refused(ToolErrorCode::InvalidArguments, "nodes is a list of 1 to 8 nodes: a name, or {node, package}");
        }
        json found = json::array();
        for (const json& item : list) {
            std::string name;
            std::string package;
            if (item.is_string()) {
                name = item.get<std::string>();
            } else if (item.is_object() && item.contains("node") && item.at("node").is_string()) {
                name = item.at("node").get<std::string>();
                package = item.value("package", std::string{});
            } else {
                return refused(ToolErrorCode::InvalidArguments, "nodes is a list of 1 to 8 nodes: a name, or {node, package}");
            }
            auto d = cat->detail(name, package);
            if (!d) {
                return refused(ToolErrorCode::NotFound, d.error().message);
            }
            found.push_back(std::move(*d));
        }
        out.result = json{{"nodes", std::move(found)}};
        out.summary = fmt::format("read {} nodes", list.size());
        return out;
    }
    if (arguments.contains("node")) {
        auto d = cat->detail(arguments.at("node").get<std::string>(), arguments.value("package", std::string{}));
        if (!d) {
            return refused(ToolErrorCode::NotFound, d.error().message);
        }
        out.result = std::move(*d);
        out.summary = fmt::format("read the node '{}'", out.result.value("name", std::string{}));
        return out;
    }
    auto r = cat->search(arguments.value("query", std::string{}), arguments.value("kind", std::string{}),
                         std::clamp(arguments.value("limit", 20), 1, 100));
    if (!r) {
        return refused(ToolErrorCode::InvalidArguments, r.error().message);
    }
    out.result = std::move(*r);
    out.summary = fmt::format("{} node(s) found", out.result.value("total", 0));
    return out;
}

api::CallResult DesignerLane::inspectGraph(const json& arguments, const fs::path& project) {
    if (!arguments.contains("sbs") || !arguments.at("sbs").is_string()) {
        return refused(ToolErrorCode::InvalidArguments, "give sbs: a graph under art/src, or designer:<package>");
    }
    std::shared_ptr<DesignerCatalogue> cat;
    {
        const std::lock_guard lock(mutex_);
        cat = catalogue_;
    }
    const std::string given = arguments.at("sbs").get<std::string>();
    fs::path full;
    std::string shown;
    std::size_t cap = kSbsMaxBytes;
    if (given.rfind("designer:", 0) == 0) {
        const std::string pkg = given.substr(9);
        if (cat == nullptr || !cat->ensureLoaded()) {
            return refused(ToolErrorCode::Unavailable, "Substance 3D Designer's packages are not available");
        }
        if (!std::regex_match(pkg, std::regex("^[A-Za-z0-9_]+$"))) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a Designer package name", pkg));
        }
        full = cat->packagesDir() / (pkg + ".sbs");
        shown = "designer:" + pkg;
        cap = kDesignerPackageMaxBytes;
        std::error_code ec;
        if (!fs::is_regular_file(full, ec)) {
            return refused(ToolErrorCode::NotFound, fmt::format("Designer has no package '{}' (search designer.node_catalogue: a library graph's package is listed)", pkg));
        }
    } else {
        auto f = sbsUnderArtSrc(given, project);
        if (!f) {
            return refused(ToolErrorCode::InvalidArguments, f.error().message,
                           "name an .sbs under art/src/designer/, or designer:<package>");
        }
        full = *f;
        shown = full.lexically_relative(resolvedPath(project)).generic_string();
        std::error_code ec;
        if (!fs::is_regular_file(full, ec)) {
            return refused(ToolErrorCode::NotFound, fmt::format("there is no .sbs '{}' in the project", given));
        }
    }
    std::error_code ec;
    if (fs::file_size(full, ec) > cap) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is larger than {} MB, the most designer.inspect_graph reads", shown, cap >> 20));
    }
    const std::string text = readCapped(full, cap + 1);
    auto root = parseSbsXml(text);
    if (!root) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}': {}", shown, root.error().message));
    }
    SbsInspectOptions opt;
    opt.graph = arguments.value("graph", std::string{});
    opt.nodeOffset = arguments.value("offset", static_cast<std::size_t>(0));
    auto j = inspectSbs(**root, opt, cat.get());
    if (!j) {
        return refused(ToolErrorCode::NotFound, j.error().message);
    }
    api::CallResult out;
    out.result = std::move(*j);
    out.result["source"] = shown;
    out.summary = fmt::format("read {}", shown);
    return out;
}

Result<std::map<std::string, scene::TextureData>> DesignerLane::proofRender(const fs::path& sbsar, const std::string& graph,
                                                                            const fs::path& project,
                                                                            const std::function<bool()>& cancelled) {
    auto graphs = infoFor(sbsar, project, cancelled);
    if (!graphs) {
        return std::unexpected(graphs.error());
    }
    const SbsarGraph* g = nullptr;
    for (const SbsarGraph& c : *graphs) {
        if (c.name == graph) {
            g = &c;
        }
    }
    if (g == nullptr && !graphs->empty()) {
        g = &graphs->front();
    }
    if (g == nullptr) {
        return fail("the compiled material has no graph");
    }
    fs::path dir;
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return std::unexpected(s.error());
        }
        dir = scratch_ / "proof" / fmt::format("{}", ++runs_);
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    auto run = runTool("sbsrender",
                       {"render", "--engine", "neon", "--output-bit-depth", "8", "--output-format", "png", "--output-name",
                        "{outputNodeName}", "--input-graph", g->url, "--cpu-count", "2", "--memory-budget", "2000", "--set-value",
                        "$outputsize@6,6", "--output-path", dir.string(), sbsar.string()},
                       project, cancelled);
    if (!run) {
        fs::remove_all(dir, ec);
        return std::unexpected(run.error());
    }
    if (run->cutOff || run->timedOut || run->exitCode != 0) {
        fs::remove_all(dir, ec);
        return fail(run->cutOff ? "cut off" : run->timedOut ? "the proof render ran too long" : "the proof render failed");
    }
    auto outputs = parseSbsrenderResult(run->out);
    if (!outputs) {
        fs::remove_all(dir, ec);
        return std::unexpected(outputs.error());
    }
    std::map<std::string, scene::TextureData> maps;
    for (const SbsarOutput& want : g->outputs) {
        const auto at = std::find_if(outputs->begin(), outputs->end(), [&](const RenderedOutput& o) { return o.id == want.id; });
        if (at == outputs->end() || !inside(resolvedPath(at->file), resolvedPath(dir))) {
            continue;
        }
        if (auto img = loadRunMap(at->file); img && img->width > 0) {
            maps.emplace(want.id, std::move(*img));
        }
    }
    fs::remove_all(dir, ec);
    return maps;
}

api::CallResult DesignerLane::editGraph(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    const bool byPath = arguments.contains("sbs");
    const bool byName = arguments.contains("name");
    if (byPath == byName) {
        return refused(ToolErrorCode::InvalidArguments,
                       "give either sbs (a graph under art/src) or name (to start a new empty graph), not both");
    }
    if (!arguments.contains("edits") || !arguments.at("edits").is_array() || arguments.at("edits").empty()) {
        return refused(ToolErrorCode::InvalidArguments, "give edits: a list of edits (see this tool's description)");
    }
    std::shared_ptr<DesignerCatalogue> cat;
    {
        const std::lock_guard lock(mutex_);
        cat = catalogue_;
    }
    if (cat == nullptr || !cat->ensureLoaded()) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Designer's node definitions are not available");
    }
    const fs::path root = resolvedPath(project);
    fs::path full;
    std::string stem;
    std::error_code ec;
    std::string text;
    bool created = false;
    if (byPath) {
        auto f = sbsUnderArtSrc(arguments.at("sbs").get<std::string>(), project);
        if (!f) {
            return refused(ToolErrorCode::InvalidArguments, f.error().message, "name an .sbs under art/src/designer/");
        }
        full = *f;
        if (!fs::is_regular_file(full, ec)) {
            return refused(ToolErrorCode::NotFound, fmt::format("there is no .sbs '{}' in the project (to start one, pass name)",
                                                                arguments.at("sbs").get<std::string>()));
        }
        if (fs::file_size(full, ec) > kSbsMaxBytes) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("the graph is larger than {} MB, the most designer.edit_graph takes", kSbsMaxBytes >> 20));
        }
        stem = lower(full.stem().string());
        text = readCapped(full, kSbsMaxBytes + 1);
    } else {
        stem = arguments.at("name").get<std::string>();
        if (!std::regex_match(stem, kNamePattern)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable name", stem),
                           "lower case letters, digits, '_' and '-' (\"terracotta_tiles\")");
        }
        full = root / "art" / "src" / "designer" / (stem + ".sbs");
        if (fs::exists(full, ec)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("art/src/designer/{}.sbs exists: edit it with sbs", stem));
        }
        text = newSbsPackage(stem);
        created = true;
    }
    if (!std::regex_match(stem, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments,
                       fmt::format("'{}' is not a usable material name: rename the .sbs with lower case letters, digits, '_' and '-'",
                                   full.stem().string()));
    }
    auto doc = parseSbsXml(text);
    if (!doc) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("the graph cannot be read: {}", doc.error().message),
                       "fix the file's XML first");
    }
    auto edited = editSbs(**doc, arguments.value("graph", std::string{}), arguments.at("edits"), cat.get());
    if (!edited) {
        return refused(ToolErrorCode::InvalidArguments, edited.error().message, "nothing was written; fix the edit and call again");
    }
    {
        std::string why;
        int n = 0;
        for (const SbsProblem& p : edited->introduced) {
            if (p.severity == "error" && n++ < 4) {
                why += fmt::format("{}{}: {}", why.empty() ? "" : "; ", p.where, p.message);
            }
        }
        if (n > 0) {
            return refused(ToolErrorCode::InvalidArguments,
                           fmt::format("the edits would leave the graph with {} problem(s): {}", n, why),
                           "nothing was written; fix the edits and call again");
        }
    }
    if (auto ok = checkSbsGraph(edited->xml, full, root); !ok) {
        return refused(ToolErrorCode::InvalidArguments, ok.error().message, "nothing was written");
    }
    const std::string rel = full.lexically_relative(root).generic_string();
    api::CallResult r;
    r.result = json{{"source", rel}, {"applied", edited->report.at("applied")}, {"nodes", edited->report.at("created")},
                    {"problems", edited->report.at("problems")}};
    if (created) {
        r.result["newGraph"] = true;
    }
    if (arguments.value("check", false)) {
        r.result["written"] = false;
        r.summary = fmt::format("checked {} edit(s) to {}: nothing written", edited->report.at("applied").size(), rel);
        return r;
    }
    const bool prove = arguments.value("render", true);
    // What the outputs looked like before, from the file as it is now.
    std::map<std::string, scene::TextureData> before;
    std::string graphId = arguments.value("graph", std::string{});
    if (graphId.empty()) {
        graphId = (*doc)->child("content") != nullptr && (*doc)->child("content")->child("graph") != nullptr
                      ? (*doc)->child("content")->child("graph")->childV("identifier")
                      : stem;
    }
    if (prove && !created) {
        fs::path dir;
        {
            const std::lock_guard lock(mutex_);
            if (auto s = ensureScratchLocked(); !s) {
                return refused(ToolErrorCode::Internal, s.error().message);
            }
            dir = scratch_ / "before" / fmt::format("{}", ++runs_);
        }
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        auto cooked = runTool("sbscooker", {"--output-path", dir.string(), "--output-name", "before", full.string()}, project, cancelled);
        if (cooked && !cooked->cutOff && cooked->exitCode == 0 && fs::is_regular_file(dir / "before.sbsar", ec)) {
            if (auto b = proofRender(dir / "before.sbsar", graphId, project, cancelled)) {
                before = std::move(*b);
            }
        }
        fs::remove_all(dir, ec);
        if (cancelled && cancelled()) {
            return refused(ToolErrorCode::Cancelled, "designer.edit_graph was cut off: AV Gen stopped the Designer run",
                           "do not retry it now", json{{"cutOff", true}});
        }
    }
    // Write: the old file kept beside it, the new one in its place.
    const fs::path backup = full.parent_path() / (full.filename().string() + "1");
    std::string original;
    if (!created) {
        original = text;
        if (!clearArtTarget(root, backup)) { // a link left there would have the copy written through it
            return refused(ToolErrorCode::Internal, fmt::format("cannot keep the previous '{}'", rel));
        }
        fs::copy_file(full, backup, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            return refused(ToolErrorCode::Internal, fmt::format("cannot keep the previous '{}': {}", rel, ec.message()));
        }
    }
    const auto restore = [&] {
        if (created) {
            fs::remove(full, ec);
        } else {
            fs::copy_file(backup, full, fs::copy_options::overwrite_existing, ec);
        }
    };
    {
        const fs::path tmp = full.parent_path() / ("." + stem + ".sbs.tmp");
        if (!saveText(root, tmp, edited->xml)) {
            fs::remove(tmp, ec);
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}'", rel));
        }
        fs::rename(tmp, full, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}'", rel));
        }
    }
    api::CallResult cooked = cook(json{{"sbs", rel}}, project, cancelled);
    if (!cooked.success) {
        restore();
        const std::string why = cooked.error ? cooked.error->message : std::string{"the graph did not compile"};
        if (cooked.error && cooked.error->code == ToolErrorCode::Cancelled) {
            return cooked;
        }
        return refused(ToolErrorCode::InvalidArguments,
                       fmt::format("the edited graph did not compile, so the file is as it was: {}", why),
                       "fix the edits and call again");
    }
    r.result["written"] = true;
    if (!created) {
        r.result["backup"] = backup.lexically_relative(root).generic_string();
    }
    for (const char* k : {"material", "produced", "warnings", "graphs", "droppedGraphs"}) {
        if (cooked.result.contains(k)) {
            r.result[k] = cooked.result.at(k);
        }
    }
    if (prove) {
        const fs::path sbsar = root / cooked.result.at("material").get<std::string>();
        auto after = proofRender(sbsar, graphId, project, cancelled);
        if (after) {
            json outs = json::object();
            for (const auto& [id, img] : *after) {
                json o = outputStats(img);
                if (const auto b = before.find(id); b != before.end()) {
                    o["before"] = outputStats(b->second).at("mean");
                    o["changed"] = b->second.data != img.data;
                }
                outs[id] = std::move(o);
            }
            r.result["proof"] = json{{"size", 64}, {"outputs", outs}, {"compared", !before.empty()}};
        } else if (cancelled && cancelled()) {
            return refused(ToolErrorCode::Cancelled, "designer.edit_graph was cut off: AV Gen stopped the Designer run",
                           "do not retry it now", json{{"cutOff", true}});
        } else {
            r.result["proof"] = json{{"error", after.error().message}};
        }
    }
    r.summary = fmt::format("edited {}: {} edit(s), compiled into {}", rel, edited->report.at("applied").size(),
                            cooked.result.value("material", std::string{}));
    return r;
}

} // namespace avgen::ai
