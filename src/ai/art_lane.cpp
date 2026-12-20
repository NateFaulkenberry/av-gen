#include "ai/art_lane.hpp"

#include "ai/art_sandbox.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <regex>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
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

constexpr std::string_view kLiveWhyBlender = "a Blender run takes the machine's CPU, which stalls the live frame";
constexpr std::string_view kLiveWhyHoudini = "a Houdini run takes the machine's CPU, which stalls the live frame";
constexpr std::uintmax_t kHashCap = 512ull << 20;
constexpr std::size_t kOutputCap = 32u << 10;
// blender-mcp's own CLI timeout is 120 s; a call that outlives the lane's is killed with its group.
constexpr const char* kRunDescription =
    "Run a Python script in a fresh headless Blender (no window ever opens) inside AV Gen's sandbox. The script runs with "
    "full `bpy`; assign a JSON-serialisable value (dict, list, string, number) to `result` to return data. It can write ONLY under the project's art/ "
    "folder: put exported models in AVGEN_OUT (art/out/, GLB, Y-up, one node per part) and small preview PNGs in "
    "AVGEN_PREVIEW (art/preview/). Every run starts from an empty scene (or the .blend you name under the project) and "
    "Studio prepends a prelude that sets Cycles on the CPU and a small render size: keep it that way, never switch to "
    "the GPU or EEVEE. When the run makes an asset, Studio saves the scene afterwards as its editable source, "
    "art/src/blender/<asset>.blend (textures packed): name the asset with `asset`, else the GLB the run exported names "
    "it. Never write sources into art/out. Open that .blend with `blendFile` to revise the asset. No network. The "
    "result lists the files the run produced and the source it kept. A run is cut off when a show starts.";

constexpr const char* kHoudiniRunDescription =
    "Run a Python script in a windowless Houdini (hython, the `hou` module) inside AV Gen's sandbox: procedural "
    "modelling with SOPs (terrain, rocks, scattering, fracture, growth, VEX). Your runs share one Houdini: the scene and "
    "your script's variables last from one run to the next until your work on the request ends, so build a network over "
    "several runs and inspect it as you go. The result's `session.started` is true when a run began in a new, empty "
    "Houdini (the first run, `fresh`, or after a run was stopped). `hipFile` loads a .hip file under the project, "
    "replacing the scene. When a run makes an "
    "asset, Studio keeps its editable source in art/src/houdini: the script as <asset>.py, the source of truth, and the "
    "scene Houdini saved at the end as <asset>.hipnc (.hiplc or .hip, as the licence writes); name the asset with "
    "`asset`. Never write sources into art/out. Open that file with `hipFile` to revise the asset. Assign a "
    "JSON-serialisable dict to `result` to return data. It can write ONLY under "
    "the project's art/ folder. Helpers: avgen_export_obj(node, asset) writes art/work/<asset>/<asset>.obj and a "
    "handoff.json; avgen_export_glb(node, asset) writes art/out/<asset>.glb when the licence allows it; avgen_preview(node, "
    "asset) renders a small Karma CPU preview into art/preview/. AVGEN_CAPABILITIES says what this licence allows: when "
    "gltfExport is false (Houdini Apprentice), export OBJ and make the GLB in Blender with blender.run. CPU only, no GPU "
    "and no OpenCL nodes; no network. The result lists the files the run produced and the source it kept. A run is cut "
    "off when a show starts.";

// ADR-3091 (amended): appended after the agent's script, so the save is Studio's and runs only when the script
// finished: textures packed into the file, then a copy of the scene saved into the lane's scratch folder. Studio then
// keeps it as art/src/blender/<asset>.blend.
std::string sourceEpilogue(const fs::path& file) {
    return fmt::format(R"PY(
# ---- AV Gen: keep the scene as the asset's editable source ----
import bpy as _avgen_bpy
try:
    _avgen_bpy.ops.file.pack_all()
except Exception:
    pass
_avgen_bpy.ops.wm.save_as_mainfile(filepath={}, copy=True, compress=True)
)PY",
                       json(file.string()).dump());
}

// Appended after the agent's script on every blender.run. blender-mcp returns `result` as structured content, which must
// be an object, so a plain string, number or list would be an error or lost. Anything JSON can hold that is not a dict
// is wrapped under a key Studio unwraps (outputOf); a value JSON cannot hold stops the run with a plain refusal.
std::string resultEpilogue() {
    return R"PY(
# ---- AV Gen: let `result` be any JSON value ----
if "result" in globals():
    import json as _avgen_json
    try:
        _avgen_json.dumps(result)
    except (TypeError, ValueError) as _avgen_e:
        raise TypeError("`result` must be JSON-serialisable (dict, list, str, number, bool or None): " + str(_avgen_e))
    if not isinstance(result, dict):
        result = {"_avgen_value": result}
)PY";
}

json blendFileSchema(const char* what) {
    return schema::string(fmt::format("{} A .blend file inside the project, relative to the project folder "
                                      "(\"art/src/obelisk.blend\").",
                                      what));
}

ToolAnnotations runAnnotations() {
    ToolAnnotations a;
    a.mutatesSession = true; // it writes files under art/: outside the snapshot domain, so not undoable (as a save)
    a.idempotent = false;
    a.undoable = false;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.expensive = true;
    a.permissions = {"write", "subprocess"};
    return withLive(a, LiveShow::Never, kLiveWhyBlender);
}

ToolAnnotations blendReadAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.permissions = {"read", "subprocess"};
    return withLive(a, LiveShow::Never, kLiveWhyBlender);
}

ToolAnnotations houdiniRunAnnotations() {
    ToolAnnotations a = runAnnotations();
    return withLive(a, LiveShow::Never, kLiveWhyHoudini);
}

