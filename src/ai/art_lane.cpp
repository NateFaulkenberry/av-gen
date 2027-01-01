#include "ai/art_lane.hpp"
#include "ai/art_morph.hpp"
#include "ai/art_pieces.hpp"
#include "ai/art_tiles.hpp"
#include "ai/art_tree_wind.hpp"

#include "ai/art_sandbox.hpp"
#include "api/gltf_sidecars.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <regex>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cxxabi.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::atomic<int> gScratchCounter{0};

constexpr std::string_view kLiveWhyBlender = "a Blender run takes the machine's CPU, which stalls the live frame";
constexpr std::string_view kLiveWhyHoudini = "a Houdini run takes the machine's CPU, which stalls the live frame";
constexpr std::uintmax_t kHashCap = 512ull << 20;
constexpr std::size_t kOutputCap = 32u << 10;
constexpr std::size_t kResultCap = 4u << 20; // a run's result file, read at most this far
constexpr std::size_t kLogCap = 64u << 10;   // Blender's output: the last this many bytes are kept
constexpr const char* kRunDescription =
    "Run a Python script in a fresh headless Blender (no window ever opens) inside AV Gen's sandbox. The script runs with "
    "`bpy`, `bmesh` and `mathutils` already imported (with Vector, Matrix, Euler, Quaternion); assign a JSON-serialisable value (dict, list, string, number) to `result` to return data. It can write ONLY under the project's art/ "
    "folder: put exported models in AVGEN_OUT (art/out/, GLB, Y-up, one node per part), working files in AVGEN_WORK (art/work/), throwaway files (bakes, test renders, trial maps) in AVGEN_SCRATCH (removed when the run ends; "
    "so is any new art/work folder named trial*, scratch*, tmp* or temp*), and small preview PNGs in "
    "AVGEN_PREVIEW (art/preview/): each one is a card the person can open and note in Create, so call "
    "avgen_preview(name, target=None, turntable=False) whenever you want them to see the scene, one object or (turntable) "
    "eight views of it. Every run starts from an empty scene (or the .blend you name under the project) and "
    "Studio prepends a prelude that sets Cycles on the CPU and a small render size: keep it that way, never switch to "
    "the GPU or EEVEE for your own renders. When the run makes an asset, Studio saves the scene afterwards as its editable source, "
    "art/src/blender/<asset>.blend (textures packed): name the asset with `asset`, else the GLB the run exported names "
    "it. Never write sources into art/out. Open that .blend with `blendFile` to revise the asset. For a model with an "
    "armature, the prelude defines helpers that keep its skeleton, weights and every clip: avgen_import_model (GLB, "
    "glTF or FBX), avgen_attach_to_bone, avgen_export_rigged (a copy, art/out/<asset>_<variant>.glb); new clips with "
    "avgen_new_clip, avgen_key_rotation, avgen_finish_clip and a preview strip with avgen_preview_clip; motion from a "
    ".bvh with avgen_import_bvh and avgen_retarget. Call avgen_help() to list every helper with its signature and what it does; inspect.getsource shows its code. Each run has 10 minutes; ask for up to 30 with `timeoutSeconds`. Split "
    "very long work (rigging, baking, many objects, simulations) over several runs, each continuing from the .blend the "
    "last one saved (`blendFile`). An error names your script's line. No network. The "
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

// Appended after the agent's script on every blender.run. The wrapper (runnerScript) returns `result` as a dict, so a
// plain string, number or list would be an error or lost. Anything JSON can hold that is not a dict is wrapped under a
// key Studio unwraps (unwrapValue); a value JSON cannot hold stops the run with a plain refusal.
std::string resultEpilogue() {
    return R"PY(
# ---- AV Gen: let `result` be any JSON value ----
if "result" in globals():
    import json as _avgen_json
    def _avgen_bad(_v, _path):
        try:
            _avgen_json.dumps(_v)
            return None
        except (TypeError, ValueError):
            pass
        if isinstance(_v, dict):
            for _k, _x in _v.items():
                if not isinstance(_k, (str, int, float, bool)) and _k is not None:
                    return _path + " has a key of type " + type(_k).__name__
                _p = _avgen_bad(_x, _path + "[" + repr(_k) + "]")
                if _p:
                    return _p
        elif isinstance(_v, (list, tuple)):
            for _i, _x in enumerate(_v):
                _p = _avgen_bad(_x, _path + "[" + str(_i) + "]")
                if _p:
                    return _p
        return _path + " is a " + type(_v).__name__
    _avgen_why = _avgen_bad(result, "result")
    if _avgen_why:
        raise TypeError("`result` must be JSON-serialisable (dict, list, str, number, bool or None): " + _avgen_why +
                        "; turn it into one of those (a name, a number, a list) before returning it")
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
                                                        "the GLB the run exported into art/out.")},
                               {"timeoutSeconds", schema::integer("Optional: stop the run after this many seconds "
                                                                  "(default 600, at most 1800)",
                                                                  10, 1800)}},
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

// The agent's script, run so that an error names the script's line and the error's type: the wrapper reports only the
// exception's text, which leaves the agent guessing which line failed. A JSON string is a valid Python literal.
std::string scriptWithLineErrors(const std::string& code) {
    return "_avgen_script = " + json(code).dump() + R"PY(
import traceback as _avgen_tb
try:
    exec(compile(_avgen_script, "<your script>", "exec"), globals())
except Exception as _avgen_e:
    _avgen_where = ""
    _avgen_lines = _avgen_script.splitlines()
    for _avgen_f in reversed(_avgen_tb.extract_tb(_avgen_e.__traceback__)):
        if _avgen_f.filename == "<your script>":
            _avgen_text = _avgen_lines[_avgen_f.lineno - 1].strip() if 0 < _avgen_f.lineno <= len(_avgen_lines) else ""
            _avgen_where = "line {}: {}\n".format(_avgen_f.lineno, _avgen_text)
            break
    raise RuntimeError(_avgen_where + type(_avgen_e).__name__ + ": " + str(_avgen_e)) from None
)PY";
}

// ADR-3155: the wrapper Blender runs for one blender.run, Studio's and fixed (the bridge's `--python-expr` wrapper, as a
// file): an empty scene unless a file was opened, then the job (prelude, script, epilogues) run in a fresh namespace
// holding `result = {}`, and `result` (a dict) or the error's text written as JSON through a temporary name and a rename.
std::string runnerScript(const fs::path& job, const fs::path& result, bool emptyScene) {
    return fmt::format(R"PY(# ---- AV Gen Studio: one blender.run ----
import json as _avgen_json
import os as _avgen_os
_AVGEN_JOB = {}
_AVGEN_RESULT = {}
def _avgen_finish(_doc):
    try:
        _text = _avgen_json.dumps(_doc, default=repr, allow_nan=False)
    except ValueError:
        _text = _avgen_json.dumps({{"ok": False, "error": "`result` holds a NaN or an infinity, which JSON cannot hold: "
                                                         "turn it into a number or None"}})
    with open(_AVGEN_RESULT + ".tmp", "w", encoding="utf-8") as _f:
        _f.write(_text)
    _avgen_os.replace(_AVGEN_RESULT + ".tmp", _AVGEN_RESULT)
try:
{}    with open(_AVGEN_JOB, encoding="utf-8") as _f:
        _avgen_code = _f.read()
    _ns = {{"result": {{}}}}
    # A real filename with its source in linecache, so inspect.getsource and tracebacks can show the prelude's lines.
    import linecache as _avgen_linecache
    _avgen_linecache.cache[_AVGEN_JOB] = (len(_avgen_code), None, _avgen_code.splitlines(True), _AVGEN_JOB)
    exec(compile(_avgen_code, _AVGEN_JOB, "exec"), _ns)
    _result = _ns["result"]
    if not isinstance(_result, dict):
        raise TypeError("The `result` variable must be a dict, not " + type(_result).__name__)
    _doc = {{"ok": True, "result": _result}}
except Exception as _ex:
    _doc = {{"ok": False, "error": str(_ex)}}
_avgen_finish(_doc)
)PY",
                       json(job.string()).dump(), json(result.string()).dump(),
                       emptyScene ? "    import bpy\n    bpy.ops.wm.read_factory_settings(use_empty=True)\n" : "");
}

// Blender-mcp's arguments for an AV Gen call (the blend file already resolved).
json mcpArguments(const ArtToolSpec& spec, const json& args, const fs::path& blend) {
    switch (spec.args) {
    case ArtToolSpec::Args::Run:
        break; // Studio runs Blender itself (runBlender)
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

// A run's `result` as data: a value the epilogue wrapped is unwrapped.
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

// What blender-mcp answered, as data: its structured content when it gave one, else its text (capped).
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

struct RunEnd {
    enum class How : std::uint8_t { Exited, Cancelled, TimedOut, NotStarted };
    How how = How::NotStarted;
    int exitCode = -1;
    int signal = 0; // the signal that ended it; 0 when it exited
    std::string message;
    std::string log; // the last kLogCap bytes of its stdout and stderr
};

// One sandboxed process in a group of its own, waited for: blender.run's Blender (ADR-3155). Its stdout and stderr go to a
// pipe Studio drains, keeping the last kLogCap bytes in memory (nothing on disk). `running` is set while it runs (under
// `handle`), so a cancel from another thread reaches the group; when it ends, the group is killed again (anything left), and
// whatever left the group is found by the run's mark and killed too.
RunEnd runGroup(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                std::chrono::milliseconds timeout, const std::function<bool()>& cancelled, pid_t& running,
                const std::string& mark, std::string& runningMark, bool& cancelRequested, std::mutex& handle) {
    RunEnd end;
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        end.message = fmt::format("cannot make a pipe: {}", std::strerror(errno));
        return end;
    }
    (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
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
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        end.message = fmt::format("cannot start '{}': {}", a[0], std::strerror(rc));
        return end;
    }
    (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    {
        const std::lock_guard lock(handle);
        running = pid;
        runningMark = mark;
        cancelRequested = false;
    }
    const auto drain = [&] {
        char buf[16384];
        for (;;) {
            const ssize_t n = ::read(fds[0], buf, sizeof buf);
            if (n > 0) {
                end.log.append(buf, static_cast<std::size_t>(n));
                if (end.log.size() > 2 * kLogCap) {
                    end.log.erase(0, end.log.size() - kLogCap);
                }
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return; // EOF or nothing more for now
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    RunEnd::How killedFor = RunEnd::How::Exited;
    for (;;) {
        pollfd p{fds[0], POLLIN, 0};
        (void)::poll(&p, 1, 20);
        drain();
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            break;
        }
        if (killedFor == RunEnd::How::Exited) {
            if (cancelled && cancelled()) {
                killedFor = RunEnd::How::Cancelled;
            } else if (std::chrono::steady_clock::now() > deadline) {
                killedFor = RunEnd::How::TimedOut;
            }
            if (killedFor != RunEnd::How::Exited) {
                (void)::killpg(pid, SIGKILL);
            }
        }
    }
    bool external = false;
    {
        const std::lock_guard lock(handle);
        (void)::killpg(pid, SIGKILL); // anything it left behind in its group
        running = -1;
        runningMark.clear();
        external = cancelRequested;
        cancelRequested = false;
    }
    if (!stopRunProcesses(RunProcesses{.mark = mark})) {
        log::warn("ai: art lane: a process the run started could not be stopped");
    }
    drain();
    ::close(fds[0]);
    if (end.log.size() > kLogCap) {
        end.log.erase(0, end.log.size() - kLogCap);
    }
    // Killed from another thread (Stop, a show) while it ran: a cancel, not a crash.
    if (killedFor == RunEnd::How::Exited && WIFSIGNALED(status) && (external || (cancelled && cancelled()))) {
        killedFor = RunEnd::How::Cancelled;
    }
    end.how = killedFor;
    end.signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    end.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return end;
}

// ---- a crash of Blender itself ---------------------------------------------------------------------------------------

constexpr std::size_t kCrashCap = 256 * 1024;

std::string signalName(int signal) {
    switch (signal) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGABRT: return "SIGABRT";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGTRAP: return "SIGTRAP";
    case SIGKILL: return "SIGKILL";
    case SIGTERM: return "SIGTERM";
    default: return fmt::format("signal {}", signal);
    }
}

// Removes the crash reports a run left in its temporary folder, so that only this run's is ever read.
void clearCrashReports(const fs::path& tmp) {
    if (!isRealFolder(tmp)) {
        return;
    }
    std::error_code ec;
    std::vector<fs::path> old;
    for (fs::directory_iterator it(tmp, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().ends_with(".crash.txt")) {
            old.push_back(it->path());
        }
    }
    for (const fs::path& f : old) {
        fs::remove(f, ec);
    }
}

// Blender names its report after the open .blend (`blender.crash.txt` without one). Read as any file a run chose.
std::string readCrashReport(const fs::path& tmp) {
    auto folder = openRunFolder(tmp);
    if (!folder) {
        return {};
    }
    std::error_code ec;
    for (fs::directory_iterator it(tmp, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.ends_with(".crash.txt")) {
            bool over = false;
            if (auto text = readRunFile(*folder, name, kCrashCap, over)) {
                return *text;
            }
        }
    }
    return {};
}

// `ccl::svm_node_attr_surface` from a backtrace line's mangled symbol, without its arguments.
std::string frameFunction(const std::string& line) {
    std::istringstream words(line);
    std::string number, module, address, symbol;
    if (!(words >> number >> module >> address >> symbol)) {
        return line.substr(0, 200);
    }
    int status = 0;
    char* demangled = abi::__cxa_demangle(symbol.c_str(), nullptr, nullptr, &status);
    std::string name = status == 0 && demangled != nullptr ? std::string(demangled) : symbol;
    std::free(demangled);
    std::string plain;
    int depth = 0;
    for (const char c : name) {
        depth += c == '<' ? 1 : 0;
        if (depth == 0) {
            plain += c;
        }
        depth -= c == '>' && depth > 0 ? 1 : 0;
    }
    for (std::size_t at = plain.find('('); at != std::string::npos; at = plain.find('(', at + 1)) {
        if (plain.compare(at, 10, "(anonymous") != 0) {
            plain.resize(at);
            break;
        }
    }
    if (const std::size_t space = plain.rfind(' '); space != std::string::npos && plain.find("(anonymous") == std::string::npos) {
        plain.erase(0, space + 1); // a template's return type
    }
    return plain.substr(0, 160);
}

// The parts of Blender's crash report that say what it was doing: the operations it listed, where it died, and the
// script lines Python was in.
std::string crashSummary(const std::string& report) {
    std::vector<std::string> operations;
    std::vector<std::string> frames;
    std::vector<std::string> python;
    int section = 0; // 0: before the backtrace; 1: the backtrace; 2: Python's
    std::istringstream lines(report);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.starts_with("# backtrace")) {
            section = 1;
        } else if (line.starts_with("# Python backtrace")) {
            section = 2;
        } else if (line.empty() || line.front() == '#') {
            continue;
        } else if (section == 0) {
            operations.push_back(line.substr(0, 200));
        } else if (section == 1) {
            frames.push_back(line);
        } else {
            python.push_back(line.substr(0, 200));
        }
    }
    // The frames up to the signal handler's trampoline are the crash handler's own.
    std::size_t first = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (frames[i].find("_sigtramp") != std::string::npos) {
            first = i + 1;
        }
    }
    std::string out;
    const std::size_t from = operations.size() > 5 ? operations.size() - 5 : 0;
    for (std::size_t i = from; i < operations.size(); ++i) {
        out += (i == from ? "\nLast operations:\n  " : "\n  ") + operations[i];
    }
    for (std::size_t i = first; i < frames.size() && i < first + 4; ++i) {
        out += (i == first ? "\nCrashed in: " : ", called from ") + frameFunction(frames[i]);
    }
    const std::size_t pyFrom = python.size() > 6 ? python.size() - 6 : 0;
    for (std::size_t i = pyFrom; i < python.size(); ++i) {
        out += (i == pyFrom ? "\nPython was at:\n" : "\n") + python[i];
    }
    return out;
}