ToolAnnotations docsAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = false;
    return withLive(a, LiveShow::Safe);
}

json inputSchemaFor(ArtToolSpec::Args args) {
    switch (args) {
    case ArtToolSpec::Args::Run:
        return schema::object({{"code", schema::string("The Python script. Assign a dict to `result` to return data.")},
                               {"blendFile", blendFileSchema("Optional: open this file first instead of an empty scene.")},
                               {"asset", schema::string("The asset this run makes or changes (letters, digits, - and _): "
                                                        "its source is kept as art/src/blender/<asset>.blend. Default: "
                                                        "the GLB the run exported into art/out.")}},
                              {"code"});
    case ArtToolSpec::Args::BlendFile:
        return schema::object({{"blendFile", blendFileSchema("The file to inspect.")}}, {"blendFile"});
    case ArtToolSpec::Args::Search:
        return schema::object({{"query", schema::string("Words to search for")},
                               {"maxResults", schema::integer("At most this many hits (default 20)", 1, 100)},
                               {"context", schema::integer("Lines of context around each hit (default 0)", 0, 20)}},
                              {"query"});
    case ArtToolSpec::Args::Identifier:
        return schema::object(
            {{"identifier", schema::string("A Python API identifier (\"bpy.types.Object\"), or a module pattern ending in *")}},
            {"identifier"});
    case ArtToolSpec::Args::HoudiniRun:
        return schema::object(
            {{"code", schema::string("The Python script (`hou` is imported). Assign a dict to `result` to return data.")},
             {"hipFile", schema::string("Optional: open this .hip/.hipnc file first, relative to the project folder "
                                        "(\"art/src/houdini/rocks.hipnc\").")},
             {"asset", schema::string("The asset this run makes (letters, digits, - and _): its source is kept as "
                                      "art/src/houdini/<asset>.py and the saved scene beside it. Without it the asset is "
                                      "named by what the run wrote into art/out or art/work/<asset>/.")},
             {"fresh", schema::boolean("Optional: start a new Houdini with an empty scene instead of continuing the "
                                       "one your earlier runs built")},
             {"timeoutSeconds", schema::integer("Optional: stop the run after this many seconds (default 300, at most 900)",
                                                10, 900)}},
            {"code"});
    case ArtToolSpec::Args::HoudiniSearch:
        return schema::object(
            {{"query", schema::string("Words to search for (\"scatter points on a surface\", \"hou.Geometry.saveToFile\")")},
             {"section", schema::string("Optional: hom (the hou Python API), nodes (every node and its parameters), vex, io")},
             {"maxResults", schema::integer("At most this many pages (default 10)", 1, 50)}},
            {"query"});
    case ArtToolSpec::Args::HoudiniPage:
        return schema::object({{"page", schema::string("A page from houdini.search_docs (\"nodes/sop/scatter\")")},
                               {"offset", schema::integer("Optional: where to continue a long page (its nextOffset)", 0,
                                                          100000000)}},
                              {"page"});
    }
    return schema::object({});
}

// Blender-mcp's arguments for an AV Gen call (the blend file already resolved, the prelude already prepended).
json mcpArguments(const ArtToolSpec& spec, const json& args, const fs::path& blend, const std::string& prelude) {
    switch (spec.args) {
    case ArtToolSpec::Args::Run:
        return json{{"blend_file", blend.string()}, {"code", prelude + args.at("code").get<std::string>()}};
    case ArtToolSpec::Args::BlendFile:
        return json{{"blend_file", blend.string()}};
    case ArtToolSpec::Args::Search: {
        json out{{"query", args.at("query")}};
        if (args.contains("maxResults")) {
            out["max_results"] = args.at("maxResults");
        }
        if (args.contains("context")) {
            out["context"] = args.at("context");
        }
        return out;
    }
    case ArtToolSpec::Args::Identifier:
        return json{{"identifier", args.at("identifier")}};
    case ArtToolSpec::Args::HoudiniRun:
    case ArtToolSpec::Args::HoudiniSearch:
    case ArtToolSpec::Args::HoudiniPage:
        break; // Studio runs these itself
    }
    return json::object();
}

// What blender-mcp answered, as data: its structured content when it gave one, else its text (capped).
json unwrapValue(json out) {
    const auto unwrap = [](json& v) {
        if (v.is_object() && v.size() == 1 && v.contains("_avgen_value")) {
            json inner = std::move(v["_avgen_value"]);
            v = std::move(inner);
        }
    };
    unwrap(out);
    if (out.is_object() && out.contains("result")) {
        unwrap(out["result"]);
    }
    return out;
}

json outputOf(const json& result) {
    if (result.contains("structuredContent") && !result["structuredContent"].is_null()) {
        const json& s = result["structuredContent"];
        if (s.dump().size() <= kOutputCap) {
            return unwrapValue(s);
        }
    }
    std::string text;
    for (const json& c : result.value("content", json::array())) {
        if (c.value("type", std::string{}) == "text") {
            text += c.value("text", std::string{});
        }
    }
    if (text.size() > kOutputCap) {
        text = text.substr(0, kOutputCap) + "\n... (cut at 32 KB)";
    }
    return json(text);
}

std::string errorText(const json& result) {
    std::string text;
    for (const json& c : result.value("content", json::array())) {
        if (c.value("type", std::string{}) == "text") {
            text += c.value("text", std::string{});
        }
    }
    if (text.size() > 4000) {
        text = text.substr(0, 4000) + " ...";
    }
    return text.empty() ? std::string("Blender reported an error") : text;
}

bool executable(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

fs::path onPath(std::string_view name, std::string_view pathEnv) {
    std::string_view rest = pathEnv;
    while (!rest.empty()) {
        const std::size_t colon = rest.find(':');
        const std::string_view dir = rest.substr(0, colon);
        if (!dir.empty() && dir.front() == '/') {
            const fs::path candidate = fs::path(std::string(dir)) / std::string(name);
            if (executable(candidate)) {
                return candidate;
            }
        }
        if (colon == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(colon + 1);
    }
    return {};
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

// One sandboxed process, waited for: the empty .blend. stdout and stderr go to /dev/null.
Result<int> runAndWait(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                       std::chrono::milliseconds timeout, const std::function<bool()>& cancelled, pid_t& running,
                       std::mutex& runningMutex) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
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
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    bool killed = false;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            break;
        }
        if (!killed && ((cancelled && cancelled()) || std::chrono::steady_clock::now() > deadline)) {
            (void)::killpg(pid, SIGKILL);
            killed = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    {
        const std::lock_guard lock(runningMutex);
        (void)::killpg(pid, SIGKILL); // anything it left behind in its group
        running = -1;
    }
    if (killed) {
        return fail("the run was cut off");
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

Result<void> writePrivate(const fs::path& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fail("cannot write '{}': {}", path.string(), std::strerror(errno));
    }
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            ::close(fd);
            return fail("cannot write '{}': {}", path.string(), std::strerror(errno));
        }
        done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return {};
}

std::atomic<int> gScratchCounter{0};

} // namespace

// ---- the tools -------------------------------------------------------------------------------------------------------

const std::vector<ArtToolSpec>& artToolSpecs() {
    using A = ArtToolSpec::Args;
    static const std::vector<ArtToolSpec> specs{
        {"blender", "blender.run", "execute_blender_code_for_cli", "Run a script in headless Blender", kRunDescription, A::Run,
         false, true},
        {"blender", "blender.summary", "get_blendfile_summary_datablocks_for_cli", "Summarise a .blend file",
         "Data-block counts, the active workspace and the render engine of a .blend file in the project, read by a "
         "headless Blender.",
         A::BlendFile, true, true},
        {"blender", "blender.missing_files", "get_blendfile_summary_missing_files_for_cli", "List a .blend file's missing files",
         "The external files (images, libraries, fonts, sounds, caches) a .blend file in the project refers to that are "
         "missing on disk.",
         A::BlendFile, true, true},
        {"blender", "blender.linked_libraries", "get_blendfile_summary_of_linked_libraries_for_cli",
         "List a .blend file's libraries", "The libraries a .blend file in the project links, directly and indirectly.",
         A::BlendFile, true, true},
        {"blender", "blender.path_info", "get_blendfile_summary_path_info_for_cli", "A .blend file's path info",
         "A .blend file's path, save state, age and backups.", A::BlendFile, true, true},
        {"blender", "blender.usage_guess", "get_blendfile_summary_usage_guess_for_cli", "Guess what a .blend file is for",
         "The likely uses of a .blend file in the project (modelling, animation, rendering ...), scored.", A::BlendFile,
         true, true},
        {"blender", "blender.search_api_docs", "search_api_docs", "Search Blender's Python API docs",
         "Full-text search over the bundled Blender Python API reference.", A::Search, true, false},
        {"blender", "blender.search_manual", "search_manual_docs", "Search the Blender manual",
         "Full-text search over the bundled Blender user manual.", A::Search, true, false},
        {"blender", "blender.python_api", "get_python_api_docs", "Blender Python API docs for an identifier",
         "The Blender Python API reference for one identifier, or the modules matching a pattern ending in *.",
         A::Identifier, true, false},
        {"houdini", "houdini.run", "", "Run a script in windowless Houdini", kHoudiniRunDescription, A::HoudiniRun, false,
         true},
        {"houdini", "houdini.search_docs", "", "Search Houdini's help",
         "Search the installed Houdini's own help: the hou Python API, every node and its parameters, VEX functions and "
         "the file formats. Answers page names to read with houdini.read_doc.",
         A::HoudiniSearch, true, false},
        {"houdini", "houdini.read_doc", "", "Read a Houdini help page",
         "One page of the installed Houdini's help (a node's parameters, a hou class's methods, a VEX function), as text.",
         A::HoudiniPage, true, false},
    };
    // Substance 3D Designer's tools (ADR-3093): their text and schemas are the Designer lane's own.
    static const std::vector<ArtToolSpec> all = [] {
        std::vector<ArtToolSpec> out = specs;
        for (const DesignerToolSpec& d : designerToolSpecs()) {
            out.push_back(ArtToolSpec{"designer", d.name, "", d.title, d.description, A::Run, d.readOnly, d.launchesApp});
        }
        return out;
    }();
    return all;
}

const ArtToolSpec* findArtTool(std::string_view name) {
    for (const ArtToolSpec& s : artToolSpecs()) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

bool isArtTool(std::string_view name) { return findArtTool(name) != nullptr; }

std::vector<Tool> artToolDefinitions() {
    std::vector<Tool> out;
    for (const ArtToolSpec& s : artToolSpecs()) {
        if (s.app == "designer") {
            continue; // below, with the Designer lane's schemas
        }
        Tool t;
        t.definition.name = s.name;
        t.definition.title = s.title;
        t.definition.description = s.description;
        t.definition.inputSchema = inputSchemaFor(s.args);
        t.definition.annotations = s.args == ArtToolSpec::Args::Run          ? runAnnotations()
                                   : s.args == ArtToolSpec::Args::HoudiniRun ? houdiniRunAnnotations()
                                   : s.launchesApp                           ? blendReadAnnotations()
                                                                             : docsAnnotations();
        t.execute = [name = s.name](const json&, ToolContext&) {
            return ToolResult::failure(ToolErrorCode::Unavailable,
                                       fmt::format("'{}' runs only on AV Gen Studio's art lane, for its art agent", name));
        };
        out.push_back(std::move(t));
    }
    for (Tool& t : designerToolDefinitions()) {
        out.push_back(std::move(t));
    }
    return out;
}

// ---- finding ----------------------------------------------------------------------------------------------------------

fs::path locateBlender(std::string_view configured, std::string_view pathEnv) {
    if (!configured.empty()) {
        fs::path p{std::string(configured)};
        std::error_code ec;
        if (p.extension() == ".app" && fs::is_directory(p, ec)) {
            p = p / "Contents" / "MacOS" / "Blender";
        }
        return executable(p) ? p : fs::path{};
    }
    const fs::path app = "/Applications/Blender.app/Contents/MacOS/Blender";
    if (executable(app)) {
        return app;
    }
    return onPath("blender", pathEnv);
}

fs::path locateBlenderMcp(std::string_view configured, std::string_view pathEnv, const fs::path& home) {
    if (!configured.empty()) {
        const fs::path p{std::string(configured)};
        return executable(p) ? p : fs::path{};
    }
    if (fs::path found = onPath("blender-mcp", pathEnv); !found.empty()) {
        return found;
    }
    if (!home.empty()) {
        const fs::path local = home / ".local" / "bin" / "blender-mcp";
        if (executable(local)) {
            return local;
        }
    }
    return {};
}

fs::path blenderBundle(const fs::path& blender) {
    for (fs::path p = blender.parent_path(); !p.empty() && p != p.root_path(); p = p.parent_path()) {
        if (p.extension() == ".app") {
            return p;
        }
    }
    return blender.parent_path();
}

BlenderMcpInstall inspectBlenderMcp(const fs::path& launcher) {
    BlenderMcpInstall out;
    out.launcher = launcher;
    if (!executable(launcher)) {
        out.problem = fmt::format("'{}' is not an executable file", launcher.string());
        return out;
    }
    const std::string stem = launcher.filename().string();
    if (stem == "uv" || stem == "uvx") {
        out.problem = "point AV Gen at the installed blender-mcp executable, not at uv or uvx, which may download packages";
        return out;
    }
    const fs::path real = resolvedPath(launcher);
    out.executables.push_back(real);
    out.readRoots.push_back(real.parent_path());
    // The first line: a script names its interpreter. A native executable has none to add.
    std::string first;
    {
        std::ifstream in(real, std::ios::binary);
        std::getline(in, first);
    }
    if (first.rfind("#!", 0) == 0) {
        std::istringstream words(first.substr(2));
        std::string interpreter;
        words >> interpreter;
        if (interpreter == "/usr/bin/env") {
            out.problem = "blender-mcp's launcher finds its Python through `env`; point AV Gen at a launcher inside a "
                          "virtual environment (its first line names the interpreter)";
            return out;
        }
        if (interpreter.empty() || interpreter.front() != '/') {
            out.problem = "blender-mcp's launcher does not name an absolute interpreter";
            return out;
        }
        const fs::path named = interpreter;
        out.executables.push_back(named.parent_path()); // the venv's bin: the interpreter's links live there
        out.interpreter = resolvedPath(named);
        // The interpreter's installation: <prefix>/bin/python3.x.
        const fs::path prefix = out.interpreter.parent_path().parent_path();
        out.readRoots.push_back(prefix);
        out.executables.push_back(prefix);
        // The virtual environment, and for an editable install the source checkout around it.
        const fs::path venv = named.parent_path().parent_path();
        std::error_code ec;
        if (fs::exists(venv / "pyvenv.cfg", ec)) {
            out.readRoots.push_back(venv);
            if (fs::exists(venv.parent_path() / "pyproject.toml", ec)) {
                out.readRoots.push_back(venv.parent_path());
            }
            std::ifstream cfg(venv / "pyvenv.cfg");
            std::string line;
            while (std::getline(cfg, line)) {
                if (line.rfind("home", 0) == 0) {
                    const std::size_t eq = line.find('=');
                    if (eq != std::string::npos) {
                        std::string value = line.substr(eq + 1);
                        value.erase(0, value.find_first_not_of(" \t"));
                        while (!value.empty() && (value.back() == ' ' || value.back() == '\r')) {
                            value.pop_back();
                        }
                        if (!value.empty() && value.front() == '/') {
                            const fs::path base = resolvedPath(fs::path(value)).parent_path();
                            out.readRoots.push_back(base);
                            out.executables.push_back(base);
                        }
                    }
                }
            }
        }
    }
    return out;
}

// ---- the diff ---------------------------------------------------------------------------------------------------------

json ProducedFile::toJson() const { return json{{"path", path}, {"bytes", bytes}, {"sha256", sha256}}; }

ArtFolderState scanArtFolder(const fs::path& project) {
    ArtFolderState out;
    const fs::path art = project / "art";
    std::error_code ec;
    if (!fs::is_directory(art, ec)) {
        return out;
    }
    for (fs::recursive_directory_iterator it(art, fs::directory_options::skip_permission_denied, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            break;
        }
        std::error_code sec;
        const fs::file_status s = it->symlink_status(sec);
        if (sec || !fs::is_regular_file(s)) {
            continue;
        }
        struct stat st{};
        if (::lstat(it->path().c_str(), &st) != 0) {
            continue;
        }
        ArtFileStamp stamp;
        stamp.bytes = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
        stamp.modified = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1'000'000'000 + st.st_mtimespec.tv_nsec;
#else
        stamp.modified = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec;
#endif
        out[it->path().lexically_relative(project).generic_string()] = stamp;
    }
    return out;
}

std::vector<ProducedFile> producedFiles(const fs::path& project, const ArtFolderState& before, const ArtFolderState& after,
                                        std::vector<std::string>* removed) {
    std::vector<ProducedFile> out;
    for (const auto& [path, stamp] : after) {
        const auto was = before.find(path);
        if (was != before.end() && was->second == stamp) {
            continue;
        }
        ProducedFile f;
        f.path = path;
        f.bytes = stamp.bytes;
        if (stamp.bytes <= kHashCap) {
            if (auto h = sha256File(project / path)) {
                f.sha256 = *h;
            }
        }
        out.push_back(std::move(f));
    }
    if (removed != nullptr) {
        for (const auto& [path, stamp] : before) {
            if (!after.contains(path)) {
                removed->push_back(path);
            }
        }
    }
    return out;
}

bool plainAssetName(const std::string& name) {
    static const std::regex ok("^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$");
    return std::regex_match(name, ok);
}

std::string assetFromProduced(const std::vector<ProducedFile>& produced) {
    for (const ProducedFile& f : produced) {
        const fs::path p(f.path);
        if (p.parent_path() == fs::path("art/out") && p.extension() == ".glb" && plainAssetName(p.stem().string())) {
            return p.stem().string();
        }
    }
    for (const ProducedFile& f : produced) {
        const fs::path p(f.path);
        auto it = p.begin();
        if (it != p.end() && *it == "art" && ++it != p.end() && *it == "work" && ++it != p.end() &&
            std::next(it) != p.end() && plainAssetName(it->string())) {
            return it->string();
        }
    }
    return {};
}

// ---- the prelude ------------------------------------------------------------------------------------------------------

std::string artPrelude(const fs::path& artFolder) {
    // The paths were checked by the sandbox profile (no quote, backslash or control character), so a plain literal holds.
    return fmt::format(R"PY(# ---- AV Gen Studio's art lane prelude (CPU only, small; ADR-2419) ----
import os as _avgen_os
import bpy as _avgen_bpy
AVGEN_ART = "{}"
AVGEN_OUT = _avgen_os.path.join(AVGEN_ART, "out")
AVGEN_PREVIEW = _avgen_os.path.join(AVGEN_ART, "preview")
_avgen_os.makedirs(AVGEN_OUT, exist_ok=True)
_avgen_os.makedirs(AVGEN_PREVIEW, exist_ok=True)
_avgen_os.chdir(AVGEN_ART)
@_avgen_bpy.app.handlers.persistent
def _avgen_cpu_small(*_args):
    try:
        _avgen_bpy.context.preferences.addons["cycles"].preferences.compute_device_type = "NONE"
    except Exception:
        pass
    for _s in _avgen_bpy.data.scenes:
        _s.render.engine = "CYCLES"
        try:
            _s.cycles.device = "CPU"
            _s.cycles.samples = min(_s.cycles.samples, 32)
        except Exception:
            pass
        _long = max(_s.render.resolution_x, _s.render.resolution_y) * _s.render.resolution_percentage / 100.0
        if _long > 512:
            _s.render.resolution_percentage = max(1, int(_s.render.resolution_percentage * 512 / _long))
_avgen_bpy.app.handlers.load_post.append(_avgen_cpu_small)
_avgen_cpu_small()
# ---- the art agent's script ----
)PY",
                       artFolder.string());
}

// ---- the lane ---------------------------------------------------------------------------------------------------------

json ArtLaneStatus::toJson() const {
    json list = json::array();
    for (const AppStatus& a : apps.apps) {
        list.push_back(a.toJson());
    }
    return json{{"available", available}, {"reason", reason}, {"blender", blender.string()}, {"blenderMcp", blenderMcp.string()},
                {"apps", std::move(list)}};
}

ArtLane::~ArtLane() { stop(); }

void ArtLane::configure(ArtLaneConfig config) {
    DesignerConfig designer = config.designer;
    if (designer.home.empty()) {
        designer.home = config.home;
    }
    if (designer.tempParent.empty()) {
        designer.tempParent = config.tempParent;
    }
    designer_.configure(std::move(designer));
    const std::lock_guard lock(mutex_);
    if (config == config_) {
        return;
    }
    houdini_.configure(config.houdini);
    stopLocked();
    config_ = std::move(config);
    startProblem_.clear();
    missing_.clear();
}

ArtLaneConfig ArtLane::config() const {
    const std::lock_guard lock(mutex_);
    return config_;
}

void ArtLane::setProject(fs::path folder) {
    const std::lock_guard lock(mutex_);
    if (folder == project_) {
        return;
    }
    project_ = std::move(folder);
    if (client_ && !busy_.load()) {
        client_->stop();
        client_.reset();
    }
}

AppStatus ArtLane::blenderStatusLocked() const {
    AppStatus s;
    s.app = "blender";
    s.title = "Blender";
    s.installed = !config_.blender.empty() && executable(config_.blender);
    if (!artSandboxSupported()) {
        s.reason = "the art agent needs the macOS sandbox (sandbox-exec), which this machine does not have";
    } else if (config_.blender.empty()) {
        s.reason = "Blender was not found: install it from blender.org, or set its path in Settings > Claude > Agents";
    } else if (!executable(config_.blender)) {
        s.reason = fmt::format("Blender at '{}' is not an executable file", config_.blender.string());
    } else if (config_.blenderMcp.empty()) {
        s.reason = "blender-mcp was not found: install Blender's MCP server, or set its path in Settings > Claude > Agents";
    } else if (const BlenderMcpInstall install = inspectBlenderMcp(config_.blenderMcp); !install.problem.empty()) {
        s.reason = install.problem;
    } else if (config_.home.empty() || config_.tempParent.empty()) {
        s.reason = "the art lane has no home or temporary folder to sandbox";
    } else if (std::find(missing_.begin(), missing_.end(), "execute_blender_code_for_cli") != missing_.end()) {
        s.reason = "this blender-mcp does not offer execute_blender_code_for_cli: it is too old or too new for AV Gen";
    }
    s.available = s.reason.empty();
    // Blender runs on the CPU by the prelude's rule; it needs no window and no licence service.
    return s;
}

ArtLaneStatus ArtLane::status() const {
    ArtLaneStatus s;
    {
        const std::lock_guard lock(mutex_);
        s.blender = config_.blender;
        s.blenderMcp = config_.blenderMcp;
        s.apps.apps.push_back(blenderStatusLocked());
    }
    s.apps.apps.push_back(houdini_.status());
    s.apps.apps.push_back(designer_.status().appStatus());
    s.reason = s.apps.apps.front().reason;
    s.available = s.apps.any();
    return s;
}

bool ArtLane::offers(std::string_view tool) const {
    const ArtToolSpec* spec = findArtTool(tool);
    if (spec == nullptr || !status().apps.available(spec->app)) {
        return false;
    }
    if (spec->app != "blender") {
        return true;
    }
    const std::lock_guard lock(mutex_);
    return std::find(missing_.begin(), missing_.end(), spec->mcpName) == missing_.end();
}

bool ArtLane::busy() const { return busy_.load(); }

pid_t ArtLane::serverPid() const {
    const std::lock_guard lock(mutex_);
    return client_ ? client_->pid() : -1;
}

fs::path ArtLane::scratch() const {
    const std::lock_guard lock(mutex_);
    return scratch_;
}

bool ArtLane::cancelRunning() {
    (void)houdini_.cancelRunning();
    const bool designer = designer_.cancelRunning();
    const std::lock_guard lock(handleMutex_);
    if (emptyBlendPid_ > 0) {
        (void)::killpg(emptyBlendPid_, SIGKILL);
    }
    if (runningClient_) {
        runningClient_->kill();
    }
    return busy_.load() || designer;
}

void ArtLane::stop() {
    houdini_.stop();
    designer_.stop();
    const std::lock_guard lock(mutex_);
    stopLocked();
}

void ArtLane::stopLocked() {
    if (client_) {
        client_->stop();
        client_.reset();
    }
    clientProject_.clear();
    if (!scratch_.empty()) {
        std::error_code ec;
        fs::remove_all(scratch_, ec);
        scratch_.clear();
        profile_.clear();
    }
}

Result<void> ArtLane::ensureScratch() {
    if (!scratch_.empty()) {
        std::error_code ec;
        if (fs::is_directory(scratch_, ec)) {
            return {};
        }
    }
    std::error_code ec;
    const fs::path dir = config_.tempParent / fmt::format("avgen-art-{}-{}", ::getpid(), gScratchCounter.fetch_add(1));
    fs::remove_all(dir, ec);
    if (::mkdir(dir.c_str(), 0700) != 0) {
        return fail("cannot make the art lane's scratch folder '{}': {}", dir.string(), std::strerror(errno));
    }
    scratch_ = resolvedPath(dir);
    for (const char* sub : {"home", "tmp", "blender-user/config", "blender-user/scripts", "blender-user/datafiles",
                            "blender-user/extensions"}) {
        fs::create_directories(scratch_ / sub, ec);
    }
    return {};
}

namespace {

// The server's whole environment: nothing of Studio's own is passed on.
std::vector<std::string> laneEnvironment(const fs::path& scratch, const fs::path& blender) {
    const fs::path user = scratch / "blender-user";
    return {
        "HOME=" + (scratch / "home").string(),
        "TMPDIR=" + (scratch / "tmp").string() + "/",
        "PATH=/usr/bin:/bin",
        "LANG=en_US.UTF-8",
        "BLENDER_PATH=" + blender.string(),
        "BLENDER_USER_RESOURCES=" + user.string(),
        "BLENDER_USER_CONFIG=" + (user / "config").string(),
        "BLENDER_USER_SCRIPTS=" + (user / "scripts").string(),
        "BLENDER_USER_DATAFILES=" + (user / "datafiles").string(),
        "BLENDER_USER_EXTENSIONS=" + (user / "extensions").string(),
        "PYTHONDONTWRITEBYTECODE=1",
        "PYTHONNOUSERSITE=1",
        // Belt and braces with the sandbox's network deny: blender-mcp's "is the person's Blender open?" probe goes to
        // a port nothing listens on, never to the add-on's 9876.
        "BLENDER_MCP_HOST=127.0.0.1",
        "BLENDER_MCP_PORT=1",
    };
}

} // namespace

Result<void> ArtLane::ensureEmptyBlend(const std::function<bool()>& cancelled) {
    const fs::path empty = scratch_ / "empty.blend";
    std::error_code ec;
    if (fs::is_regular_file(empty, ec)) {
        return {};
    }
    const std::string expr = fmt::format("import bpy; bpy.ops.wm.read_factory_settings(use_empty=True); "
                                         "bpy.ops.wm.save_as_mainfile(filepath=\"{}\")",
                                         empty.string());
    const std::vector<std::string> argv =
        sandboxedArgv(profile_, {config_.blender.string(), "--background", "--factory-startup", "--python-expr", expr});
    // The caller holds the lane's mutex; it is let go while Blender runs, so a cancel can reach the process
    // (`emptyBlendPid_` is set and cleared under it).
    const std::vector<std::string> env = laneEnvironment(scratch_, config_.blender);
    const fs::path cwd = scratch_;
    mutex_.unlock();
    auto ran = runAndWait(argv, env, cwd, std::chrono::seconds{60}, cancelled, emptyBlendPid_, handleMutex_);
    mutex_.lock();
    if (!ran) {
        return fail("could not prepare an empty Blender file: {}", ran.error().message);
    }
    if (!fs::is_regular_file(empty, ec)) {
        return fail("could not prepare an empty Blender file (Blender exited {})", *ran);
    }
    return {};
}

Result<std::shared_ptr<McpStdioClient>> ArtLane::ensureServer(const std::function<bool()>& cancelled) {
    // Under mutex_.
    if (client_ && client_->running() && clientProject_ == project_) {
        return client_;
    }
    if (client_) {
        client_->stop();
        client_.reset();
    }
    if (auto s = ensureScratch(); !s) {
        return std::unexpected(s.error());
    }
    const BlenderMcpInstall install = inspectBlenderMcp(config_.blenderMcp);
    if (!install.problem.empty()) {
        return fail("{}", install.problem);
    }
    ArtSandbox box;
    box.home = config_.home;
    box.project = project_;
    box.art = project_ / "art";
    box.scratch = scratch_;
    box.readRoots = install.readRoots;
    box.readRoots.push_back(blenderBundle(resolvedPath(config_.blender)));
    box.executables = install.executables;
    box.executables.push_back(blenderBundle(resolvedPath(config_.blender)));
    auto profile = artSandboxProfile(box);
    if (!profile) {
        return std::unexpected(profile.error());
    }
    profile_ = scratch_ / "sandbox.sb";
    if (auto w = writePrivate(profile_, *profile); !w) {
        return std::unexpected(w.error());
    }
    if (auto e = ensureEmptyBlend(cancelled); !e) {
        return std::unexpected(e.error());
    }
    McpLaunch launch;
    launch.argv = sandboxedArgv(profile_, {install.launcher.string()});
    launch.env = laneEnvironment(scratch_, config_.blender);
    launch.cwd = project_ / "art";
    auto client = std::make_shared<McpStdioClient>();
    {
        const std::lock_guard handle(handleMutex_);
        runningClient_ = client; // a cancel reaches it from the moment it is spawned
    }
    if (auto started = client->start(launch, config_.startTimeout); !started) {
        // Not remembered as the lane's state: the next call tries again (a cut-off start fails here too).
        startProblem_ = "blender-mcp did not start: " + started.error().message;
        log::warn("ai: art lane: {}", startProblem_);
        return std::unexpected(Error{startProblem_});
    }
    auto tools = client->listTools(config_.startTimeout);
    if (!tools) {
        client->stop();
        startProblem_ = "blender-mcp did not list its tools: " + tools.error().message;
        return std::unexpected(Error{startProblem_});
    }
    // R8: the lab project's names are mapped in one table; a tool it no longer offers is off, with a reason.
    missing_.clear();
    for (const ArtToolSpec& spec : artToolSpecs()) {
        const bool listed = std::any_of(tools->begin(), tools->end(),
                                        [&](const json& t) { return t.value("name", std::string{}) == spec.mcpName; });
        if (!listed) {
            missing_.push_back(spec.mcpName);
        }
    }
    startProblem_.clear();
    client_ = client;
    clientProject_ = project_;
    log::info("ai: art lane: blender-mcp {} started (pid {}) for {}", client->serverInfo().value("version", "?"), client->pid(),
              project_.string());
    return client;
}

Result<fs::path> ArtLane::blendFileArgument(const json& arguments) {
    // Under mutex_.
    if (!arguments.contains("blendFile")) {
        return scratch_ / "empty.blend";
    }
    const fs::path given{arguments.at("blendFile").get<std::string>()};
    const fs::path project = resolvedPath(project_);
    const fs::path full = resolvedPath(given.is_absolute() ? given : project / given);
    if (!inside(full, project)) {
        return fail("the blend file '{}' is not inside the project folder", given.string());
    }
    if (full.extension() != ".blend") {
        return fail("'{}' is not a .blend file", given.string());
    }
    std::error_code ec;
    if (!fs::is_regular_file(full, ec)) {
        return fail("there is no file '{}' in the project", given.string());
    }
    return full;
}

void ArtLane::endSessions() { houdini_.endSession(); }

api::CallResult ArtLane::call(const std::string& tool, const json& arguments, const std::function<bool()>& cancelled,
                              const std::string& owner) {
    const ArtToolSpec* spec = findArtTool(tool);
    if (spec == nullptr) {
        return api::CallResult::refused(ToolError{ToolErrorCode::NotFound, fmt::format("'{}' is not an art tool", tool), "", nullptr});
    }
    if (spec->app == "houdini" || spec->app == "designer") {
        fs::path project;
        {
            const std::lock_guard lock(mutex_);
            project = project_;
        }
        busy_.store(true);
        struct Done {
            std::atomic<bool>& busy;
            ~Done() { busy.store(false); }
        } done{busy_};
        return spec->app == "designer" ? designer_.call(tool, arguments, project, cancelled)
                                       : houdini_.call(tool, arguments, project, cancelled, owner);
    }
    if (const ArtLaneStatus s = status(); !s.apps.available("blender")) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable, "Blender is not available: " + s.reason,
                                                  "make the asset with another application, or tell the orchestrator Blender is not available", nullptr});
    }
    if (spec->args == ArtToolSpec::Args::Run && arguments.contains("asset") &&
        (!arguments.at("asset").is_string() || !plainAssetName(arguments.at("asset").get<std::string>()))) {
        return api::CallResult::refused(ToolError{ToolErrorCode::InvalidArguments,
                                                  fmt::format("'{}' is not a plain asset name", arguments.at("asset").dump()),
                                                  "letters, digits, - and _ only", nullptr});
    }
    std::unique_lock lock(mutex_);
    if (project_.empty()) {
        return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio",
                                                  "the person must open or create a project first", nullptr});
    }
    if (std::find(missing_.begin(), missing_.end(), spec->mcpName) != missing_.end()) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                  fmt::format("this blender-mcp does not offer '{}'", spec->mcpName), "",
                                                  nullptr});
    }
    busy_.store(true);
    struct Done {
        std::atomic<bool>& busy;
        ~Done() { busy.store(false); }
    } done{busy_};
    const fs::path project = project_;
    std::error_code ec;
    for (const char* sub : {"art", "art/out", "art/preview"}) {
        fs::create_directories(project / sub, ec);
    }
    auto client = ensureServer(cancelled);
    if (!client) {
        {
            const std::lock_guard handle(handleMutex_);
            runningClient_.reset();
        }
        const bool cut = cancelled && cancelled();
        return api::CallResult::refused(ToolError{cut ? ToolErrorCode::Cancelled : ToolErrorCode::Unavailable,
                                                  cut ? "the Blender run was cut off before it started"
                                                      : "Blender could not be started: " + client.error().message,
                                                  "", nullptr});
    }
    json mcpArgs;
    fs::path sourceBlend; // where the epilogue saves the scene (blender.run only)
    if (spec->args == ArtToolSpec::Args::Run || spec->args == ArtToolSpec::Args::BlendFile) {
        auto blend = blendFileArgument(arguments);
        if (!blend) {
            return api::CallResult::refused(
                ToolError{ToolErrorCode::InvalidArguments, blend.error().message, "name a .blend file under the project", nullptr});
        }
        mcpArgs = mcpArguments(*spec, arguments, *blend, artPrelude(resolvedPath(project / "art")));
        if (spec->args == ArtToolSpec::Args::Run) {
            sourceBlend = scratch_ / "source.blend";
            std::error_code rm;
            fs::remove(sourceBlend, rm);
            fs::remove(scratch_ / "source.blend1", rm);
            mcpArgs["code"] = mcpArgs["code"].get<std::string>() + "\n" + resultEpilogue() + sourceEpilogue(sourceBlend);
        }
    } else {
        mcpArgs = mcpArguments(*spec, arguments, {}, {});
    }
    const std::chrono::milliseconds timeout = config_.callTimeout;
    std::shared_ptr<McpStdioClient> running = *client;
    {
        const std::lock_guard handle(handleMutex_);
        runningClient_ = running;
    }
    lock.unlock();

    const ArtFolderState before = scanArtFolder(project);
    const auto began = std::chrono::steady_clock::now();
    const McpCallOutcome outcome = running->call(spec->mcpName, mcpArgs, cancelled, timeout);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    std::vector<std::string> removed;
    std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    // ADR-3091 (amended): a run that made an asset leaves its source in art/src/blender/.
    std::string source;
    if (outcome.status == McpCallOutcome::Status::Ok && !sourceBlend.empty()) {
        std::error_code sec;
        const std::string asset =
            arguments.contains("asset") ? arguments.at("asset").get<std::string>() : assetFromProduced(produced);
        if (!asset.empty() && fs::is_regular_file(sourceBlend, sec)) {
            const fs::path dir = project / "art" / "src" / "blender";
            fs::create_directories(dir, sec);
            fs::copy_file(sourceBlend, dir / (asset + ".blend"), fs::copy_options::overwrite_existing, sec);
            if (!sec) {
                source = "art/src/blender/" + asset + ".blend";
                removed.clear();
                produced = producedFiles(project, before, scanArtFolder(project), &removed);
            } else {
                log::warn("ai: art lane: could not keep the source of '{}': {}", asset, sec.message());
            }
        }
        fs::remove(sourceBlend, sec);
    }
    json producedJson = json::array();
    for (const ProducedFile& f : produced) {
        producedJson.push_back(f.toJson());
    }

    lock.lock();
    {
        const std::lock_guard handle(handleMutex_);
        runningClient_.reset();
    }
    if (outcome.status != McpCallOutcome::Status::Ok && outcome.status != McpCallOutcome::Status::ToolError) {
        // The server is gone or no longer to be trusted with the next call: the next one starts afresh.
        if (client_ == running) {
            client_->stop(std::chrono::milliseconds{200});
            client_.reset();
        }
    }
    lock.unlock();

    json details{{"produced", producedJson}, {"removed", removed}, {"seconds", seconds}};
    switch (outcome.status) {
    case McpCallOutcome::Status::Ok: {
        api::CallResult r;
        r.result = json{{"output", outputOf(outcome.result)}, {"produced", producedJson}, {"removed", removed},
                        {"seconds", seconds}};
        if (spec->args == ArtToolSpec::Args::Run) {
            r.result["source"] = source.empty() ? json(nullptr) : json(source);
        }
        std::string files;
        for (const ProducedFile& f : produced) {
            files += (files.empty() ? "" : ", ") + f.path;
        }
        r.summary = spec->launchesApp
                        ? fmt::format("Blender ran for {:.1f} s{}", seconds, files.empty() ? "" : "; produced " + files)
                        : fmt::format("'{}' answered", tool);
        return r;
    }
    case McpCallOutcome::Status::ToolError: {
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal, "Blender: " + errorText(outcome.result),
                                                  "fix the script and run it again", std::move(details)});
    }
    case McpCallOutcome::Status::Cancelled:
        return api::CallResult::refused(ToolError{ToolErrorCode::Cancelled,
                                                  fmt::format("'{}' was cut off: AV Gen stopped the Blender run", tool),
                                                  "do not retry it now", std::move(details)});
    case McpCallOutcome::Status::TimedOut:
        return api::CallResult::refused(ToolError{ToolErrorCode::Busy,
                                                  fmt::format("'{}' ran past {} s and was stopped", tool,
                                                              std::chrono::duration_cast<std::chrono::seconds>(timeout).count()),
                                                  "split the work into shorter runs", std::move(details)});
    case McpCallOutcome::Status::ServerEnded:
    case McpCallOutcome::Status::ProtocolError:
        break;
    }
    return api::CallResult::refused(ToolError{ToolErrorCode::Internal, "blender-mcp failed: " + outcome.message, "",
                                              std::move(details)});
}

} // namespace avgen::ai