// A new file Studio writes for a run in its control folder: never over an existing file or through a link.
Result<void> writeNew(const fs::path& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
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

// Studio's own file in its control folder (no run can write there), replaced whole; never through a link.
Result<void> writePrivate(const fs::path& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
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

} // namespace

// ---- the tools -------------------------------------------------------------------------------------------------------

const std::vector<ArtToolSpec>& artToolSpecs() {
    using A = ArtToolSpec::Args;
    static const std::vector<ArtToolSpec> specs{
        {"blender", "blender.run", "", "Run a script in headless Blender", kRunDescription, A::Run, false, true},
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
        // Substance 3D Painter's (ADR-3130), likewise the Painter lane's own.
        for (const PainterToolSpec& d : painterToolSpecs()) {
            out.push_back(ArtToolSpec{"painter", d.name, "", d.title, d.description, A::Run, d.readOnly, d.launchesApp});
        }
        // Substance 3D Sampler's (ADR-3131).
        for (const SamplerToolSpec& d : samplerToolSpecs()) {
            out.push_back(ArtToolSpec{"sampler", d.name, "", d.title, d.description, A::Run, d.readOnly, d.launchesApp});
        }
        // The character tools (ADR-3283): Blender's, by Studio's own scripts.
        for (const CharacterToolSpec& d : characterToolSpecs()) {
            out.push_back(ArtToolSpec{"blender", d.name, "", d.title, d.description, A::Run, d.readOnly, d.launchesApp});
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
        if (s.app == "designer" || s.app == "painter" || s.app == "sampler" || isCharacterTool(s.name)) {
            continue; // below, with their lanes' schemas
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
    for (Tool& t : painterToolDefinitions()) {
        out.push_back(std::move(t));
    }
    for (Tool& t : samplerToolDefinitions()) {
        out.push_back(std::move(t));
    }
    for (Tool& t : characterToolDefinitions()) {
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
    out.names.push_back(launcher);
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
        out.names.push_back(named);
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
        stamp.changed = static_cast<std::int64_t>(st.st_ctimespec.tv_sec) * 1'000'000'000 + st.st_ctimespec.tv_nsec;
#else
        stamp.modified = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec;
        stamp.changed = static_cast<std::int64_t>(st.st_ctim.tv_sec) * 1'000'000'000 + st.st_ctim.tv_nsec;
#endif
        out[it->path().lexically_relative(project).generic_string()] = stamp;
    }
    return out;
}

namespace {
bool isScratchName(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::size_t i = 0;
    while (i < name.size() && (name[i] == '_' || name[i] == '.' || name[i] == '-')) {
        ++i;
    }
    for (const char* prefix : {"trial", "scratch", "tmp", "temp"}) {
        if (name.compare(i, std::string_view(prefix).size(), prefix) == 0) {
            return true;
        }
    }
    return false;
}

void listScratchDirs(const fs::path& project, std::vector<fs::path>& out, bool& ok) {
    const fs::path work = project / "art" / "work";
    std::error_code ec;
    ok = fs::is_directory(work, ec);
    if (!ok) {
        return;
    }
    for (fs::directory_iterator a(work, ec), end; !ec && a != end; a.increment(ec)) {
        std::error_code sec;
        if (!fs::is_directory(a->symlink_status(sec))) { // a link is not followed
            continue;
        }
        out.push_back(a->path());
        for (fs::directory_iterator b(a->path(), sec), bend; !sec && b != bend; b.increment(sec)) {
            std::error_code tec;
            if (fs::is_directory(b->symlink_status(tec))) {
                out.push_back(b->path());
            }
        }
    }
}
} // namespace

ArtScratchState scanArtScratch(const fs::path& project) {
    ArtScratchState out;
    std::vector<fs::path> dirs;
    bool ok = false;
    listScratchDirs(project, dirs, ok);
    for (const fs::path& d : dirs) {
        out.insert(d.lexically_relative(project).generic_string());
    }
    return out;
}

std::vector<std::string> pruneRunScratch(const fs::path& project, const ArtScratchState& before) {
    std::vector<std::string> removed;
    std::vector<fs::path> dirs;
    bool ok = false;
    listScratchDirs(project, dirs, ok);
    for (const fs::path& d : dirs) {
        const std::string rel = d.lexically_relative(project).generic_string();
        const fs::path inWork = d.lexically_relative(project / "art" / "work");
        const bool underRunScratch = inWork.begin() != inWork.end() && inWork.begin()->string() == "_scratch";
        if (before.contains(rel)) {
            continue;
        }
        if (!underRunScratch && !isScratchName(d.filename().string())) {
            continue;
        }
        std::error_code ec;
        if (!fs::exists(d, ec)) {
            continue; // inside a folder already removed
        }
        fs::remove_all(d, ec);
        if (!ec) {
            removed.push_back(rel);
        }
    }
    return removed;
}

std::vector<ProducedFile> producedFiles(const fs::path& project, const ArtFolderState& before, const ArtFolderState& after,
                                        std::vector<std::string>* removed) {
    std::vector<ProducedFile> out;
    for (const auto& [path, stamp] : after) {
        const auto was = before.find(path);
        std::string ext = fs::path(path).extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if ((ext == ".gltf" || ext == ".glb") && (was == before.end() || was->second != stamp || was->second.changed != stamp.changed) &&
            api::modelLeavesFolder(project / path, project)) {
            std::error_code ec;
            fs::remove(project / path, ec);
            if (removed != nullptr) {
                removed->push_back(path + " (it named files outside the project)");
            }
            continue;
        }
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

// BEGIN rig helpers (the rigged-models skill describes them)
namespace {
constexpr const char* kRigCore = R"AVPY(# ---- AV Gen: rigged models: import with every clip, edit a copy, export every clip ----
import json as _avgen_json
import math as _avgen_math
import re as _avgen_re
import struct as _avgen_struct
from mathutils import Matrix as _AvgenMatrix, Quaternion as _AvgenQuat, Vector as _AvgenVec, Euler as _AvgenEuler
AVGEN_PROJECT = _avgen_os.path.dirname(AVGEN_ART)
_avgen_rig_sources = []  # files avgen_import_model read in this run: an export never writes over one


def _avgen_abs(path):
    p = path if _avgen_os.path.isabs(path) else _avgen_os.path.join(AVGEN_PROJECT, path)
    return _avgen_os.path.realpath(p)


def _avgen_rel(path):
    return _avgen_os.path.relpath(_avgen_os.path.realpath(path), _avgen_os.path.realpath(AVGEN_PROJECT))


def avgen_glb_summary(path):
    """What a GLB (or .gltf) holds, read from its JSON only: {skins, joints (per skin), clips (animation names in
    order), meshes, nodes}. Use it to compare a supplied model with the copy you export."""
    p = _avgen_abs(path)
    with open(p, "rb") as f:
        data = f.read()
    if data[:4] == b"glTF":
        _magic, _version, _length = _avgen_struct.unpack_from("<4sII", data, 0)
        clen, ctype = _avgen_struct.unpack_from("<II", data, 12)
        if ctype != 0x4E4F534A:
            raise ValueError("%s: the first GLB chunk is not JSON" % path)
        doc = _avgen_json.loads(data[20:20 + clen].decode("utf-8"))
    else:
        doc = _avgen_json.loads(data.decode("utf-8"))
    skins = doc.get("skins", [])
    return {"skins": len(skins), "joints": [len(s.get("joints", [])) for s in skins],
            "clips": [a.get("name", "") for a in doc.get("animations", [])],
            "meshes": len(doc.get("meshes", [])), "nodes": len(doc.get("nodes", []))}


def _avgen_fcurves(action):
    """Every F-curve of an action (layered actions and legacy ones alike)."""
    out = []
    if getattr(action, "is_action_layered", False):
        for layer in action.layers:
            for strip in layer.strips:
                for bag in getattr(strip, "channelbags", []):
                    out.extend(bag.fcurves)
    elif hasattr(action, "fcurves"):
        out.extend(action.fcurves)
    return out


def _avgen_action_bones(action):
    names = set()
    for fc in _avgen_fcurves(action):
        m = _avgen_re.match(r'pose\.bones\["(.+?)"\]', fc.data_path)
        if m:
            names.add(m.group(1))
    return names


def _avgen_armature(armature=None):
    if armature is None:
        arms = [o for o in _avgen_bpy.context.scene.objects if o.type == "ARMATURE"]
        if len(arms) != 1:
            raise ValueError("name the armature: the scene has %d (%s)" % (len(arms), ", ".join(o.name for o in arms)))
        return arms[0]
    o = _avgen_bpy.data.objects.get(armature) if isinstance(armature, str) else armature
    if o is None or o.type != "ARMATURE":
        raise ValueError("%r is not an armature in the scene" % (armature,))
    return o


def _avgen_set_action(arm, action):
    ad = arm.animation_data_create()
    ad.action = action
    if action is not None and hasattr(ad, "action_slot") and ad.action_slot is None and len(action.slots):
        ad.action_slot = action.slots[0]


def _avgen_stash(arm, action):
    """Keep an action as a muted NLA track named after it, so it stays with the armature and is exported."""
    ad = arm.animation_data_create()
    for t in ad.nla_tracks:
        if any(s.action == action for s in t.strips):
            return
    track = ad.nla_tracks.new()
    track.name = action.name
    start = int(action.frame_range[0])
    strip = track.strips.new(action.name, start, action)
    if hasattr(strip, "action_slot") and strip.action_slot is None and len(action.slots):
        strip.action_slot = action.slots[0]
    track.mute = True


def _avgen_skinned_meshes(arm):
    return [o for o in _avgen_bpy.context.scene.objects if o.type == "MESH" and (
        o.parent == arm or any(m.type == "ARMATURE" and m.object == arm for m in o.modifiers))]


def avgen_bone_names(armature=None):
    """The armature's bones, parents first: [{name, parent, head, tail}] in scene coordinates (metres, Z up)."""
    arm = _avgen_armature(armature)
    out = []
    for b in _avgen_bones_parent_first(arm):
        out.append({"name": b.name, "parent": b.parent.name if b.parent else None,
                    "head": [round(v, 4) for v in arm.matrix_world @ b.head_local],
                    "tail": [round(v, 4) for v in arm.matrix_world @ b.tail_local]})
    return out


def _avgen_bones_parent_first(arm):
    out = []
    stack = [b for b in arm.data.bones if b.parent is None]
    while stack:
        b = stack.pop(0)
        out.append(b)
        stack.extend(b.children)
    return out


def avgen_import_model(path):
    """Import a supplied rigged model (.glb, .gltf or .fbx; a path relative to the project, e.g.
    "references/assets/horse.glb") with its skeleton, skin weights and EVERY animation clip. Each clip becomes an action
    named exactly as the file names it, kept as a muted NLA track on the armature. Returns {armature, meshes, clips,
    bones, source, file} where `file` is what the file itself holds (avgen_glb_summary) for a GLB."""
    p = _avgen_abs(path)
    ext = _avgen_os.path.splitext(p)[1].lower()
    before_objs = set(_avgen_bpy.data.objects)
    before_actions = set(_avgen_bpy.data.actions)
    file_info = None
    if ext in (".glb", ".gltf"):
        file_info = avgen_glb_summary(p)
        _avgen_bpy.ops.import_scene.gltf(filepath=p, bone_heuristic="BLENDER", guess_original_bind_pose=True,
                                         disable_bone_shape=True)
    elif ext == ".fbx":
        _avgen_bpy.ops.import_scene.fbx(filepath=p, use_anim=True, ignore_leaf_bones=False,
                                        automatic_bone_orientation=False)
    else:
        raise ValueError("avgen_import_model takes .glb, .gltf or .fbx (a .bvh goes through avgen_import_bvh)")
    _avgen_rig_sources.append(p)
    objs = [o for o in _avgen_bpy.data.objects if o not in before_objs]
    arms = [o for o in objs if o.type == "ARMATURE"]
    new_actions = [a for a in _avgen_bpy.data.actions if a not in before_actions]
    arm = arms[0] if arms else None
    if arm is not None:
        # The glTF importer names an action "<clip>_<armature>" when a clip also moves other nodes; restore the file's
        # names so a clip keeps the name the engine and the scene know it by.
        wanted = list(file_info["clips"]) if file_info else []
        for a in new_actions:
            a.use_fake_user = True
            if ext == ".fbx" and "|" in a.name and _avgen_bpy.data.actions.get(a.name.split("|")[-1]) is None:
                a.name = a.name.split("|")[-1]  # FBX names a take "<armature>|<take>"
            if wanted and a.name not in wanted:
                for w in wanted:
                    if a.name.startswith(w + "_") or a.name.startswith(w + "."):
                        if _avgen_bpy.data.actions.get(w) is None:
                            a.name = w
                        break
            if _avgen_action_bones(a):
                _avgen_stash(arm, a)
        if arm.animation_data is not None:
            arm.animation_data.action = None
        for pb in arm.pose.bones:
            pb.matrix_basis = _AvgenMatrix.Identity(4)
    clips = sorted(a.name for a in new_actions if _avgen_action_bones(a))
    return {"armature": arm.name if arm else None,
            "meshes": [o.name for o in objs if o.type == "MESH"],
            "clips": clips, "bones": len(arm.data.bones) if arm else 0,
            "source": _avgen_rel(p), "file": file_info}


def avgen_attach_to_bone(obj, bone, armature=None):
    """Make a new part (a horn, antlers, a lantern) move with one bone: parented to the armature and skinned 100% to
    `bone`, so it joins the model's one skin and follows every clip. Model it in place first (scene coordinates)."""
    arm = _avgen_armature(armature)
    o = _avgen_bpy.data.objects.get(obj) if isinstance(obj, str) else obj
    if o is None or o.type != "MESH":
        raise ValueError("%r is not a mesh object" % (obj,))
    if bone not in arm.data.bones:
        raise ValueError("no bone %r in %s (avgen_bone_names lists them)" % (bone, arm.name))
    world = o.matrix_world.copy()
    o.parent = arm
    o.parent_type = "OBJECT"
    o.matrix_world = world
    for g in list(o.vertex_groups):
        o.vertex_groups.remove(g)
    g = o.vertex_groups.new(name=bone)
    g.add(list(range(len(o.data.vertices))), 1.0, "REPLACE")
    mod = next((m for m in o.modifiers if m.type == "ARMATURE"), None) or o.modifiers.new("Armature", "ARMATURE")
    mod.object = arm
    return {"object": o.name, "bone": bone, "vertices": len(o.data.vertices)}


def _avgen_child_of(o, arm):
    p = o.parent
    while p is not None:
        if p == arm:
            return True
        p = p.parent
    return False


def avgen_export_rigged(asset, variant=None, armature=None):
    """Export the rigged model, its skin and EVERY clip (the supplied ones and yours) as art/out/<asset>.glb, or
    art/out/<asset>_<variant>.glb. Never over a file avgen_import_model read. Checks the written file: raises when a clip
    went missing or the model has more than one skin. Returns {path, clips, joints, skins, added}."""
    if not _avgen_re.fullmatch(r"[A-Za-z0-9_-]+", asset) or (variant and not _avgen_re.fullmatch(r"[A-Za-z0-9_-]+", variant)):
        raise ValueError("asset and variant are plain names: letters, digits, - and _")
    arm = _avgen_armature(armature)
    name = asset + ("_" + variant if variant else "")
    path = _avgen_os.path.join(AVGEN_OUT, name + ".glb")
    for src in _avgen_rig_sources:
        stem = _avgen_os.path.splitext(_avgen_os.path.basename(src))[0]
        if _avgen_os.path.realpath(path) == src or (not variant and asset == stem):
            raise ValueError("%s would replace the model you imported: export the copy under a variant name, "
                             "avgen_export_rigged(%r, \"<variant>\")" % (_avgen_rel(path), asset))
    clips = []
    for a in _avgen_bpy.data.actions:
        if _avgen_action_bones(a) & set(b.name for b in arm.data.bones):
            a.use_fake_user = True
            _avgen_stash(arm, a)
            clips.append(a.name)
    ad = arm.animation_data_create()
    ad.action = None
    for pb in arm.pose.bones:
        pb.matrix_basis = _AvgenMatrix.Identity(4)
    keep = [arm] + [o for o in _avgen_bpy.context.scene.objects if o.type != "ARMATURE" and (
        _avgen_child_of(o, arm) or any(m.type == "ARMATURE" and m.object == arm for m in getattr(o, "modifiers", [])))]
    for o in _avgen_bpy.context.view_layer.objects:
        o.select_set(o in keep)
    _avgen_bpy.ops.export_scene.gltf(
        filepath=path, export_format="GLB", use_selection=True, export_yup=True, export_apply=False,
        export_skins=True, export_animations=True, export_animation_mode="ACTIONS", export_anim_single_armature=False,
        export_force_sampling=True, export_reset_pose_bones=True, export_rest_position_armature=True,
        export_def_bones=False, export_morph=False, export_cameras=False, export_lights=False)
    got = avgen_glb_summary(path)
    missing = sorted(set(clips) - set(got["clips"]))
    if missing:
        raise RuntimeError("the export lost clips %s: keep every clip on the armature as an NLA track" %
                           missing)
    if got["skins"] != 1:
        raise RuntimeError("the export has %d skins; the engine takes one: skin every part to the one armature "
                           "(avgen_attach_to_bone)" % got["skins"])
    source_clips = set()
    for s in _avgen_rig_sources:
        if s.lower().endswith((".glb", ".gltf")):
            source_clips |= set(avgen_glb_summary(s)["clips"])
    lost = sorted(source_clips - set(got["clips"]))
    if lost:
        raise RuntimeError("the supplied clips %s are not in the export" % lost)
    return {"path": _avgen_rel(path), "clips": got["clips"], "joints": got["joints"], "skins": got["skins"],
            "added": sorted(set(got["clips"]) - source_clips)}
)AVPY";
constexpr const char* kRigClips = R"AVPY(# ---- AV Gen: authoring clips on an armature ----
def avgen_new_clip(name, seconds=2.0, armature=None, fps=None):
    """Start a new clip (an action) on the armature: every bone keyed at rest on the first frame, the scene's frame
    range set to it. Key poses with avgen_key_rotation / avgen_key_location, then avgen_finish_clip."""
    arm = _avgen_armature(armature)
    scene = _avgen_bpy.context.scene
    if fps:
        scene.render.fps = int(fps)
        scene.render.fps_base = 1.0
    fps = scene.render.fps / scene.render.fps_base
    if _avgen_bpy.data.actions.get(name) is not None:
        raise ValueError("a clip named %r already exists: choose another name" % name)
    action = _avgen_bpy.data.actions.new(name)
    action.use_fake_user = True
    end = 1 + max(1, int(round(seconds * fps)))
    _avgen_set_action(arm, action)
    for pb in arm.pose.bones:
        pb.matrix_basis = _AvgenMatrix.Identity(4)
        pb.rotation_mode = "QUATERNION"
        pb.keyframe_insert("rotation_quaternion", frame=1, group=pb.name)
        pb.keyframe_insert("location", frame=1, group=pb.name)
    _avgen_set_action(arm, action)
    action.use_frame_range = True
    action.frame_start = 1
    action.frame_end = end
    scene.frame_start = 1
    scene.frame_end = end
    return action


def _avgen_pb(arm, bone):
    pb = arm.pose.bones.get(bone)
    if pb is None:
        raise ValueError("no bone %r in %s (avgen_bone_names lists them)" % (bone, arm.name))
    return pb


def avgen_key_rotation(bone, frame, degrees, armature=None):
    """Key `bone` turned by `degrees` (x, y, z) about the SCENE's axes (Z up; a model imported from glTF faces -Y, so
    a nod is about X, a head turn about Z, a tilt about Y), from its rest pose and relative to its parent."""
    arm = _avgen_armature(armature)
    pb = _avgen_pb(arm, bone)
    x, y, z = (float(d) for d in degrees)
    turn_world = _AvgenEuler((_avgen_math.radians(x), _avgen_math.radians(y), _avgen_math.radians(z)), "XYZ").to_quaternion()
    arm_q = arm.matrix_world.to_quaternion()
    rest_q = pb.bone.matrix_local.to_quaternion()
    turn_arm = arm_q.inverted() @ turn_world @ arm_q
    pb.rotation_mode = "QUATERNION"
    pb.rotation_quaternion = rest_q.inverted() @ turn_arm @ rest_q
    pb.keyframe_insert("rotation_quaternion", frame=frame, group=pb.name)


def avgen_key_location(bone, frame, offset, armature=None):
    """Key `bone` moved by `offset` (x, y, z metres along the scene's axes, Z up) from its rest position: a body bob,
    the hips lowering to sit."""
    arm = _avgen_armature(armature)
    pb = _avgen_pb(arm, bone)
    off_arm = arm.matrix_world.inverted().to_3x3() @ _AvgenVec(offset)
    pb.location = pb.bone.matrix_local.to_3x3().inverted() @ off_arm
    pb.keyframe_insert("location", frame=frame, group=pb.name)


def avgen_finish_clip(action=None, loop=True, armature=None):
    """Close a clip: for a loop the last frame repeats the first; the clip is kept as a muted NLA track on the
    armature (so it is exported with every other clip) and the pose goes back to rest. Returns {clip, frames, seconds}."""
    arm = _avgen_armature(armature)
    ad = arm.animation_data
    action = action if action is not None else (ad.action if ad else None)
    if isinstance(action, str):
        action = _avgen_bpy.data.actions[action]
    if action is None:
        raise ValueError("no clip to finish")
    start, end = int(action.frame_start), int(action.frame_end)
    if loop:
        for fc in _avgen_fcurves(action):
            if len(fc.keyframe_points):
                first = min(fc.keyframe_points, key=lambda k: k.co[0])
                fc.keyframe_points.insert(end, first.co[1])
                fc.update()
    _avgen_stash(arm, action)
    ad = arm.animation_data
    ad.action = None
    for pb in arm.pose.bones:
        pb.matrix_basis = _AvgenMatrix.Identity(4)
    scene = _avgen_bpy.context.scene
    fps = scene.render.fps / scene.render.fps_base
    return {"clip": action.name, "frames": end - start + 1, "seconds": round((end - start) / fps, 3)}


def avgen_clip_idle(name="Idle", bone="Spine", seconds=3.0, degrees=2.0, bob=0.01, root=None, armature=None):
    """A breathing idle: `bone` (the chest or spine) rises and settles `degrees` about X, the root bone bobs `bob`
    metres, looping. Returns avgen_finish_clip's answer."""
    arm = _avgen_armature(armature)
    act = avgen_new_clip(name, seconds, arm)
    end = int(act.frame_end)
    mid = 1 + (end - 1) // 2
    avgen_key_rotation(bone, 1, (0, 0, 0), arm)
    avgen_key_rotation(bone, mid, (-degrees, 0, 0), arm)
    if root:
        avgen_key_location(root, 1, (0, 0, 0), arm)
        avgen_key_location(root, mid, (0, 0, bob), arm)
    return avgen_finish_clip(act, True, arm)


def avgen_clip_look_around(name="LookAround", bone="Head", seconds=4.0, degrees=40.0, armature=None):
    """A look around: `bone` turns left, holds, turns right, holds, comes back (about the scene's Z), looping."""
    arm = _avgen_armature(armature)
    act = avgen_new_clip(name, seconds, arm)
    end = int(act.frame_end)
    f = lambda t: 1 + int(round((end - 1) * t))
    for t, z in ((0.0, 0), (0.2, degrees), (0.4, degrees), (0.6, -degrees), (0.8, -degrees)):
        avgen_key_rotation(bone, f(t), (0, 0, z), arm)
    return avgen_finish_clip(act, True, arm)


def avgen_preview_clip(clip, armature=None, frames=4, size=384, name=None):
    """Render `frames` evenly spaced frames of a clip side by side into one PNG strip, art/preview/<name>.png (default
    <armature>_<clip>), on the CPU at `size` pixels a frame, framed on the model from the front-right. Look at it before
    you export. Returns the strip's path relative to the project."""
    arm = _avgen_armature(armature)
    action = _avgen_bpy.data.actions.get(clip) if isinstance(clip, str) else clip
    if action is None:
        raise ValueError("no clip %r" % (clip,))
    scene = _avgen_bpy.context.scene
    frames = max(1, min(int(frames), 8))
    size = max(64, min(int(size), 384))
    ad = arm.animation_data_create()
    old_action = ad.action
    mutes = [(t, t.mute) for t in ad.nla_tracks]
    for t, _m in mutes:
        t.mute = True
    _avgen_set_action(arm, action)
    meshes = _avgen_skinned_meshes(arm)
    pts = []
    for o in meshes or [arm]:
        pts.extend(o.matrix_world @ _AvgenVec(c) for c in o.bound_box)
    lo = _AvgenVec((min(p.x for p in pts), min(p.y for p in pts), min(p.z for p in pts)))
    hi = _AvgenVec((max(p.x for p in pts), max(p.y for p in pts), max(p.z for p in pts)))
    centre, extent = (lo + hi) / 2, max((hi - lo).length, 0.01)
    cam_data = _avgen_bpy.data.cameras.new("_avgen_preview_cam")
    cam_data.type = "ORTHO"
    cam_data.ortho_scale = extent * 1.15
    cam = _avgen_bpy.data.objects.new("_avgen_preview_cam", cam_data)
    scene.collection.objects.link(cam)
    direction = _AvgenVec((1.0, -1.6, 0.6)).normalized()
    cam.location = centre + direction * extent * 3
    cam.rotation_euler = (-direction).to_track_quat("-Z", "Y").to_euler()
    sun_data = _avgen_bpy.data.lights.new("_avgen_preview_sun", "SUN")
    sun_data.energy = 3.0
    sun = _avgen_bpy.data.objects.new("_avgen_preview_sun", sun_data)
    sun.rotation_euler = (0.8, 0.2, 0.6)
    scene.collection.objects.link(sun)
    world_made = scene.world is None
    if world_made:
        scene.world = _avgen_bpy.data.worlds.new("_avgen_preview_world")
        scene.world.color = (0.35, 0.37, 0.4)
    old = (scene.camera, scene.render.resolution_x, scene.render.resolution_y, scene.render.resolution_percentage,
           scene.render.filepath, scene.frame_current)
    scene.camera = cam
    scene.render.resolution_x = size
    scene.render.resolution_y = size
    scene.render.resolution_percentage = 100
    try:
        scene.cycles.samples = min(scene.cycles.samples, 8)
    except Exception:
        pass
    start, end = int(action.frame_start), int(action.frame_end)
    shots = []
    tmp = _avgen_os.path.join(AVGEN_PREVIEW, ".avgen_strip")
    _avgen_os.makedirs(tmp, exist_ok=True)
    try:
        for i in range(frames):
            f = start + int(round((end - start) * i / max(1, frames)))
            scene.frame_set(f)
            scene.render.filepath = _avgen_os.path.join(tmp, "f%d.png" % i)
            _avgen_bpy.ops.render.render(write_still=True)
            shots.append(scene.render.filepath)
        imgs = [_avgen_bpy.data.images.load(s) for s in shots]
        w, h = imgs[0].size
        strip = _avgen_bpy.data.images.new("_avgen_strip", w * len(imgs), h, alpha=True)
        px = [0.0] * (w * len(imgs) * h * 4)
        for k, im in enumerate(imgs):
            src = list(im.pixels)
            for row in range(h):
                a = row * w * 4
                b = (row * w * len(imgs) + k * w) * 4
                px[b:b + w * 4] = src[a:a + w * 4]
        strip.pixels = px
        out_name = name or ("%s_%s" % (arm.name, action.name))
        out_name = _avgen_re.sub(r"[^A-Za-z0-9_-]", "_", out_name)
        out = _avgen_os.path.join(AVGEN_PREVIEW, out_name + ".png")
        strip.filepath_raw = out
        strip.file_format = "PNG"
        strip.save()
        for im in imgs:
            _avgen_bpy.data.images.remove(im)
        _avgen_bpy.data.images.remove(strip)
    finally:
        for s in shots:
            try:
                _avgen_os.remove(s)
            except OSError:
                pass
        try:
            _avgen_os.rmdir(tmp)
        except OSError:
            pass
        (scene.camera, scene.render.resolution_x, scene.render.resolution_y, scene.render.resolution_percentage,
         scene.render.filepath, _f) = old
        _avgen_bpy.data.objects.remove(cam)
        _avgen_bpy.data.cameras.remove(cam_data)
        _avgen_bpy.data.objects.remove(sun)
        _avgen_bpy.data.lights.remove(sun_data)
        if world_made:
            w = scene.world
            scene.world = None
            _avgen_bpy.data.worlds.remove(w)
        ad.action = old_action
        for t, m in mutes:
            t.mute = m
        scene.frame_set(_f)
        for pb in arm.pose.bones:
            pb.matrix_basis = _AvgenMatrix.Identity(4)
    return _avgen_rel(out)

)AVPY";
constexpr const char* kRigRetarget = R"AVPY(# ---- AV Gen: retargeting motion (a .bvh, another rig's clip) onto a model ----
def avgen_import_bvh(path, scale=1.0):
    """Import a motion-capture .bvh (a path relative to the project) as its own armature with one action. Returns
    {armature, clip, frames, bones}. Retarget it onto the model with avgen_retarget."""
    p = _avgen_abs(path)
    if not p.lower().endswith(".bvh"):
        raise ValueError("avgen_import_bvh takes a .bvh file")
    before = set(_avgen_bpy.data.objects)
    _avgen_bpy.ops.import_anim.bvh(filepath=p, global_scale=float(scale), rotate_mode="NATIVE", axis_forward="-Z",
                                   axis_up="Y", update_scene_fps=False, update_scene_duration=False)
    arm = next(o for o in _avgen_bpy.data.objects if o not in before and o.type == "ARMATURE")
    act = arm.animation_data.action if arm.animation_data else None
    fr = act.frame_range if act else (1, 1)
    return {"armature": arm.name, "clip": act.name if act else None, "frames": [int(fr[0]), int(fr[1])],
            "bones": [b.name for b in _avgen_bones_parent_first(arm)]}


_AVGEN_BONE_SYNONYMS = [
    ("hips", "pelvis", "hip", "root"), ("spine", "spine1", "spine01", "torso", "abdomen"), ("chest", "spine2", "spine02", "upperchest"),
    ("neck", "neck1", "neck01"), ("head",), ("leftupleg", "lthigh", "thighl", "upperlegl", "leftthigh", "leftupperleg"),
    ("leftleg", "lcalf", "calfl", "shinl", "lowerlegl", "leftshin", "leftlowerleg"), ("leftfoot", "lfoot", "footl"),
    ("rightupleg", "rthigh", "thighr", "upperlegr", "rightthigh", "rightupperleg"),
    ("rightleg", "rcalf", "calfr", "shinr", "lowerlegr", "rightshin", "rightlowerleg"), ("rightfoot", "rfoot", "footr"),
    ("leftarm", "lupperarm", "upperarml", "leftupperarm", "lshldr"), ("leftforearm", "lforearm", "forearml", "lowerarml", "leftlowerarm"),
    ("lefthand", "lhand", "handl"), ("rightarm", "rupperarm", "upperarmr", "rightupperarm", "rshldr"),
    ("rightforearm", "rforearm", "forearmr", "lowerarmr", "rightlowerarm"), ("righthand", "rhand", "handr"),
    ("leftshoulder", "lclavicle", "claviclel", "shoulderl"), ("rightshoulder", "rclavicle", "clavicler", "shoulderr"),
]


def _avgen_norm_bone(n):
    n = n.split(":")[-1].lower()
    for p in ("mixamorig", "bip01", "bip001", "def-", "def_", "j_", "b_"):
        if n.startswith(p):
            n = n[len(p):]
    n = n.replace(".l", "l").replace(".r", "r").replace("_l", "l").replace("_r", "r") if n.endswith((".l", ".r", "_l", "_r")) else n
    return _avgen_re.sub(r"[^a-z0-9]", "", n)


def avgen_guess_bone_map(source, target):
    """A first guess at {target bone: source bone} by name (same name, then common synonyms: Hips/pelvis,
    LeftUpLeg/thigh_l, ...). Check it against avgen_bone_names of both and pass your own map to avgen_retarget."""
    src, tgt = _avgen_armature(source), _avgen_armature(target)
    src_by = {}
    for b in src.data.bones:
        src_by.setdefault(_avgen_norm_bone(b.name), b.name)
    out = {}
    for b in tgt.data.bones:
        n = _avgen_norm_bone(b.name)
        if n in src_by:
            out[b.name] = src_by[n]
            continue
        for group in _AVGEN_BONE_SYNONYMS:
            if n in group:
                hit = next((src_by[g] for g in group if g in src_by), None)
                if hit:
                    out[b.name] = hit
                break
    return out


def avgen_retarget(source, target, name, bone_map=None, frames=None, root_motion=True, offsets=None, loop=False):
    """Retarget the source armature's animation (a BVH, or another model's clip as its active action) onto the target
    armature as a new clip `name`, baked to keys on every frame. bone_map is {target bone: source bone} (default:
    avgen_guess_bone_map). Each mapped target bone copies its source bone's turn from rest, in the scene's axes, so it
    works across different bone names and bone rolls when both rest poses are alike (a T-pose to a T-pose); give
    `offsets` {target bone: (x, y, z) degrees, scene axes} to correct a rest that differs (an A-pose arm). The top mapped
    bone (the hips) also copies the source's travel, scaled by hip height, when root_motion is true. Unmapped target bones
    follow their parents. The clip is kept with the model's other clips. Returns {clip, frames, mapped, unmappedTarget}."""
    src, tgt = _avgen_armature(source), _avgen_armature(target)
    bmap = dict(bone_map) if bone_map else avgen_guess_bone_map(src, tgt)
    for t, s in bmap.items():
        if t not in tgt.data.bones:
            raise ValueError("bone_map: the target has no bone %r" % t)
        if s not in src.data.bones:
            raise ValueError("bone_map: the source has no bone %r" % s)
    if not bmap:
        raise ValueError("no bones map between %s and %s: pass bone_map" % (src.name, tgt.name))
    scene = _avgen_bpy.context.scene
    src_act = src.animation_data.action if src.animation_data else None
    if frames is None:
        fr = src_act.frame_range if src_act else (scene.frame_start, scene.frame_end)
        frames = (int(fr[0]), int(fr[1]))
    f0, f1 = int(frames[0]), int(frames[1])
    sw, tw = src.matrix_world, tgt.matrix_world
    sq, tq = sw.to_quaternion(), tw.to_quaternion()
    order = _avgen_bones_parent_first(tgt)
    mapped_order = [b for b in order if b.name in bmap]
    root_bone = mapped_order[0].name if mapped_order else None
    rest_src = {s: (sw @ src.data.bones[s].matrix_local) for s in bmap.values()}
    offs = {}
    for t, d in (offsets or {}).items():
        offs[t] = _AvgenEuler(tuple(_avgen_math.radians(v) for v in d), "XYZ").to_quaternion()
    scale = 1.0
    scene.frame_set(f0)
    start_src = {s: (sw @ src.pose.bones[s].matrix) for s in bmap.values()}
    if root_bone:
        s_root = bmap[root_bone]
        s_ground = min(min((sw @ p.head).z, (sw @ p.tail).z) for p in src.pose.bones)
        t_pts = [p for o in _avgen_skinned_meshes(tgt) for p in (o.matrix_world @ _AvgenVec(c) for c in o.bound_box)]
        t_ground = min(p.z for p in t_pts) if t_pts else min(min((tw @ b.head_local).z, (tw @ b.tail_local).z)
                                                             for b in tgt.data.bones)
        sh = (sw @ src.pose.bones[s_root].head).z - s_ground
        th = (tw @ tgt.data.bones[root_bone].head_local).z - t_ground
        scale = th / sh if sh > 1e-6 else 1.0
    act = avgen_new_clip(name, max(1, f1 - f0) / (scene.render.fps / scene.render.fps_base), tgt)
    prev = {}
    tgt_inv3 = tw.inverted().to_3x3()
    for i, f in enumerate(range(f0, f1 + 1)):
        scene.frame_set(f)
        pose = {}
        for b in order:
            rest = b.matrix_local
            if b.parent:
                follow = pose[b.parent.name] @ b.parent.matrix_local.inverted() @ rest
            else:
                follow = rest.copy()
            if b.name in bmap:
                s = bmap[b.name]
                spb = src.pose.bones[s]
                cur = sw @ spb.matrix
                delta_w = cur.to_quaternion() @ rest_src[s].to_quaternion().inverted()
                if b.name in offs:
                    delta_w = offs[b.name] @ delta_w
                delta_t = tq.inverted() @ delta_w @ tq
                rot = delta_t @ rest.to_quaternion()
                loc = follow.to_translation()
                if root_motion and b.name == root_bone:
                    disp_w = (cur.to_translation() - start_src[s].to_translation()) * scale
                    loc = rest.to_translation() + tgt_inv3 @ disp_w
                desired = _AvgenMatrix.Translation(loc) @ rot.to_matrix().to_4x4()
            else:
                desired = follow
            pose[b.name] = desired
            base = follow if b.parent else rest
            basis = base.inverted() @ desired
            pb = tgt.pose.bones[b.name]
            pb.rotation_mode = "QUATERNION"
            q = basis.to_quaternion()
            if b.name in prev:
                q.make_compatible(prev[b.name])
            prev[b.name] = q
            pb.rotation_quaternion = q
            pb.keyframe_insert("rotation_quaternion", frame=1 + i, group=b.name)
            if b.name == root_bone and root_motion:
                pb.location = basis.to_translation()
                pb.keyframe_insert("location", frame=1 + i, group=b.name)
    act.frame_end = 1 + (f1 - f0)
    done = avgen_finish_clip(act, loop, tgt)
    return {"clip": done["clip"], "frames": done["frames"], "mapped": bmap,
            "unmappedTarget": [b.name for b in order if b.name not in bmap]}
)AVPY";
} // namespace
// END rig helpers

// ---- the prelude ------------------------------------------------------------------------------------------------------

// avgen_preview(name, target=None, turntable=False, size=1024): a medium picture of the scene (or of `target`, an object or
// a list of them) in art/preview/<name>.png, where Create shows it to the person as a result card. Blender's Workbench
// engine, which needs no lights, no GPU shading setup and no samples; headless. A scene with no camera gets one framing
// the target. A turntable is a contact sheet of eight views around the target, each at most 640 px. The scene's own render settings, camera
// and engine are put back afterwards, so the script goes on with Cycles on the CPU as before.
// Kept apart from the fmt string below: Python's braces and fmt's do not mix.
constexpr const char* kPreviewHelper = R"PY(
def avgen_preview(name, target=None, turntable=False, size=1024):
    import math as _m
    import mathutils as _mu
    _scene = _avgen_bpy.context.scene
    _size = max(64, min(int(size), 1280))
    _cell = min(_size, 640) if turntable else _size
    _stem = "".join(_c if (_c.isalnum() or _c in "-_ ") else "-" for _c in str(name)).strip(" .") or "preview"
    if target is None:
        _objs = [_o for _o in _scene.objects if _o.type in ("MESH", "CURVE", "SURFACE", "META", "FONT", "CURVES") and not _o.hide_render]
    elif isinstance(target, (list, tuple)):
        _objs = list(target)
    else:
        _objs = [target]
    _pts = []
    for _o in _objs:
        for _c in _o.bound_box:
            _pts.append(_o.matrix_world @ _mu.Vector(_c))
    if _pts:
        _lo = _mu.Vector((min(p.x for p in _pts), min(p.y for p in _pts), min(p.z for p in _pts)))
        _hi = _mu.Vector((max(p.x for p in _pts), max(p.y for p in _pts), max(p.z for p in _pts)))
    else:
        _lo, _hi = _mu.Vector((-1, -1, -1)), _mu.Vector((1, 1, 1))
    _centre = (_lo + _hi) * 0.5
    _radius = max((_hi - _lo).length * 0.5, 0.01)
    _kept = (_scene.render.engine, _scene.render.resolution_x, _scene.render.resolution_y, _scene.render.resolution_percentage,
             _scene.render.filepath, _scene.render.image_settings.file_format, _scene.camera, _scene.display.shading.light,
             _scene.display.shading.color_type)
    _cam_obj = None
    _frames = []
    try:
        _scene.render.engine = "BLENDER_WORKBENCH"
        _scene.render.resolution_x = _cell
        _scene.render.resolution_y = _cell if (turntable or target is not None or _scene.camera is None) else int(_cell * _kept[2] / max(_kept[1], 1))
        _scene.render.resolution_percentage = 100
        _scene.render.image_settings.file_format = "PNG"
        _scene.display.shading.light = "STUDIO"
        _scene.display.shading.color_type = "MATERIAL"
        _views = 8 if turntable else 1
        _need_cam = turntable or target is not None or _scene.camera is None
        if _need_cam:
            _cam = _avgen_bpy.data.cameras.new("_avgen_preview_cam")
            _cam_obj = _avgen_bpy.data.objects.new("_avgen_preview_cam", _cam)
            _scene.collection.objects.link(_cam_obj)
            _scene.camera = _cam_obj
        _folder = _avgen_os.path.join(AVGEN_ART, "work", "_preview_frames")
        _avgen_os.makedirs(_folder, exist_ok=True)
        for _i in range(_views):
            if _need_cam:
                _az = _m.radians(35 + 360.0 * _i / _views)
                _el = _m.radians(22)
                _dist = _radius / _m.tan(_cam.angle / 2.0) * 1.15
                _dir = _mu.Vector((_m.cos(_az) * _m.cos(_el), _m.sin(_az) * _m.cos(_el), _m.sin(_el)))
                _cam_obj.location = _centre + _dir * _dist
                _cam_obj.rotation_euler = (_centre - _cam_obj.location).to_track_quat("-Z", "Y").to_euler()
                _cam.clip_end = max(_cam.clip_end, _dist * 4.0)
            _path = _avgen_os.path.join(_folder, "f%d.png" % _i) if turntable else _avgen_os.path.join(AVGEN_PREVIEW, _stem + ".png")
            _scene.render.filepath = _path
            _avgen_bpy.ops.render.render(write_still=True)
            _frames.append(_path)
        if turntable:
            import numpy as _np
            _cols = 4
            _rows = (_views + _cols - 1) // _cols
            _sheet = _np.zeros((_rows * _cell, _cols * _cell, 4), dtype=_np.float32)
            _sheet[..., 3] = 1.0
            for _i, _f in enumerate(_frames):
                _img = _avgen_bpy.data.images.load(_f)
                _w, _h = _img.size
                _px = _np.array(_img.pixels[:], dtype=_np.float32).reshape(_h, _w, 4)
                _r, _c = divmod(_i, _cols)
                _y = (_rows - 1 - _r) * _cell
                _sheet[_y:_y + _h, _c * _cell:_c * _cell + _w] = _px
                _avgen_bpy.data.images.remove(_img)
            _out = _avgen_bpy.data.images.new("_avgen_turntable", _cols * _cell, _rows * _cell)
            _out.pixels = _sheet.reshape(-1).tolist()
            _out.filepath_raw = _avgen_os.path.join(AVGEN_PREVIEW, _stem + ".png")
            _out.file_format = "PNG"
            _out.save()
            _avgen_bpy.data.images.remove(_out)
    finally:
        for _f in _frames:
            try:
                if "_preview_frames" in _f:
                    _avgen_os.remove(_f)
            except OSError:
                pass
        try:
            _avgen_os.rmdir(_avgen_os.path.join(AVGEN_ART, "work", "_preview_frames"))
        except OSError:
            pass
        _scene.render.engine, _scene.render.resolution_x, _scene.render.resolution_y, _scene.render.resolution_percentage = _kept[0:4]
        _scene.render.filepath, _scene.render.image_settings.file_format, _scene.camera = _kept[4], _kept[5], _kept[6]
        _scene.display.shading.light, _scene.display.shading.color_type = _kept[7], _kept[8]
        if _cam_obj is not None:
            _avgen_bpy.data.objects.remove(_cam_obj)
            _avgen_bpy.data.cameras.remove(_cam)
    return _avgen_os.path.join(AVGEN_PREVIEW, _stem + ".png")
)PY";

// avgen_help(): every helper the prelude defines, with its signature and the first line of its docstring.
constexpr const char* kHelpHelper = R"PY(
def avgen_help():
    """List the prelude's helpers: name, signature and the first line of what each does. Prints the list and returns it."""
    import inspect as _inspect
    _rows = []
    for _name, _fn in sorted(globals().items()):
        if _name.startswith("avgen_") and callable(_fn) and _inspect.isfunction(_fn):
            try:
                _sig = str(_inspect.signature(_fn))
            except (TypeError, ValueError):
                _sig = "(...)"
            _doc = (_inspect.getdoc(_fn) or "").strip().splitlines()
            _rows.append(_name + _sig + (" - " + _doc[0] if _doc else ""))
    print("\n".join(_rows))
    return _rows
)PY";

std::string artPrelude(const fs::path& artFolder) {
    // The paths were checked by the sandbox profile (no quote, backslash or control character), so a plain literal holds.
    const std::string prelude = fmt::format(R"PY(# ---- AV Gen Studio's art lane prelude (CPU only, small; ADR-2419) ----
import bpy, bmesh, mathutils
from mathutils import Vector, Matrix, Euler, Quaternion
import os as _avgen_os
import bpy as _avgen_bpy
AVGEN_ART = "{}"
AVGEN_OUT = _avgen_os.path.join(AVGEN_ART, "out")
AVGEN_PREVIEW = _avgen_os.path.join(AVGEN_ART, "preview")
AVGEN_WORK = _avgen_os.path.join(AVGEN_ART, "work")
AVGEN_SRC = _avgen_os.path.join(AVGEN_ART, "src")
AVGEN_SCRATCH = _avgen_os.path.join(AVGEN_WORK, "_scratch")
_avgen_os.makedirs(AVGEN_OUT, exist_ok=True)
_avgen_os.makedirs(AVGEN_PREVIEW, exist_ok=True)
_avgen_os.makedirs(AVGEN_WORK, exist_ok=True)
_avgen_os.makedirs(AVGEN_SCRATCH, exist_ok=True)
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
        if _long > 1280:
            _s.render.resolution_percentage = max(1, int(_s.render.resolution_percentage * 1280 / _long))
_avgen_bpy.app.handlers.load_post.append(_avgen_cpu_small)
_avgen_cpu_small()
)PY",
                                            artFolder.string());
    return prelude + kRigCore + kRigClips + kRigRetarget + kPreviewHelper + treeWindBlenderHelpers() +
           piecesBlenderHelpers() + morphBlenderHelpers() + tileBlenderHelpers() + kHelpHelper + "# ---- the art agent's script ----\n";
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
    if (designer.materialLibrary.empty()) {
        designer.materialLibrary = config.materialLibrary;
    }
    designer_.configure(std::move(designer));
    PainterConfig painter = config.painter;
    if (painter.materialLibrary.empty()) {
        painter.materialLibrary = config.materialLibrary;
    }
    if (painter.home.empty()) {
        painter.home = config.home;
    }
    if (painter.tempParent.empty()) {
        painter.tempParent = config.tempParent;
    }
    painter_.configure(std::move(painter));
    SamplerConfig sampler = config.sampler;
    if (sampler.home.empty()) {
        sampler.home = config.home;
    }
    if (sampler.tempParent.empty()) {
        sampler.tempParent = config.tempParent;
    }
    sampler_.configure(std::move(sampler));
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
    }
    s.available = s.reason.empty();
    // Blender runs on the CPU by the prelude's rule; it needs no window and no licence service.
    return s;
}

void ArtLane::useStandIn(ArtLaneStandIn standIn) {
    const std::lock_guard lock(mutex_);
    standIn_ = standIn.answer ? std::make_shared<const ArtLaneStandIn>(std::move(standIn)) : nullptr;
}

ArtLaneStatus ArtLane::status() const {
    ArtLaneStatus s;
    {
        const std::lock_guard lock(mutex_);
        if (standIn_) {
            s.apps = standIn_->apps;
            s.available = s.apps.any();
            return s;
        }
        s.blender = config_.blender;
        s.blenderMcp = config_.blenderMcp;
        s.apps.apps.push_back(blenderStatusLocked());
    }
    s.apps.apps.push_back(houdini_.status());
    s.apps.apps.push_back(designer_.status().appStatus());
    s.apps.apps.push_back(painter_.status().appStatus());
    s.apps.apps.push_back(sampler_.status().appStatus());
    s.reason = s.apps.apps.front().reason;
    s.available = s.apps.any();
    return s;
}

bool ArtLane::offers(std::string_view tool) const {
    const ArtToolSpec* spec = findArtTool(tool);
    if (spec == nullptr || !status().apps.available(spec->app)) {
        return false;
    }
    {
        const std::lock_guard lock(mutex_);
        if (standIn_) {
            return true;
        }
    }
    if (spec->app != "blender" || spec->mcpName.empty()) {
        return true; // Studio runs it itself (blender.run)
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

pid_t ArtLane::runningPid() const {
    const std::lock_guard lock(handleMutex_);
    return runningPid_;
}

fs::path ArtLane::controlFolder() const {
    const std::lock_guard lock(mutex_);
    return control_;
}

bool ArtLane::cancelRunning() {
    const bool busy = busy_.load(); // now: the run can be over before the look below is
    (void)houdini_.cancelRunning();
    const bool designer = designer_.cancelRunning();
    const bool painter = painter_.cancelRunning();
    const bool sampler = sampler_.cancelRunning();
    std::string mark;
    {
        const std::lock_guard lock(handleMutex_);
        if (runningPid_ > 0) {
            cancelRequested_ = true;
            (void)::killpg(runningPid_, SIGKILL);
            mark = runningMark_;
        }
        if (runningClient_) {
            runningClient_->kill();
        }
    }
    // What left the group. A short look, as this may be the main thread: the run's own thread takes the time it needs.
    (void)stopRunProcesses(RunProcesses{.mark = mark}, std::chrono::milliseconds{100});
    return busy || designer || painter || sampler;
}

void ArtLane::stop() {
    houdini_.stop();
    designer_.stop();
    painter_.stop();
    sampler_.stop();
    {
        const std::lock_guard handle(handleMutex_);
        if (runningPid_ > 0) {
            cancelRequested_ = true;
            (void)::killpg(runningPid_, SIGKILL);
        }
    }
    const std::lock_guard lock(mutex_);
    stopLocked();
}

void ArtLane::stopLocked() {
    if (client_) {
        client_->stop();
        client_.reset();
    }
    clientProject_.clear();
    std::error_code ec;
    if (!scratch_.empty()) {
        fs::remove_all(scratch_, ec);
        scratch_.clear();
    }
    if (!control_.empty()) {
        fs::remove_all(control_, ec);
        control_.clear();
        profile_.clear();
    }
}

Result<void> ArtLane::ensureScratch() {
    if (!scratch_.empty() && !control_.empty()) {
        if (isRealFolder(scratch_) && isRealFolder(control_)) {
            return {};
        }
    }
    std::error_code ec;
    const int n = gScratchCounter.fetch_add(1);
    const fs::path dir = config_.tempParent / fmt::format("avgen-art-{}-{}", ::getpid(), n);
    // ADR-3155: Studio's own files (the profiles, each run's wrapper and job) beside it, in a folder no run may write. Its
    // name does not begin with the scratch folder's, so no rule for one can match the other.
    const fs::path ctl = config_.tempParent / fmt::format("avgen-artctl-{}-{}", ::getpid(), n);
    fs::remove_all(dir, ec);
    fs::remove_all(ctl, ec);
    if (::mkdir(dir.c_str(), 0700) != 0) {
        return fail("cannot make the art lane's scratch folder '{}': {}", dir.string(), std::strerror(errno));
    }
    if (::mkdir(ctl.c_str(), 0700) != 0) {
        const int err = errno;
        fs::remove_all(dir, ec);
        return fail("cannot make the art lane's control folder '{}': {}", ctl.string(), std::strerror(err));
    }
    scratch_ = resolvedPath(dir);
    control_ = resolvedPath(ctl);
    for (const char* sub : {"home", "tmp", "blender-user/config", "blender-user/scripts", "blender-user/datafiles",
                            "blender-user/extensions"}) {
        fs::create_directories(scratch_ / sub, ec);
    }
    return {};
}

namespace {

// Blender's whole environment (blender.run): nothing of Studio's own is passed on.
std::vector<std::string> blenderEnvironment(const fs::path& scratch) {
    const fs::path user = scratch / "blender-user";
    return {
        "HOME=" + (scratch / "home").string(),
        "TMPDIR=" + (scratch / "tmp").string() + "/",
        "PATH=/usr/bin:/bin",
        "LANG=en_US.UTF-8",
        "BLENDER_USER_RESOURCES=" + user.string(),
        "BLENDER_USER_CONFIG=" + (user / "config").string(),
        "BLENDER_USER_SCRIPTS=" + (user / "scripts").string(),
        "BLENDER_USER_DATAFILES=" + (user / "datafiles").string(),
        "BLENDER_USER_EXTENSIONS=" + (user / "extensions").string(),
        "PYTHONDONTWRITEBYTECODE=1",
        "PYTHONNOUSERSITE=1",
    };
}

// The server's whole environment: Blender's, and where blender-mcp finds Blender.
std::vector<std::string> laneEnvironment(const fs::path& scratch, const fs::path& blender) {
    std::vector<std::string> env = blenderEnvironment(scratch);
    env.push_back("BLENDER_PATH=" + blender.string());
    // Belt and braces with the sandbox's network deny: blender-mcp's "is the person's Blender open?" probe goes to a port
    // nothing listens on, never to the add-on's 9876.
    env.push_back("BLENDER_MCP_HOST=127.0.0.1");
    env.push_back("BLENDER_MCP_PORT=1");
    return env;
}

} // namespace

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
    box.names = install.names;
    box.names.push_back(config_.blender);
    box.executables.push_back(blenderBundle(resolvedPath(config_.blender)));
    box.runMark = newRunMark();
    auto profile = artSandboxProfile(box);
    if (!profile) {
        return std::unexpected(profile.error());
    }
    profile_ = control_ / "mcp.sb";
    if (auto w = writePrivate(profile_, *profile); !w) {
        return std::unexpected(w.error());
    }
    McpLaunch launch;
    launch.argv = sandboxedArgv(profile_, {install.launcher.string()});
    launch.env = laneEnvironment(scratch_, config_.blender);
    launch.cwd = project_ / "art";
    launch.runMark = box.runMark;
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
        if (spec.app != "blender" || spec.mcpName.empty()) {
            continue;
        }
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
    // Under mutex_. Empty: none named (blender.run starts from an empty scene).
    if (!arguments.contains("blendFile")) {
        return fs::path{};
    }
    if (!arguments.at("blendFile").is_string()) {
        return fail("blendFile is not a path");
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
    std::shared_ptr<const ArtLaneStandIn> standIn;
    {
        const std::lock_guard lock(mutex_);
        standIn = standIn_;
    }
    if (standIn) {
        if (!standIn->apps.available(spec->app)) {
            return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                      fmt::format("{} is not available", artAppTitle(spec->app)),
                                                      "make the asset with another application", nullptr});
        }
        return standIn->answer(tool, arguments);
    }
    if (spec->app == "painter") {
        return callPainter(tool, arguments, cancelled, owner);
    }
    if (spec->app == "sampler") {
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
        return sampler_.call(tool, arguments, project, cancelled);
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
    if (isCharacterTool(tool)) {
        return callCharacter(tool, arguments, cancelled, owner);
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
    if (projectFolderGone(project_)) {
        return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, projectGoneMessage(project_), "", nullptr});
    }
    if (!spec->mcpName.empty() && std::find(missing_.begin(), missing_.end(), spec->mcpName) != missing_.end()) {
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
    if (spec->args == ArtToolSpec::Args::Run) {
        return runBlender(lock, arguments, cancelled); // ADR-3155: Studio runs Blender itself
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
    if (spec->args == ArtToolSpec::Args::BlendFile) {
        auto blend = blendFileArgument(arguments);
        if (!blend || blend->empty()) {
            {
                const std::lock_guard handle(handleMutex_);
                runningClient_.reset();
            }
            return api::CallResult::refused(ToolError{ToolErrorCode::InvalidArguments,
                                                      blend ? std::string("no blendFile was named") : blend.error().message,
                                                      "name a .blend file under the project", nullptr});
        }
        mcpArgs = mcpArguments(*spec, arguments, *blend);
    } else {
        mcpArgs = mcpArguments(*spec, arguments, {});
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
        const std::string text = errorText(outcome.result);
        if (text.find("Blender CLI timed out") != std::string::npos) {
            return api::CallResult::refused(ToolError{ToolErrorCode::Busy,
                                                      fmt::format("Blender: '{}' passed blender-mcp's 2-minute limit and "
                                                                  "was stopped",
                                                                  tool),
                                                      "", std::move(details)});
        }
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal, "Blender: " + text,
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

// ADR-3155: blender.run, with Blender started by Studio itself (no blender-mcp, so no 120 s cut): one sandboxed Blender in
// a process group of its own, Studio's wrapper and the job in the control folder, the result and the saved scene in a new
// folder of the scratch folder that Studio holds open and reads through no link.
api::CallResult ArtLane::runBlender(std::unique_lock<std::mutex>& lock, const json& arguments,
                                    const std::function<bool()>& cancelled) {
    const auto refused = [](ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
        return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), std::move(details)});
    };
    if (!arguments.contains("code") || !arguments.at("code").is_string()) {
        return refused(ToolErrorCode::InvalidArguments, "code is not a Python script", "pass the script as a string");
    }
    std::chrono::milliseconds timeout = config_.runTimeout;
    if (arguments.contains("timeoutSeconds")) {
        const json& t = arguments.at("timeoutSeconds");
        if (!t.is_number() || !(t.get<double>() > 0.0)) {
            return refused(ToolErrorCode::InvalidArguments, "timeoutSeconds is not a number of seconds",
                           fmt::format("a whole number of seconds, at most {}",
                                       std::chrono::duration_cast<std::chrono::seconds>(config_.maxRunTimeout).count()));
        }
        timeout = std::chrono::milliseconds{static_cast<std::int64_t>(std::min(t.get<double>(), 1.0e7) * 1000.0)};
    }
    timeout = std::min(timeout, config_.maxRunTimeout);
    const auto limitSeconds = std::chrono::duration_cast<std::chrono::seconds>(timeout).count();
    const auto capSeconds = std::chrono::duration_cast<std::chrono::seconds>(config_.maxRunTimeout).count();
    const fs::path project = project_;
    auto blend = blendFileArgument(arguments);
    if (!blend) {
        return refused(ToolErrorCode::InvalidArguments, blend.error().message, "name a .blend file under the project");
    }
    if (auto s = ensureScratch(); !s) {
        return refused(ToolErrorCode::Unavailable, "Blender could not be started: " + s.error().message, "");
    }
    // The run's sandbox: Blender alone may run; it reads Blender, the project and Studio's control folder, writes art/ and
    // the scratch folder. blender-mcp and its interpreter are not in it.
    const fs::path bundle = blenderBundle(resolvedPath(config_.blender));
    ArtSandbox box;
    box.home = config_.home;
    box.project = project;
    box.art = project / "art";
    box.scratch = scratch_;
    box.readRoots = {bundle, control_};
    box.executables = {bundle};
    box.names = {config_.blender};
    box.runMark = newRunMark();
    auto profileText = artSandboxProfile(box);
    if (!profileText) {
        return refused(ToolErrorCode::Unavailable, "Blender could not be started: " + profileText.error().message, "");
    }
    const fs::path profile = control_ / "blender.sb";
    if (auto w = writePrivate(profile, *profileText); !w) {
        return refused(ToolErrorCode::Unavailable, "Blender could not be started: " + w.error().message, "");
    }
    // Studio's files for this run (read only to it), and a new folder for what it writes back, made by mkdtemp and held
    // open: a run that swaps the folder for a link afterwards changes nothing Studio reads.
    const fs::path jobDir = control_ / fmt::format("run-{}", ++runs_);
    std::error_code ec;
    fs::remove_all(jobDir, ec);
    if (::mkdir(jobDir.c_str(), 0700) != 0) {
        return refused(ToolErrorCode::Unavailable, fmt::format("Blender could not be started: {}", std::strerror(errno)), "");
    }
    auto folder = makeRunFolder(scratch_);
    if (!folder) {
        fs::remove_all(jobDir, ec);
        return refused(ToolErrorCode::Unavailable, "Blender could not be started: " + folder.error().message, "");
    }
    const fs::path work = folder->path;
    struct Cleanup {
        fs::path job;
        fs::path work;
        ~Cleanup() {
            std::error_code e;
            fs::remove_all(job, e);
            fs::remove_all(work, e);
        }
    } cleanup{jobDir, work};
    const std::string job = artPrelude(resolvedPath(project / "art")) +
                            scriptWithLineErrors(arguments.at("code").get<std::string>()) + "\n" + resultEpilogue() +
                            sourceEpilogue(work / "source.blend");
    if (auto w = writeNew(jobDir / "job.py", job); !w) {
        return refused(ToolErrorCode::Internal, w.error().message, "");
    }
    if (auto w = writeNew(jobDir / "run.py", runnerScript(jobDir / "job.py", work / "result.json", blend->empty())); !w) {
        return refused(ToolErrorCode::Internal, w.error().message, "");
    }
    std::vector<std::string> command{config_.blender.string(), "--background", "--factory-startup", "--disable-autoexec",
                                     "--offline-mode", "--python-exit-code", "1"};
    if (!blend->empty()) {
        command.push_back(blend->string());
    }
    command.push_back("--python");
    command.push_back((jobDir / "run.py").string());
    const std::vector<std::string> argv = sandboxedArgv(profile, command);
    const std::vector<std::string> env = blenderEnvironment(scratch_);
    const fs::path crashDir = scratch_ / "tmp";
    lock.unlock();

    clearCrashReports(crashDir);
    const ArtFolderState before = scanArtFolder(project);
    const ArtScratchState scratchBefore = scanArtScratch(project);
    const auto began = std::chrono::steady_clock::now();
    const RunEnd end = runGroup(argv, env, project / "art", timeout, cancelled, runningPid_, box.runMark, runningMark_,
                                cancelRequested_, handleMutex_);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();

    // What the run returned: its own file, read through no link.
    json doc;
    std::string unreadable;
    if (end.how == RunEnd::How::Exited) {
        bool over = false;
        auto text = readRunFile(folder->handle, "result.json", kResultCap, over);
        if (!text) {
            unreadable = text.error().message;
        } else if (over) {
            doc = json{{"ok", true}, {"result", json(text->substr(0, kOutputCap) + "\n... (cut at 32 KB)")}};
        } else {
            doc = json::parse(*text, nullptr, false);
            if (doc.is_discarded() || !doc.is_object()) {
                doc = json();
                unreadable = "its result is not JSON";
            }
        }
    }
    const bool ok = doc.is_object() && doc.value("ok", false) && doc.contains("result");
    // The run's scratch goes before the diff, so it is neither listed as produced nor taken for an asset.
    const std::vector<std::string> scratchCleared = pruneRunScratch(project, scratchBefore);
    std::vector<std::string> removed;
    std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    // ADR-3091 (amended): a run that made an asset leaves its source in art/src/blender/.
    std::string source;
    if (ok) {
        const std::string asset =
            arguments.contains("asset") ? arguments.at("asset").get<std::string>() : assetFromProduced(produced);
        if (!asset.empty()) {
            // The asset's source is replaced only by a run that opened it (or when there is none yet). Any other run
            // naming the asset -- a side job in an empty scene, say -- keeps its scene beside it as <asset>-N.blend,
            // so the model's own file is never overwritten by something else.
            const fs::path dir = project / "art" / "src" / "blender";
            std::string name = asset + ".blend";
            std::error_code ec;
            bool openedIt = false;
            if (arguments.contains("blendFile") && arguments.at("blendFile").is_string()) {
                const fs::path given{arguments.at("blendFile").get<std::string>()};
                const fs::path full = given.is_absolute() ? given : project / given;
                openedIt = fs::exists(dir / name, ec) && fs::equivalent(full, dir / name, ec);
            }
            if (!openedIt && fs::exists(dir / name, ec)) {
                for (int n = 2; n < 10000; ++n) {
                    name = fmt::format("{}-{}.blend", asset, n);
                    if (!fs::exists(dir / name, ec)) {
                        break;
                    }
                }
            }
            // ADR-3155: through no link on either side. The file it replaces is kept as <name>1, Blender's own backup name.
            auto to = openArtFolder(project / "art", fs::path("src") / "blender");
            const Result<void> kept = to ? keepRunFile(folder->handle, "source.blend", *to, name, name + "1")
                                         : Result<void>(std::unexpected(to.error()));
            if (kept) {
                source = "art/src/blender/" + name;
                removed.clear();
                produced = producedFiles(project, before, scanArtFolder(project), &removed);
            } else {
                log::warn("ai: art lane: could not keep the source of '{}': {}", asset, kept.error().message);
            }
        }
    }
    json producedJson = json::array();
    for (const ProducedFile& f : produced) {
        producedJson.push_back(f.toJson());
    }
    json details{{"produced", producedJson}, {"removed", removed}, {"seconds", seconds}};
    if (!scratchCleared.empty()) {
        details["scratchCleared"] = scratchCleared;
    }
    switch (end.how) {
    case RunEnd::How::NotStarted:
        return refused(ToolErrorCode::Unavailable, "Blender could not be started: " + end.message, "", std::move(details));
    case RunEnd::How::Cancelled:
        return refused(ToolErrorCode::Cancelled, "'blender.run' was cut off: AV Gen stopped the Blender run",
                       "do not retry it now", std::move(details));
    case RunEnd::How::TimedOut:
        return refused(ToolErrorCode::Busy, fmt::format("'blender.run' ran past {} s and was stopped", limitSeconds),
                       fmt::format("split very long work into several runs, each continuing from the .blend the last one "
                                   "saved (blendFile), or ask for more time with timeoutSeconds (at most {})",
                                   capSeconds),
                       std::move(details));
    case RunEnd::How::Exited:
        break;
    }
    const auto capped = [](std::string text) {
        if (text.size() > 4000) {
            text = text.substr(0, 4000) + " ...";
        }
        return text;
    };
    // No result, and the process died of a signal (or reported one): Blender failed, not the script's Python.
    const std::string report = doc.is_object() ? std::string() : readCrashReport(crashDir);
    // A wrapper that reports a signal as an exit code says 128 + the signal.
    const int code = end.exitCode - 128;
    const bool reported = code == SIGSEGV || code == SIGBUS || code == SIGABRT || code == SIGILL || code == SIGFPE;
    const int signal = end.signal != 0 ? end.signal : (reported ? code : 0);
    if (!doc.is_object() && signal != 0) {
        details["signal"] = signalName(signal);
        std::string said = crashSummary(report);
        if (said.empty() && !end.log.empty()) {
            said = "\nIts last output:\n" +
                   (end.log.size() > 1500 ? "..." + end.log.substr(end.log.size() - 1500) : end.log);
        }
        if (signal == SIGKILL) {
            return refused(ToolErrorCode::Internal,
                           "Blender was killed from outside (SIGKILL) before it could finish, which usually means the "
                           "machine ran out of memory. This is not a Python error from your script." + said,
                           "use less memory: smaller images and bakes, fewer subdivisions, or the work split over "
                           "several runs",
                           std::move(details));
        }
        return refused(ToolErrorCode::Internal,
                       fmt::format("Blender itself crashed ({}). This is not a Python error from your script.{}",
                                   signalName(signal), said),
                       "the same script will probably crash it again: do that step another way (another operator, a "
                       "simpler setup, the data stored differently), and run less at a time to find which step it is",
                       std::move(details));
    }
    if (!doc.is_object()) {
        std::string tail = end.log.size() > 4000 ? "..." + end.log.substr(end.log.size() - 4000) : end.log;
        return refused(ToolErrorCode::Internal,
                       fmt::format("Blender ended without a result (exit {}{}){}", end.exitCode,
                                   unreadable.empty() ? "" : ": " + unreadable, tail.empty() ? "" : "\n" + tail),
                       "fix the script and run it again", std::move(details));
    }
    if (!ok) {
        const std::string error = doc.contains("error") && doc.at("error").is_string() ? doc.at("error").get<std::string>()
                                                                                       : std::string("Blender reported an error");
        return refused(ToolErrorCode::Internal, "Blender: " + capped(error), "fix the script and run it again",
                       std::move(details));
    }
    json output = doc.at("result");
    if (output.dump().size() > kOutputCap) {
        output = json(output.dump(2).substr(0, kOutputCap) + "\n... (cut at 32 KB)");
    } else {
        output = unwrapValue(std::move(output));
    }
    api::CallResult r;
    r.result = json{{"output", std::move(output)}, {"produced", producedJson}, {"removed", removed}, {"seconds", seconds},
                    {"source", source.empty() ? json(nullptr) : json(source)}};
    if (!scratchCleared.empty()) {
        r.result["scratchCleared"] = scratchCleared;
    }
    std::string files;
    for (const ProducedFile& f : produced) {
        files += (files.empty() ? "" : ", ") + f.path;
    }
    r.summary = fmt::format("Blender ran for {:.1f} s{}", seconds, files.empty() ? "" : "; produced " + files);
    return r;
}

api::CallResult ArtLane::callCharacter(const std::string& tool, const json& arguments, const std::function<bool()>& cancelled,
                                       const std::string& owner) {
    fs::path project;
    {
        const std::lock_guard lock(mutex_);
        project = project_;
    }
    // Each job is a blender.run like any other, with Studio's script: the lane's sandbox, limits and cut-off are its.
    return callCharacterTool(tool, arguments, project, [&](const std::string& job, const json& args, int seconds) {
        return call("blender.run", json{{"code", characterScript(job, args)}, {"timeoutSeconds", seconds}}, cancelled, owner);
    });
}

api::CallResult ArtLane::callPainter(const std::string& tool, const json& arguments, const std::function<bool()>& cancelled,
                                     const std::string& owner) {
    fs::path project;
    {
        const std::lock_guard lock(mutex_);
        project = project_;
    }
    json args = arguments;
    // Painter is given an OBJ. A GLB (what Blender and Houdini hand over) or an FBX is converted by Studio's own fixed
    // Blender script, in the art sandbox, into art/work/<asset>/<asset>_painter.obj; the agent's code is never involved.
    if (tool == "painter.texture" && args.is_object() && args.contains("mesh") && args.at("mesh").is_string() &&
        args.contains("asset") && args.at("asset").is_string() && !project.empty()) {
        const fs::path given{args.at("mesh").get<std::string>()};
        std::string ext = given.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const std::string asset = args.at("asset").get<std::string>();
        const bool fbx = ext == ".fbx"; // it can name pictures anywhere, and Painter opens only what Studio wrote (ADR-3457)
        if ((ext == ".glb" || ext == ".gltf" || fbx) && plainAssetName(asset)) {
            if (!painter_.status().available) {
                return painter_.call(tool, args, project, cancelled); // refuses with Painter's own reason
            }
            if (!status().apps.available("blender")) {
                return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                          fmt::format("Painter takes an OBJ, and Blender is not available to convert this {}", fbx ? "FBX" : "GLB"),
                                                          "export the model as OBJ from the application that made it", nullptr});
            }
            const fs::path root = resolvedPath(project);
            const fs::path glb = resolvedPath(given.is_absolute() ? given : root / given);
            std::error_code ec;
            if (!inside(glb, root) || !fs::is_regular_file(glb, ec)) {
                return api::CallResult::refused(ToolError{ToolErrorCode::NotFound,
                                                          fmt::format("there is no model '{}' in the project", given.string()), "", nullptr});
            }
            const fs::path obj = root / "art" / "work" / asset / (asset + "_painter.obj");
            fs::create_directories(obj.parent_path(), ec);
            const json paths{{"in", glb.string()}, {"out", obj.string()}, {"fbx", fbx}};
            std::string b64;
            {
                static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                const std::string raw = paths.dump();
                for (std::size_t i = 0; i < raw.size(); i += 3) {
                    unsigned v = static_cast<unsigned char>(raw[i]) << 16;
                    if (i + 1 < raw.size()) v |= static_cast<unsigned char>(raw[i + 1]) << 8;
                    if (i + 2 < raw.size()) v |= static_cast<unsigned char>(raw[i + 2]);
                    b64 += kB64[(v >> 18) & 63];
                    b64 += kB64[(v >> 12) & 63];
                    b64 += i + 1 < raw.size() ? kB64[(v >> 6) & 63] : '=';
                    b64 += i + 2 < raw.size() ? kB64[v & 63] : '=';
                }
            }
            const std::string script = fmt::format(R"PY(# Studio's model to OBJ conversion for Painter (fixed)
import base64, json, os, bpy
_p = json.loads(base64.b64decode('{}').decode('utf-8'))
bpy.ops.wm.read_factory_settings(use_empty=True)
if not _p['fbx']:
    bpy.ops.import_scene.gltf(filepath=_p['in'])
elif hasattr(bpy.types, 'WM_OT_fbx_import'):
    bpy.ops.wm.fbx_import(filepath=_p['in'])
else:
    bpy.ops.import_scene.fbx(filepath=_p['in'])
# An FBX keeps its materials' names: Painter makes a texture set of each.
bpy.ops.wm.obj_export(filepath=_p['out'], export_materials=_p['fbx'], export_uv=True, export_normals=True,
                      export_material_groups=not _p['fbx'])
_m = os.path.splitext(_p['out'])[0] + '.mtl'
if os.path.exists(_m):
    os.remove(_m)
result = {{'obj': _p['out']}}
)PY",
                                                   b64);
            const api::CallResult converted = call("blender.run", json{{"code", script}}, cancelled, owner);
            if (!converted.success) {
                return api::CallResult::refused(
                    ToolError{converted.error ? converted.error->code : ToolErrorCode::Internal,
                              "the model could not be converted for Painter: " + (converted.error ? converted.error->message : std::string{}),
                              "export the model as OBJ instead", nullptr});
            }
            if (!fs::is_regular_file(obj, ec)) {
                return api::CallResult::refused(ToolError{ToolErrorCode::Internal, "Blender wrote no OBJ for Painter", "", nullptr});
            }
            args["mesh"] = (fs::path("art") / "work" / asset / (asset + "_painter.obj")).generic_string();
        }
    }
    busy_.store(true);
    struct Done {
        std::atomic<bool>& busy;
        ~Done() { busy.store(false); }
    } done{busy_};
    return painter_.call(tool, args, project, cancelled);
}

} // namespace avgen::ai
