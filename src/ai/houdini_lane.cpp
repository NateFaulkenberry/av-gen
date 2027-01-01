#include "ai/houdini_lane.hpp"

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <regex>
#include <sstream>

#include <condition_variable>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// The system's libarchive (as assets/archive_extract.cpp): no header ships with macOS, so the calls are declared here.
extern "C" {
struct archive;
struct archive_entry;
struct archive* archive_read_new(void);
int archive_read_support_filter_none(struct archive*);
int archive_read_support_format_zip(struct archive*);
int archive_read_open_filename(struct archive*, const char* filename, size_t blockSize);
int archive_read_next_header(struct archive*, struct archive_entry**);
ssize_t archive_read_data(struct archive*, void*, size_t);
int archive_read_data_skip(struct archive*);
int archive_read_free(struct archive*);
const char* archive_entry_pathname(struct archive_entry*);
mode_t archive_entry_filetype(struct archive_entry*);
int64_t archive_entry_size(struct archive_entry*);
}

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::size_t kOutputCap = 32u << 10;
constexpr std::size_t kResultCap = 4u << 20; // a run's result file, read at most this far
constexpr std::size_t kPageCap = 24u << 10;
constexpr int kLicencePort = 1714; // hserver, the local licence server every Houdini process asks
constexpr const char* kNoLicence = "No licenses could be found";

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

// What a run answered, read as untrusted (ai/run_files): null when it left none, or one that is not a plain JSON object.
json readAnswer(const FolderHandle& folder) {
    bool over = false;
    const auto text = readRunFile(folder, "result.json", kResultCap, over);
    if (!text) {
        return json();
    }
    if (over) {
        return json{{"ok", true}, {"result", "(the result was over 4 MB and was cut: write large data to a file under art/)"}};
    }
    json doc = json::parse(*text, nullptr, false);
    return doc.is_object() ? doc : json();
}

// The run's log as the agent should read it: Houdini prints a line per OpenCL probe when the GPU is denied; folded.
std::string tidyLog(const std::string& log) {
    std::istringstream lines(log);
    std::string line;
    std::string out;
    int opencl = 0;
    while (std::getline(lines, line)) {
        if (line.rfind("OpenCL Exception", 0) == 0) {
            ++opencl;
            continue;
        }
        out += line + "\n";
    }
    if (opencl > 0) {
        out += fmt::format("({} OpenCL device errors: there is no GPU in the sandbox and no CPU OpenCL device on this Mac, "
                           "so OpenCL nodes fail)\n",
                           opencl);
    }
    if (out.size() > 4000) {
        out = "...\n" + out.substr(out.size() - 4000);
    }
    return out;
}

struct ProcessEnd {
    enum class How : std::uint8_t { Exited, Cancelled, TimedOut, NotStarted };
    How how = How::NotStarted;
    int exitCode = -1;
    std::string message;
};

// One sandboxed process in a group of its own, its stdout and stderr into `output`, waited for. `group` is set while it
// runs (under `handle`), so a cancel from another thread reaches it. Whatever left the group is found by the run's `mark`.
ProcessEnd runGroup(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                    const fs::path& output, std::chrono::milliseconds timeout, const std::function<bool()>& cancelled,
                    const std::string& mark, pid_t& group, std::string& groupMark, std::mutex& handle) {
    ProcessEnd end;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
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
        end.message = fmt::format("cannot start '{}': {}", a[0], std::strerror(rc));
        return end;
    }
    {
        const std::lock_guard lock(handle);
        group = pid;
        groupMark = mark;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    ProcessEnd::How killedFor = ProcessEnd::How::Exited;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            break;
        }
        if (killedFor == ProcessEnd::How::Exited) {
            if (cancelled && cancelled()) {
                killedFor = ProcessEnd::How::Cancelled;
            } else if (std::chrono::steady_clock::now() > deadline) {
                killedFor = ProcessEnd::How::TimedOut;
            }
            if (killedFor != ProcessEnd::How::Exited) {
                (void)::killpg(pid, SIGKILL);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    {
        const std::lock_guard lock(handle);
        (void)::killpg(pid, SIGKILL); // anything it left behind in its group (husk)
        group = -1;
        groupMark.clear();
    }
    (void)stopRunProcesses(RunProcesses{.mark = mark});
    // Killed from another thread (Stop, a show) while it ran: that is a cancel, not a crash.
    if (killedFor == ProcessEnd::How::Exited && WIFSIGNALED(status) && cancelled && cancelled()) {
        killedFor = ProcessEnd::How::Cancelled;
    }
    end.how = killedFor;
    end.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return end;
}

// The descriptor a session reads its requests from. Not stdin: a program the script starts (a shell, say) would read
// stdin, wait on it and eat the next request. Stdin is /dev/null, as for a one-shot run.
constexpr int kRequestFd = 3;

// A sandboxed process in a group of its own that reads requests on `kRequestFd`: stdout and stderr appended to `output`.
// The pipe's write end is returned (no SIGPIPE: a write to a dead session fails with EPIPE).
struct Spawned {
    pid_t pid = -1;
    int input = -1;
};
Result<Spawned> spawnServing(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd,
                             const fs::path& output) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return fail("cannot make a pipe for Houdini: {}", std::strerror(errno));
    }
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[0], kRequestFd);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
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
    ::close(fds[0]);
    if (rc != 0) {
        ::close(fds[1]);
        return fail("cannot start '{}': {}", a[0], std::strerror(rc));
    }
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(fds[1], F_SETNOSIGPIPE, 1);
#endif
    return Spawned{pid, fds[1]};
}

std::atomic<int> gScratchCounter{0};

} // namespace

// ---- finding ----------------------------------------------------------------------------------------------------------

fs::path locateHython(std::string_view configured) {
    if (!configured.empty()) {
        const fs::path p{std::string(configured)};
        return executable(p) ? p : fs::path{};
    }
    const fs::path standard = kHoudiniDefaultHython;
    return executable(standard) ? standard : fs::path{};
}

fs::path houdiniInstallRoot(const fs::path& hython) {
    const fs::path real = resolvedPath(hython);
    for (fs::path p = real.parent_path(); !p.empty() && p != p.root_path(); p = p.parent_path()) {
        std::error_code ec;
        if (fs::is_directory(p / "Frameworks" / "Houdini.framework", ec)) {
            return p;
        }
    }
    return real.parent_path();
}

fs::path houdiniHelpDir(const fs::path& hython) { return resolvedPath(hython).parent_path().parent_path() / "houdini" / "help"; }

std::vector<std::string> houdiniEnvironment(const fs::path& scratch, const fs::path& hython, int threads) {
    const fs::path bin = resolvedPath(hython).parent_path();
    return {
        "HOME=" + (scratch / "home").string(),
        "TMPDIR=" + (scratch / "tmp").string() + "/",
        // The Karma ROP starts husk through the shell, by name.
        "PATH=" + bin.string() + ":/usr/bin:/bin",
        "LANG=en_US.UTF-8",
        // Preferences, packages and houdini.env: the scratch folder's, never the person's.
        "HOUDINI_USER_PREF_DIR=" + (scratch / "prefs" / "houdini__HVER__").string(),
        "HOUDINI_NO_ENV_FILE=1",
        "HOUDINI_TEMP_DIR=" + (scratch / "tmp").string(),
        // A failed licence check must never open the License Administrator or the Apprentice installer.
        "HOUDINI_NOHKEY=1",
        "HOUDINI_ANONYMOUS_STATISTICS=0",
        "HOUDINI_DISABLE_BACKGROUND_HELP_INDEXING=1",
        "HOUDINI_NO_START_PAGE_SPLASH=1",
        // No GPU device (the sandbox denies it anyway; this Mac has no CPU OpenCL device, so OpenCL nodes fail).
        "HOUDINI_OCL_DEVICETYPE=CPU",
        "HOUDINI_MAXTHREADS=" + std::to_string(std::max(1, threads)),
        "PYTHONDONTWRITEBYTECODE=1",
        "PYTHONNOUSERSITE=1",
    };
}

const std::string& houdiniRunnerSource() {
    static const std::string source = R"AVGENPY(# AV Gen Studio's Houdini runner: scripts in a windowless Houdini (hython), inside the art sandbox.
# Studio writes this file into a folder a run can read and not write, and runs either
#   hython <this file> <request.json>    once: the licence probe
#   hython <this file> --serve           a session: one request path per line on descriptor 3, until it closes
# A request names the script, the result file, the project's art/ folder, an optional .hip* to load first and where to
# save the finished scene. The scene and the script's variables last from one request of a session to the next.
import json as _avgen_json
import math as _avgen_math
import os as _avgen_os
import sys as _avgen_sys
import traceback as _avgen_tb

_avgen_serving = _avgen_sys.argv[1] == "--serve"
_avgen_req = None if _avgen_serving else _avgen_json.load(open(_avgen_sys.argv[1]))


def _avgen_write(doc):
    # Through a temporary file and a rename: Studio never reads half a result.
    _avgen_sys.stdout.flush()
    _avgen_sys.stderr.flush()
    path = _avgen_req["result"]
    with open(path + ".tmp", "w") as f:
        _avgen_json.dump(doc, f, default=str)
    _avgen_os.replace(path + ".tmp", path)


try:
    import hou
except Exception:
    if _avgen_serving:
        print(_avgen_tb.format_exc())
        raise SystemExit(4)
    _avgen_write({"ok": False, "stage": "start", "error": _avgen_tb.format_exc()})
    raise SystemExit(4)

_avgen_licence = str(hou.licenseCategory()).split(".")[-1].lower()
_avgen_apprentice = _avgen_licence.startswith("apprentice")
# What this licence may export. Apprentice may export OBJ (and .bgeo) but not glTF, FBX or Alembic, whatever the
# software lets through, and its renders are watermarked (SideFX's edition comparison).
AVGEN_CAPABILITIES = {
    "licence": _avgen_licence,
    "gltfExport": not _avgen_apprentice,
    "objExport": True,
    "watermarkedRenders": _avgen_apprentice,
}
_avgen_version = hou.applicationVersionString()

if not _avgen_serving:
    _avgen_write({"ok": True, "capabilities": AVGEN_CAPABILITIES, "version": _avgen_version})
    raise SystemExit(0)

AVGEN_ART = AVGEN_OUT = AVGEN_PREVIEW = AVGEN_WORK = AVGEN_SRC = AVGEN_SCRATCH = ""


def _avgen_folders(art):
    global AVGEN_ART, AVGEN_OUT, AVGEN_PREVIEW, AVGEN_WORK, AVGEN_SRC, AVGEN_SCRATCH
    AVGEN_ART = art
    AVGEN_OUT = _avgen_os.path.join(AVGEN_ART, "out")
    AVGEN_PREVIEW = _avgen_os.path.join(AVGEN_ART, "preview")
    AVGEN_WORK = _avgen_os.path.join(AVGEN_ART, "work")
    AVGEN_SRC = _avgen_os.path.join(AVGEN_ART, "src", "houdini")
    AVGEN_SCRATCH = _avgen_os.path.join(AVGEN_WORK, "_scratch")
    for d in (AVGEN_OUT, AVGEN_PREVIEW, AVGEN_WORK, AVGEN_SRC, AVGEN_SCRATCH):
        _avgen_os.makedirs(d, exist_ok=True)
    _avgen_os.chdir(AVGEN_ART)


def _avgen_sop(node):
    n = hou.node(node) if isinstance(node, str) else node
    if n is None:
        raise ValueError("no node %r" % (node,))
    if n.type().category() == hou.objNodeTypeCategory():
        n = n.renderNode() or n.displayNode()
    if n is None or n.type().category() != hou.sopNodeTypeCategory():
        raise ValueError("%r is not a SOP (geometry) node" % (node,))
    return n


def _avgen_rel(path):
    return _avgen_os.path.relpath(path, _avgen_os.path.dirname(AVGEN_ART))


def _avgen_handoff(asset, produced, notes=""):
    folder = _avgen_os.path.join(AVGEN_WORK, asset)
    _avgen_os.makedirs(folder, exist_ok=True)
    doc = {"asset": asset, "step": "houdini", "produced": [_avgen_rel(p) for p in produced], "units": "metres",
           "upAxis": "Y", "licence": _avgen_licence, "notes": notes}
    with open(_avgen_os.path.join(folder, "handoff.json"), "w") as f:
        _avgen_json.dump(doc, f, indent=2)


def avgen_export_obj(node, asset, notes=""):
    """Write a SOP's geometry as art/work/<asset>/<asset>.obj (geometry, normals, UVs; no materials) and the step's
    handoff.json. Returns the path relative to the project. Finish it into a GLB in Blender."""
    geo = _avgen_sop(node).geometry()
    folder = _avgen_os.path.join(AVGEN_WORK, asset)
    _avgen_os.makedirs(folder, exist_ok=True)
    path = _avgen_os.path.join(folder, asset + ".obj")
    geo.saveToFile(path)
    _avgen_handoff(asset, [path], notes)
    return _avgen_rel(path)


def avgen_export_glb(node, asset):
    """Export a SOP as art/out/<asset>.glb with the glTF ROP (no Draco). Only on a licence that may export glTF."""
    if not AVGEN_CAPABILITIES["gltfExport"]:
        raise RuntimeError("this Houdini licence (%s) may not export glTF: export OBJ with avgen_export_obj, then "
                           "make the GLB in Blender" % _avgen_licence)
    sop = _avgen_sop(node)
    path = _avgen_os.path.join(AVGEN_OUT, asset + ".glb")
    rop = hou.node("/out").createNode("gltf", "avgen_gltf_" + asset)
    for name, value in (("outputfile", path), ("makepath", 1), ("usesoppath", 1), ("soppath", sop.path()),
                        ("usedracocompression", 0), ("exportmaterials", 1)):
        if rop.parm(name) is not None:
            rop.parm(name).set(value)
    rop.render()
    rop.destroy()
    return _avgen_rel(path)


AVGEN_MAX_PLACEMENTS = 65536


def avgen_export_points(node, asset, variant="variant"):
    """Write a SOP's points as placements for a scatter: art/out/<asset>.points.json, one entry per point,
    [px, py, pz, qx, qy, qz, qw, sx, sy, sz] in metres, Y up. The rotation is Houdini's instancing rule: `orient`, else
    `N` (the copy's +Z) with `up` (its +Y, default world Y), else none; the scale is `pscale` times `scale`. With an
    integer or string point attribute named `variant`, the points are split into art/out/<asset>_<value>.points.json,
    one file per variant model. At most 65536 placements per file. Returns the files written (relative to the
    project). The engine agent places each with scene.create_node {kind: "scatter", asset, points}."""
    geo = _avgen_sop(node).geometry()
    points = geo.points()
    if not points:
        raise ValueError("%r has no points to place" % (node,))
    has = lambda name: geo.findPointAttrib(name) is not None
    orient, normal, up, pscale, scale = has("orient"), has("N"), has("up"), has("pscale"), has("scale")
    key_attr = variant if variant and has(variant) else None
    world_y = hou.Vector3(0.0, 1.0, 0.0)
    groups = {}
    for p in points:
        pos = p.position()
        if orient:
            q = hou.Quaternion(p.attribValue("orient"))
        elif normal:
            z = hou.Vector3(p.attribValue("N"))
            if z.length() < 1e-9:
                z = hou.Vector3(0.0, 0.0, 1.0)
            z = z.normalized()
            y_hint = hou.Vector3(p.attribValue("up")) if up else world_y
            x = y_hint.cross(z)
            if x.length() < 1e-6:
                x = (hou.Vector3(1.0, 0.0, 0.0) if abs(z[0]) < 0.9 else world_y).cross(z)
            x = x.normalized()
            y = z.cross(x)
            q = hou.Quaternion(hou.Matrix3((tuple(x), tuple(y), tuple(z))))
        else:
            q = hou.Quaternion(0.0, 0.0, 0.0, 1.0)
        s = p.attribValue("pscale") if pscale else 1.0
        sv = p.attribValue("scale") if scale else (1.0, 1.0, 1.0)
        entry = [pos[0], pos[1], pos[2], q[0], q[1], q[2], q[3], s * sv[0], s * sv[1], s * sv[2]]
        groups.setdefault(p.attribValue(key_attr) if key_attr else None, []).append(
            [round(float(v), 6) for v in entry])
    written = []
    for key in sorted(groups, key=lambda k: str(k)):
        entries = groups[key]
        name = asset if key is None else "%s_%s" % (asset, key)
        if len(entries) > AVGEN_MAX_PLACEMENTS:
            raise ValueError("%s has %d placements; one scatter holds at most %d: split it (by area or by variant)"
                             % (name, len(entries), AVGEN_MAX_PLACEMENTS))
        path = _avgen_os.path.join(AVGEN_OUT, name + ".points.json")
        with open(path, "w") as f:
            _avgen_json.dump({"points": entries, "instance": name, "units": "metres", "upAxis": "Y"}, f,
                             separators=(",", ":"))
        written.append(_avgen_rel(path))
    return written


def avgen_export_volume(node, asset, field="density", max_resolution=128, frames=None, fps=None):
    """Write a fog VDB as a volume the engine reads: art/out/<asset>.density.f32 (float32, x fastest, then y, then z)
    and art/out/<asset>.volume.json (its resolution, bounds in metres, peak value, and the scene blocks that place it:
    a grid, a Grid field, and the fog settings). The active voxels plus a one-cell empty border are read densely,
    averaged down by a whole factor until every axis fits `max_resolution` (at most 128), so the density is zero
    outside. `field` names the VDB to read when there are several.
    frames=(first, last): an animated volume (a smoke or pyro sim). Every frame in the range is cooked once, in order;
    the box is the one that holds the volume over the whole range, so the grid never moves, and every frame is
    written into the one file, frame after frame. `fps` defaults to the scene's. Returns the files written."""
    import numpy as _np
    sop = _avgen_sop(node)
    max_resolution = max(8, min(int(max_resolution), 128))

    def pick():
        geo = sop.geometry()
        vdbs = [p for p in geo.prims() if p.type() == hou.primType.VDB]
        if not vdbs:
            raise ValueError("%r holds no VDB: make a fog VDB (VDB from Polygons with fog on, or Convert VDB from a "
                             "Houdini volume) and pass that node" % (node,))
        prim = vdbs[0]
        if geo.findPrimAttrib("name") is not None:
            named = [p for p in vdbs if p.attribValue("name") == field]
            if named:
                prim = named[0]
        return prim

    def active(prim):
        if prim.activeVoxelCount() == 0:
            return None
        box = prim.activeVoxelBoundingBox()
        return ([int(round(box.minvec()[a])) for a in range(3)], [int(round(box.maxvec()[a])) for a in range(3)])

    def dense(prim, lo, hi):
        size = [hi[a] - lo[a] + 1 for a in range(3)]
        # The range's upper corner is exclusive: [lo, hi + 1) is the cells lo..hi.
        return _np.array(prim.voxelRangeAsFloat(hou.BoundingBox(lo[0], lo[1], lo[2], hi[0] + 1, hi[1] + 1, hi[2] + 1)),
                         dtype=_np.float32).reshape(size[2], size[1], size[0])

    # Each frame's active box, its values in that box, and the grid's transform (it must not change over the range).
    if frames is not None:
        first, last = int(frames[0]), int(frames[1])
        if last <= first or last - first + 1 > 10000:
            raise ValueError("frames must be (first, last) with first < last and at most 10000 frames")
    taken = []
    voxel = origin = None
    for f in ([None] if frames is None else range(first, last + 1)):
        if f is not None:
            hou.setFrame(f)
        prim = pick()
        v = tuple(prim.voxelSize())
        o = tuple(prim.indexToPos((0, 0, 0)))
        if voxel is None:
            voxel, origin = v, o
        elif max(abs(v[a] - voxel[a]) for a in range(3)) > 1e-6 * max(voxel) or \
                max(abs(o[a] - origin[a]) for a in range(3)) > 1e-4 * max(voxel):
            raise ValueError("the VDB's voxel size or origin changes at frame %s; keep the voxel size fixed over the "
                             "range" % f)
        box = active(prim)
        taken.append((box, dense(prim, box[0], box[1]) if box is not None else None, prim))
    boxes = [t[0] for t in taken if t[0] is not None]
    if not boxes:
        raise ValueError("the VDB %r has no active voxels%s" % (field, "" if frames is None else " in any frame"))
    lo = [min(b[0][a] for b in boxes) - 1 for a in range(3)]
    hi = [max(b[1][a] for b in boxes) + 1 for a in range(3)]
    size = [hi[a] - lo[a] + 1 for a in range(3)]
    if size[0] * size[1] * size[2] > 512 ** 3:
        raise ValueError("the VDB's active region is %d x %d x %d voxels; make its voxels larger first" % tuple(size))
    factor = 1
    while max(-(-s // factor) for s in size) > max_resolution:
        factor += 1

    def fit(box, values):
        # One frame's values placed in the whole range's box, averaged down by the common factor.
        out = _np.zeros((size[2], size[1], size[0]), dtype=_np.float32)
        if box is not None:
            b0, b1 = box
            out[b0[2] - lo[2]:b1[2] - lo[2] + 1, b0[1] - lo[1]:b1[1] - lo[1] + 1, b0[0] - lo[0]:b1[0] - lo[0] + 1] = values
        if factor > 1:
            out = _np.pad(out, [(0, (-s) % factor) for s in (size[2], size[1], size[0])])
            z, y, x = out.shape
            out = out.reshape(z // factor, factor, y // factor, factor, x // factor, factor).mean(axis=(1, 3, 5))
        return _np.ascontiguousarray(_np.nan_to_num(out, nan=0.0, posinf=0.0, neginf=0.0), dtype="<f4")

    raw = _avgen_os.path.join(AVGEN_OUT, asset + ".density.f32")
    peaks = []
    res = None
    with open(raw, "wb") as fh:
        for box, values, prim in taken:
            out = fit(box, values)
            res = [int(out.shape[2]), int(out.shape[1]), int(out.shape[0])]
            peaks.append(float(out.max()))
            fh.write(out.tobytes())
    peak = max(peaks)
    first_cell = taken[0][2].indexToPos((lo[0], lo[1], lo[2]))
    bounds_min = [first_cell[a] - 0.5 * voxel[a] for a in range(3)]
    bounds_max = [bounds_min[a] + res[a] * factor * voxel[a] for a in range(3)]
    rel_raw = _avgen_rel(raw)
    grid = {"name": asset, "mode": "scalar", "resolution": res, "boundsMin": bounds_min, "boundsMax": bounds_max}
    desc = {"asset": asset, "resolution": res, "boundsMin": bounds_min, "boundsMax": bounds_max, "file": rel_raw,
            "format": "float32", "peak": peak, "units": "metres", "upAxis": "Y"}
    if frames is None:
        grid["initialFile"] = rel_raw
    else:
        rate = float(fps) if fps else float(hou.fps())
        grid.update({"framesFile": rel_raw, "frameCount": len(taken), "frameRate": rate, "frameStart": 0.0})
        desc.update({"frames": len(taken), "fps": rate, "firstFrame": first, "peaks": peaks})
    desc.update({"grid": grid,
                 "field": {"name": asset + "Density", "kind": "field", "field": {"kind": "grid", "reference": asset}},
                 "environment": {"volumeDensityField": asset + "Density", "volumeDensity": 1.0,
                                 "fogHeightFalloff": 0.0}})
    # The other way to place it: a box of its own, standing where the volume was made, drawn in its own colour beside the
    # scene's fog (the `field` above is needed either way; `environment` is the fog route and is left out for this one).
    desc["volume"] = {"id": asset, "type": "volume", "name": asset, "owner": {"kind": "world"},
                      "timing": {"fadeIn": 0.0, "fadeOut": 0.0},
                      "parameters": {"centerX": 0.5 * (bounds_min[0] + bounds_max[0]),
                                     "centerY": 0.5 * (bounds_min[1] + bounds_max[1]),
                                     "centerZ": 0.5 * (bounds_min[2] + bounds_max[2]),
                                     "sizeX": bounds_max[0] - bounds_min[0], "sizeY": bounds_max[1] - bounds_min[1],
                                     "sizeZ": bounds_max[2] - bounds_min[2], "density": 1.0,
                                     "grid": asset + "Density", "temperatureGrid": ""}}
    meta = _avgen_os.path.join(AVGEN_OUT, asset + ".volume.json")
    with open(meta, "w") as fh:
        _avgen_json.dump(desc, fh, indent=1)
    return [_avgen_rel(meta), rel_raw]
AVGEN_MAX_HEIGHTFIELD_SIZE = 2048


def _avgen_png16(path, width, height, values):
    """Write `values` (row-major, 0..65535, row 0 first) as a 16-bit greyscale PNG, through a temporary file."""
    import struct
    import zlib
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        rows += struct.pack(">%dH" % width, *values[y * width:(y + 1) * width])

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    data = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 16, 0, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))
    with open(path + ".tmp", "wb") as f:
        f.write(data)
    _avgen_os.replace(path + ".tmp", path)


def avgen_export_heightfield(node, asset, size=1024, layer="height"):
    """Write a Heightfield SOP's `height` layer as the engine's terrain height: art/out/<asset>.height.png, a 16-bit
    greyscale PNG, row 0 at -Z and column 0 at -X, black the lowest height and white the highest. `size` is the
    long side in pixels (16 to 2048); the other side keeps the heightfield's proportion. Returns a dict: `image`
    (relative to the project), `resolution`, `size` (metres, [x, z]), `center` ([x, z]; keep it at [0, 0]),
    `heightRange`, `baseHeight` (the height of black), `imageHeight` (metres from black to white), `warnings` and `patch`:
    the keys for the terrain node's `world` block, which the engine agent sets."""
    geo = _avgen_sop(node).geometry()
    vol = None
    for prim in geo.prims():
        if isinstance(prim, hou.Volume) and prim.attribValue("name") == layer:
            vol = prim
            break
    if vol is None:
        raise ValueError("%r has no heightfield layer %r: use the output of a Heightfield node (its layers are `height` "
                         "and `mask`)" % (node, layer))
    size = max(16, min(int(size), AVGEN_MAX_HEIGHTFIELD_SIZE))
    bb = vol.boundingBox()
    lo, hi = bb.minvec(), bb.maxvec()
    sx, sz = hi[0] - lo[0], hi[2] - lo[2]
    if sx <= 0 or sz <= 0:
        raise ValueError("%r: the heightfield has no extent in x and z" % (node,))
    res = vol.resolution()
    # `bb` runs between the first and last voxel centres, so the heightfield's own extent is one voxel more: pixel
    # corners sit on that extent, and a position within half a voxel of the edge reads the edge voxel.
    vx, vz = sx / max(res[0] - 1, 1), sz / max(res[1] - 1, 1)
    ex, ez = sx + vx, sz + vz
    x0, z0 = lo[0] - 0.5 * vx, lo[2] - 0.5 * vz
    if ex >= ez:
        w, h = size, max(2, int(round(size * ez / ex)))
    else:
        w, h = max(2, int(round(size * ex / ez))), size
    y = bb.center()[1]
    sample = vol.sample
    heights = []
    for j in range(h):
        z = min(max(z0 + ez * j / (h - 1), lo[2]), hi[2])
        for i in range(w):
            x = min(max(x0 + ex * i / (w - 1), lo[0]), hi[0])
            heights.append(sample(hou.Vector3(x, y, z)))
    hmin, hmax = min(heights), max(heights)
    sx, sz = ex, ez
    span = max(hmax - hmin, 1e-3)
    values = [int(round((v - hmin) / span * 65535.0)) for v in heights]
    path = _avgen_os.path.join(AVGEN_OUT, asset + ".height.png")
    _avgen_png16(path, w, h, values)
    _avgen_handoff(asset, [path], "heightfield %gx%g m, heights %g to %g m" % (sx, sz, hmin, hmax))
    center = [x0 + ex / 2.0, z0 + ez / 2.0]
    warnings = []
    if abs(center[0]) > 0.5 or abs(center[1]) > 0.5:
        warnings.append("the heightfield is centred on (%g, %g), not the origin: the engine's terrain is centred on its "
                        "node, so move the heightfield (and anything scattered on it) to the origin in Houdini" %
                        (center[0], center[1]))
    rel = _avgen_rel(path)
    rnd = lambda v: round(float(v), 4)
    return {"image": rel, "resolution": [w, h], "size": [rnd(sx), rnd(sz)], "center": [rnd(center[0]), rnd(center[1])],
            "heightRange": [rnd(hmin), rnd(hmax)], "baseHeight": rnd(hmin), "imageHeight": rnd(span),
            "warnings": warnings,
            "patch": {"heightImage": rel, "imageHeight": rnd(span), "imageBlend": 1.0, "baseHeight": rnd(hmin),
                      "size": [rnd(sx), rnd(sz)]}}


# The zone rule as source text: the Python SOP that thins points runs this same text.
_AVGEN_ZONE_SOURCE = '''
import math as _m


def _seg_distance(x, z, a, b):
    ax, az, bx, bz = a[0], a[1], b[0], b[1]
    dx, dz = bx - ax, bz - az
    t = 0.0 if dx == 0 and dz == 0 else max(0.0, min(1.0, ((x - ax) * dx + (z - az) * dz) / (dx * dx + dz * dz)))
    return _m.hypot(x - (ax + t * dx), z - (az + t * dz))


def _zone_signed_distance(zone, x, z):
    # Metres from the zone's edge: negative inside, positive outside.
    if "circle" in zone:
        cx, cz, r = zone["circle"]
        return _m.hypot(x - cx, z - cz) - r
    if "polygon" in zone:
        poly = zone["polygon"]
        inside = False
        edge = 1e30
        for k in range(len(poly)):
            a, b = poly[k], poly[(k + 1) % len(poly)]
            edge = min(edge, _seg_distance(x, z, a, b))
            if (a[1] > z) != (b[1] > z) and x < (b[0] - a[0]) * (z - a[1]) / (b[1] - a[1]) + a[0]:
                inside = not inside
        return -edge if inside else edge
    if "path" in zone:
        pts = zone["path"]
        if len(pts) > 1:
            d = min(_seg_distance(x, z, pts[k], pts[k + 1]) for k in range(len(pts) - 1))
        else:
            d = _m.hypot(x - pts[0][0], z - pts[0][1])
        return d - 0.5 * float(zone.get("width", 2.0))
    raise ValueError("a zone needs one of circle [x, z, radius], polygon [[x, z], ...] or path [[x, z], ...] with a "
                     "width: got %r" % (sorted(zone),))


def avgen_zone_weight(zones, x, z):
    # The chance, 0 to 1, that a point at (x, z) is kept. A zone clears its area, or with "keep": true is the only
    # place points stay; "feather" (metres) thins the edge instead of cutting it. Several zones multiply.
    w = 1.0
    for zone in zones:
        d = _zone_signed_distance(zone, x, z)
        f = max(float(zone.get("feather", 0.0)), 0.0)
        if zone.get("keep"):
            k = 1.0 if d <= 0 else (0.0 if f <= 0 or d >= f else 1.0 - d / f)
        else:
            k = 0.0 if d <= 0 else (1.0 if f <= 0 or d >= f else d / f)
        w *= k * k * (3.0 - 2.0 * k)
    return w


def _zone_random(n, seed):
    v = (n * 2654435761 + seed * 40503 + 12345) & 0xFFFFFFFF
    v = ((v ^ (v >> 15)) * 2246822519) & 0xFFFFFFFF
    v = ((v ^ (v >> 13)) * 3266489917) & 0xFFFFFFFF
    return ((v ^ (v >> 16)) & 0xFFFFFFFF) / 4294967296.0
'''
exec(_AVGEN_ZONE_SOURCE, globals())


def avgen_zone_mask(node, zones, seed=1):
    """Thin a SOP's points by zones given as numbers (metres; x and z as in the engine's scene), after `node`: a new
    Python SOP that deletes each point with the chance the zones give it (see avgen_zone_weight) and keeps that weight
    in a float point attribute `zone`. Zones: {"circle": [x, z, radius]}, {"polygon": [[x, z], ...]},
    {"path": [[x, z], ...], "width": metres}, each optionally with "feather": metres and "keep": true. Returns the new
    node, to carry on from."""
    src = _avgen_sop(node)
    zones = [dict(z) for z in zones]
    for z in zones:
        _zone_signed_distance(z, 0.0, 0.0)  # a malformed zone fails here, not in a cook
    mask = src.parent().createNode("python", "avgen_zone_mask")
    mask.setInput(0, src)
    code = (_AVGEN_ZONE_SOURCE + "\nZONES = " + repr(zones) + "\nSEED = " + repr(int(seed)) + "\n"
            "geo = hou.pwd().geometry()\n"
            "geo.addAttrib(hou.attribType.Point, 'zone', 1.0)\n"
            "drop = []\n"
            "for pt in geo.points():\n"
            "    p = pt.position()\n"
            "    w = avgen_zone_weight(ZONES, p[0], p[2])\n"
            "    pt.setAttribValue('zone', w)\n"
            "    if _zone_random(pt.number(), SEED) >= w:\n"
            "        drop.append(pt)\n"
            "geo.deletePoints(drop)\n")
    mask.parm("python").set(code)
    mask.setDisplayFlag(True)
    mask.setRenderFlag(True)
    return mask


def avgen_scatter_attributes(node, variants=1, scale=(1.0, 1.0), yaw=True, seed=1):
    """Give a SOP's points what avgen_export_points reads, at random: an integer `variant` from 0 to variants - 1 (one
    model each), a `pscale` between scale[0] and scale[1], and with yaw a random turn about up in `orient`. Returns the new
    node (a Python SOP after `node`), to carry on from."""
    src = _avgen_sop(node)
    lo, hi = float(scale[0]), float(scale[1])
    mark = src.parent().createNode("python", "avgen_scatter_attributes")
    mark.setInput(0, src)
    code = (_AVGEN_ZONE_SOURCE + "\nVARIANTS = " + repr(max(int(variants), 1)) + "\nLO = " + repr(lo) + "\nHI = " +
            repr(hi) + "\nYAW = " + repr(bool(yaw)) + "\nSEED = " + repr(int(seed)) + "\n"
            "geo = hou.pwd().geometry()\n"
            "geo.addAttrib(hou.attribType.Point, 'variant', 0)\n"
            "geo.addAttrib(hou.attribType.Point, 'pscale', 1.0)\n"
            "geo.addAttrib(hou.attribType.Point, 'orient', (0.0, 0.0, 0.0, 1.0))\n"
            "for pt in geo.points():\n"
            "    n = pt.number()\n"
            "    pt.setAttribValue('variant', min(int(_zone_random(n, SEED * 3 + 1) * VARIANTS), VARIANTS - 1))\n"
            "    pt.setAttribValue('pscale', LO + (HI - LO) * _zone_random(n, SEED * 3 + 2))\n"
            "    if YAW:\n"
            "        a = _zone_random(n, SEED * 3 + 3) * 6.283185307179586\n"
            "        pt.setAttribValue('orient', (0.0, _m.sin(a / 2.0), 0.0, _m.cos(a / 2.0)))\n")
    mark.parm("python").set(code)
    mark.setDisplayFlag(True)
    mark.setRenderFlag(True)
    return mark


AVGEN_MAX_PIECES = 255


def _avgen_quat(r):
    """A rotation matrix (3 x 3, column vectors) as a unit quaternion [x, y, z, w]."""
    import numpy as _np
    t = r[0, 0] + r[1, 1] + r[2, 2]
    if t > 0.0:
        s = 2.0 * _np.sqrt(t + 1.0)
        q = [(r[2, 1] - r[1, 2]) / s, (r[0, 2] - r[2, 0]) / s, (r[1, 0] - r[0, 1]) / s, 0.25 * s]
    elif r[0, 0] > r[1, 1] and r[0, 0] > r[2, 2]:
        s = 2.0 * _np.sqrt(1.0 + r[0, 0] - r[1, 1] - r[2, 2])
        q = [0.25 * s, (r[0, 1] + r[1, 0]) / s, (r[0, 2] + r[2, 0]) / s, (r[2, 1] - r[1, 2]) / s]
    elif r[1, 1] > r[2, 2]:
        s = 2.0 * _np.sqrt(1.0 + r[1, 1] - r[0, 0] - r[2, 2])
        q = [(r[0, 1] + r[1, 0]) / s, 0.25 * s, (r[1, 2] + r[2, 1]) / s, (r[0, 2] - r[2, 0]) / s]
    else:
        s = 2.0 * _np.sqrt(1.0 + r[2, 2] - r[0, 0] - r[1, 1])
        q = [(r[0, 2] + r[2, 0]) / s, (r[1, 2] + r[2, 1]) / s, 0.25 * s, (r[1, 0] - r[0, 1]) / s]
    q = _np.array(q, dtype=float)
    q /= _np.linalg.norm(q)
    if q[3] < 0.0:
        q = -q
    return [float(v) for v in q]


def avgen_export_pieces(node, asset, frames, fps=None, name="name"):
    """Write rigid pieces that move (an RBD fracture, falling debris, tumbling blocks) for Blender to make a skinned
    GLB the engine plays: art/work/<asset>/<asset>_pieces.obj (the pieces at the first frame, a group per piece) and
    art/out/<asset>.motion.json (fps, each piece's name and pivot, and per frame each piece's move and turn from the
    first frame: [tx, ty, tz, qx, qy, qz, qw], metres, Y up). `node` gives unpacked polygons with a primitive attribute
    `name` per piece (unpack an RBD solver's packed output first, transferring `name`); each piece's movement is fitted
    from its points, so a piece must keep its points. At most 255 pieces. Returns the files written."""
    import numpy as _np
    sop = _avgen_sop(node)
    first, last = int(frames[0]), int(frames[1])
    if last <= first or last - first + 1 > 10000:
        raise ValueError("frames must be (first, last) with first < last and at most 10000 frames")
    rate = float(fps) if fps else float(hou.fps())

    def pieces_at(f):
        hou.setFrame(f)
        geo = sop.geometry()
        if any(isinstance(p, hou.PackedPrim) for p in geo.iterPrims()):
            raise ValueError("%r holds packed pieces: unpack them first (an Unpack SOP, transferring `%s`)" %
                             (node, name))
        attrib = geo.findPrimAttrib(name)
        if attrib is None:
            raise ValueError("%r has no primitive attribute %r naming the pieces" % (node, name))
        pts = _np.array(geo.pointFloatAttribValues("P"), dtype=_np.float64).reshape(-1, 3)
        by = {}
        for prim in geo.iterPrims():
            by.setdefault(str(prim.attribValue(attrib)), set()).update(v.point().number() for v in prim.vertices())
        return geo, pts, {k: sorted(v) for k, v in by.items()}

    geo0, pts0, groups0 = pieces_at(first)
    names = sorted(groups0)
    if not names:
        raise ValueError("%r has no pieces at frame %d" % (node, first))
    if len(names) > AVGEN_MAX_PIECES:
        raise ValueError("%d pieces; the engine plays at most %d in one model: fracture coarser, or split the pieces "
                         "into several models" % (len(names), AVGEN_MAX_PIECES))
    rest = {n: pts0[groups0[n]] for n in names}
    pivots = {n: rest[n].mean(axis=0) for n in names}
    # The pieces at rest, a primitive group per piece (OBJ groups), for Blender.
    out_geo = hou.Geometry()
    out_geo.merge(geo0)
    attrib = out_geo.findPrimAttrib(name)
    bone = {n: "piece_%d" % i for i, n in enumerate(names)}
    groups = {n: out_geo.createPrimGroup(bone[n]) for n in names}
    for prim in out_geo.iterPrims():
        groups[str(prim.attribValue(attrib))].add(prim)
    folder = _avgen_os.path.join(AVGEN_WORK, asset)
    _avgen_os.makedirs(folder, exist_ok=True)
    obj = _avgen_os.path.join(folder, asset + "_pieces.obj")
    out_geo.saveToFile(obj)
    tracks = []
    for f in range(first, last + 1):
        _geo, pts, groups_f = (geo0, pts0, groups0) if f == first else pieces_at(f)
        row = []
        for n in names:
            idx = groups_f.get(n)
            if idx is None or len(idx) != len(rest[n]):
                raise ValueError("piece %r has %s points at frame %d and %d at frame %d: a piece must keep its "
                                 "points (fit rigid pieces, not a sim that remeshes)" %
                                 (n, "no" if idx is None else len(idx), f, len(rest[n]), first))
            a = rest[n] - pivots[n]
            b = pts[idx]
            cb = b.mean(axis=0)
            h = a.T @ (b - cb)
            u, _s, vt = _np.linalg.svd(h)
            d = _np.sign(_np.linalg.det(vt.T @ u.T)) or 1.0
            r = vt.T @ _np.diag([1.0, 1.0, d]) @ u.T
            t = cb - pivots[n]
            row.append([round(float(v), 6) for v in t] + [round(v, 7) for v in _avgen_quat(r)])
        tracks.append(row)
    motion = {"asset": asset, "fps": rate, "frames": len(tracks), "firstFrame": first, "units": "metres", "upAxis": "Y",
              "obj": _avgen_rel(obj),
              "pieces": [{"name": n, "bone": bone[n], "pivot": [round(float(v), 6) for v in pivots[n]],
                          "points": int(len(rest[n]))} for n in names],
              "tracks": tracks}
    path = _avgen_os.path.join(AVGEN_OUT, asset + ".motion.json")
    with open(path, "w") as fh:
        _avgen_json.dump(motion, fh)
    _avgen_handoff(asset, [obj, path], "rigid pieces: avgen_import_pieces in Blender makes the skinned GLB")
    return [_avgen_rel(obj), _avgen_rel(path)]


def avgen_export_point_cache(node, asset, frames, fps=None):
    """Write a bending shape (a waving flag, cloth, a growth, any deforming mesh that keeps its points) for Blender to
    make morph targets the engine plays: art/work/<asset>/<asset>_rest.obj (the mesh at the first frame),
    art/work/<asset>/<asset>.points.bin (every frame's point positions, float32, frames x points x 3, metres, Y up) and
    art/out/<asset>.pointcache.json (fps, frames, points, the two files). The topology must not change: every frame
    has the first frame's points and polygons (a sim that remeshes is refused, naming the frame). Unpack packed
    geometry first. Returns the files written."""
    import numpy as _np
    sop = _avgen_sop(node)
    first, last = int(frames[0]), int(frames[1])
    if last <= first or last - first + 1 > 10000:
        raise ValueError("frames must be (first, last) with first < last and at most 10000 frames")
    rate = float(fps) if fps else float(hou.fps())

    def shape_at(f):
        hou.setFrame(f)
        geo = sop.geometry()
        if geo is None:
            raise ValueError("%r does not cook at frame %d" % (node, f))
        if any(isinstance(p, hou.PackedPrim) for p in geo.iterPrims()):
            raise ValueError("%r holds packed geometry: unpack it first (an Unpack SOP)" % (node,))
        pts = _np.array(geo.pointFloatAttribValues("P"), dtype=_np.float32).reshape(-1, 3)
        topo = [tuple(v.point().number() for v in prim.vertices()) for prim in geo.iterPrims()]
        return geo, pts, topo

    geo0, pts0, topo0 = shape_at(first)
    if len(pts0) == 0 or not topo0:
        raise ValueError("%r has no polygons at frame %d" % (node, first))
    count = last - first + 1
    if count * len(pts0) * 12 > 512 * 1024 * 1024:
        raise ValueError("%d frames of %d points is more than 512 MB: cache fewer frames or a coarser mesh" %
                         (count, len(pts0)))
    folder = _avgen_os.path.join(AVGEN_WORK, asset)
    _avgen_os.makedirs(folder, exist_ok=True)
    obj = _avgen_os.path.join(folder, asset + "_rest.obj")
    rest = hou.Geometry()
    rest.merge(geo0)
    rest.saveToFile(obj)
    cache = _np.empty((count, len(pts0), 3), dtype=_np.float32)
    cache[0] = pts0
    for k in range(1, count):
        _geo, pts, topo = shape_at(first + k)
        if len(pts) != len(pts0) or topo != topo0:
            raise ValueError("frame %d has %d points and %d polygons where frame %d has %d and %d (or they are joined "
                             "differently): a point cache needs fixed topology (deform the mesh, do not remesh it)" %
                             (first + k, len(pts), len(topo), first, len(pts0), len(topo0)))
        cache[k] = pts
    if not _np.all(_np.isfinite(cache)):
        raise ValueError("%r produced a non-finite point position" % (node,))
    binary = _avgen_os.path.join(folder, asset + ".points.bin")
    cache.astype("<f4").tofile(binary)
    moved = float(_np.max(_np.linalg.norm(cache - cache[0], axis=2)))
    header = {"asset": asset, "fps": rate, "frames": count, "firstFrame": first, "points": int(len(pts0)),
              "polygons": len(topo0), "units": "metres", "upAxis": "Y", "obj": _avgen_rel(obj),
              "points_bin": _avgen_rel(binary), "layout": "float32 little-endian, frames x points x 3",
              "largestMove": round(moved, 6)}
    path = _avgen_os.path.join(AVGEN_OUT, asset + ".pointcache.json")
    with open(path, "w") as fh:
        _avgen_json.dump(header, fh, indent=2)
    _avgen_handoff(asset, [obj, binary, path],
                   "a point cache: avgen_import_point_cache in Blender makes the GLB with morph targets")
    return [_avgen_rel(obj), _avgen_rel(binary), _avgen_rel(path)]


def avgen_preview(node, asset, size=1024, samples=16):
    """A small Karma CPU render of a SOP into art/preview/<asset>_houdini.png, framed on its bounds, lit by a key light
    and an environment light. Watermarked on an Apprentice licence. Returns the path relative to the project."""
    sop = _avgen_sop(node)
    size = max(64, min(int(size), 1280))
    bb = sop.geometry().boundingBox()
    c = bb.center()
    r = max(bb.sizevec().length() * 0.5, 1e-3)
    obj = hou.node("/obj")
    cam = obj.createNode("cam", "avgen_cam_" + asset)
    cam.parmTuple("t").set((c[0], c[1] + 0.45 * r, c[2] + 2.8 * r))
    cam.parmTuple("r").set((-_avgen_math.degrees(_avgen_math.atan2(0.45, 2.8)), 0, 0))
    cam.parm("resx").set(size)
    cam.parm("resy").set(size)
    key = obj.createNode("hlight", "avgen_key_" + asset)
    key.parmTuple("t").set((c[0] + 2.5 * r, c[1] + 3.0 * r, c[2] + 2.5 * r))
    env = obj.createNode("envlight", "avgen_env_" + asset)
    if env.parm("light_intensity") is not None:
        env.parm("light_intensity").set(0.6)
    rop = hou.node("/out").createNode("karma", "avgen_karma_" + asset)
    path = _avgen_os.path.join(AVGEN_PREVIEW, asset + "_houdini.png")
    for name, value in (("engine", "cpu"), ("camera", cam.path()), ("resolutionx", size), ("resolutiony", size),
                        ("samplesperpixel", int(samples)), ("picture", path)):
        if rop.parm(name) is not None:
            rop.parm(name).set(value)
    rop.render()
    for n in (rop, env, key, cam):
        n.destroy()
    return _avgen_rel(path)


# The script's globals: one dict for the whole session, so what one call defines the next can use.
_avgen_globals = {
    "__name__": "__main__",
    "hou": hou,
    "AVGEN_CAPABILITIES": AVGEN_CAPABILITIES,
    "avgen_export_obj": avgen_export_obj,
    "avgen_export_glb": avgen_export_glb,
    "avgen_export_points": avgen_export_points,
    "avgen_export_volume": avgen_export_volume,
    "avgen_export_heightfield": avgen_export_heightfield,
    "avgen_zone_mask": avgen_zone_mask,
    "avgen_zone_weight": avgen_zone_weight,
    "avgen_scatter_attributes": avgen_scatter_attributes,
    "avgen_export_pieces": avgen_export_pieces,
    "avgen_export_point_cache": avgen_export_point_cache,
    "avgen_preview": avgen_preview,
}
# The scene file this licence writes: Apprentice and Education save .hipnc, Indie .hiplc, the rest .hip.
if _avgen_apprentice or _avgen_licence.startswith("edu"):
    _avgen_hip_ext = ".hipnc"
elif _avgen_licence.startswith("indie"):
    _avgen_hip_ext = ".hiplc"
else:
    _avgen_hip_ext = ".hip"


def _avgen_node_errors(node):
    try:
        return [str(e) for e in node.errors()], [str(w) for w in node.warnings()]
    except BaseException:
        return [], []


def _avgen_failing_nodes(tb):
    # The nodes a failed cook points at: the ones the script held in the frames of its traceback, else any node that
    # now reports an error. Houdini's OperationFailed names no node itself.
    found = []
    while tb is not None:
        for value in list(tb.tb_frame.f_locals.values()) + list(tb.tb_frame.f_globals.values()):
            if isinstance(value, hou.Node) and value not in found:
                found.append(value)
        tb = tb.tb_next
    bad = [n for n in found if _avgen_node_errors(n)[0]]
    if not bad:
        try:
            bad = [n for n in hou.node("/").allSubChildren() if _avgen_node_errors(n)[0]]
        except BaseException:
            bad = []
    return bad[:4]


def _avgen_describe_failure(exc):
    # What a Houdini failure adds to its traceback: each failing node's path, errors and warnings, and the first
    # input upstream that errors too (often the real cause).
    if not isinstance(exc, (hou.OperationFailed, hou.Error)):
        return ""
    lines = []
    for node in _avgen_failing_nodes(exc.__traceback__):
        errors, warnings = _avgen_node_errors(node)
        lines.append("Node " + node.path() + " errors: " + "; ".join(errors or ["(none)"]))
        if warnings:
            lines.append("Node " + node.path() + " warnings: " + "; ".join(warnings))
        try:
            ups = [n for n in node.inputAncestors() if _avgen_node_errors(n)[0]]
        except BaseException:
            ups = []
        if ups:
            up_errors, _ = _avgen_node_errors(ups[0])
            lines.append("Upstream " + ups[0].path() + " errors: " + "; ".join(up_errors))
    return "\n".join(lines)


def _avgen_serve():
    _avgen_folders(_avgen_req["art"])
    _avgen_globals.update({"AVGEN_ART": AVGEN_ART, "AVGEN_OUT": AVGEN_OUT, "AVGEN_PREVIEW": AVGEN_PREVIEW,
                           "AVGEN_WORK": AVGEN_WORK, "AVGEN_SCRATCH": AVGEN_SCRATCH, "AVGEN_SRC": AVGEN_SRC, "result": None})
    try:
        if _avgen_req.get("hip"):
            hou.hipFile.load(_avgen_req["hip"], suppress_save_prompt=True, ignore_load_warnings=True)
        code = open(_avgen_req["code"]).read()
        exec(compile(code, "<houdini.run>", "exec"), _avgen_globals)
    except BaseException:
        _avgen_exc = _avgen_sys.exc_info()[1]
        try:
            _avgen_detail = _avgen_describe_failure(_avgen_exc)
        except BaseException:
            _avgen_detail = ""
        _avgen_write({"ok": False, "stage": "script",
                      "error": _avgen_tb.format_exc(limit=-8) + ("\n" + _avgen_detail if _avgen_detail else ""),
                      "capabilities": AVGEN_CAPABILITIES, "version": _avgen_version})
        return
    done = {"ok": True, "result": _avgen_globals.get("result"), "capabilities": AVGEN_CAPABILITIES,
            "version": _avgen_version}
    # The finished scene, kept as the asset's editable source (Studio moves it into art/src/houdini).
    if _avgen_req.get("saveHip"):
        try:
            hip = _avgen_req["saveHip"] + _avgen_hip_ext
            hou.hipFile.save(file_name=hip, save_to_recent_files=False)
            done["hipSaved"] = hip
        except BaseException:
            done["hipError"] = _avgen_tb.format_exc(limit=-2)
    _avgen_write(done)


# Requests come on descriptor 3, which nothing the script starts inherits (stdin is /dev/null).
_avgen_os.set_inheritable(3, False)
_avgen_requests = _avgen_os.fdopen(3, "r")
while True:
    _avgen_line = _avgen_requests.readline()
    if not _avgen_line:
        break
    try:
        _avgen_req = _avgen_json.load(open(_avgen_line.strip()))
    except BaseException:
        print("AV Gen: unreadable request " + _avgen_line.strip())
        continue
    _avgen_serve()
)AVGENPY";
    return source;
}

// ---- the docs ---------------------------------------------------------------------------------------------------------

const std::vector<std::string>& HoudiniDocs::sections() {
    static const std::vector<std::string> s{"hom", "nodes", "vex", "io"};
    return s;
}

Result<void> HoudiniDocs::load() {
    // Under mutex_.
    if (loaded_) {
        return {};
    }
    std::size_t found = 0;
    for (const std::string& section : sections()) {
        const fs::path zip = dir_ / (section + ".zip");
        std::error_code ec;
        if (!fs::is_regular_file(zip, ec)) {
            continue;
        }
        ++found;
        struct archive* a = archive_read_new();
        archive_read_support_filter_none(a);
        archive_read_support_format_zip(a);
        if (archive_read_open_filename(a, zip.c_str(), 1 << 16) != 0) {
            archive_read_free(a);
            continue;
        }
        struct archive_entry* entry = nullptr;
        while (archive_read_next_header(a, &entry) == 0) {
            const char* raw = archive_entry_pathname(entry);
            const std::string name = raw != nullptr ? raw : "";
            const std::int64_t size = archive_entry_size(entry);
            if ((archive_entry_filetype(entry) & S_IFMT) != S_IFREG || name.size() < 5 ||
                name.compare(name.size() - 4, 4, ".txt") != 0 || size <= 0 || size > (4 << 20)) {
                archive_read_data_skip(a);
                continue;
            }
            std::string text(static_cast<std::size_t>(size), '\0');
            std::size_t got = 0;
            while (got < text.size()) {
                const ssize_t n = archive_read_data(a, text.data() + got, text.size() - got);
                if (n <= 0) {
                    break;
                }
                got += static_cast<std::size_t>(n);
            }
            text.resize(got);
            Page p;
            p.path = section + "/" + name.substr(0, name.size() - 4);
            std::istringstream lines(text);
            std::string line;
            while (std::getline(lines, line)) {
                if (p.title.empty() && line.size() > 4 && line.rfind("= ", 0) == 0) {
                    p.title = line.substr(2, line.find(" =", 2) == std::string::npos ? std::string::npos : line.find(" =", 2) - 2);
                } else if (p.summary.empty() && line.rfind("\"\"\"", 0) == 0) {
                    p.summary = line.substr(3, line.rfind("\"\"\"") > 3 ? line.rfind("\"\"\"") - 3 : std::string::npos);
                }
                if (!p.title.empty() && !p.summary.empty()) {
                    break;
                }
            }
            p.text = std::move(text);
            p.lower = p.path + "\n" + p.title + "\n" + p.text;
            std::transform(p.lower.begin(), p.lower.end(), p.lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            byPath_[p.path] = pages_.size();
            pages_.push_back(std::move(p));
        }
        archive_read_free(a);
    }
    if (found == 0) {
        return fail("Houdini's help was not found in '{}'", dir_.string());
    }
    loaded_ = true;
    return {};
}

Result<json> HoudiniDocs::search(const std::string& query, const std::string& section, int maxResults) {
    const std::lock_guard lock(mutex_);
    if (auto l = load(); !l) {
        return std::unexpected(l.error());
    }
    std::vector<std::string> words;
    {
        std::string w;
        for (const char c : query + " ") {
            const auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u) || c == '_' || c == '.') {
                w += static_cast<char>(std::tolower(u));
            } else if (!w.empty()) {
                words.push_back(w);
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
        std::string lowerTitle = p.title;
        std::transform(lowerTitle.begin(), lowerTitle.end(), lowerTitle.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const std::string& w : words) {
            std::size_t count = 0;
            for (std::size_t at = p.lower.find(w); at != std::string::npos && count < 20; at = p.lower.find(w, at + w.size())) {
                ++count;
            }
            if (count == 0) {
                all = false;
                continue;
            }
            score += static_cast<double>(std::min<std::size_t>(count, 20));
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
        const std::size_t at = p.lower.find(words.front());
        if (at != std::string::npos) {
            const std::size_t header = p.path.size() + p.title.size() + 2;
            const std::size_t textAt = at > header ? at - header : 0;
            const std::size_t from = textAt > 120 ? textAt - 120 : 0;
            snippet = p.text.substr(from, 300);
        }
        out.push_back(json{{"page", p.path}, {"title", p.title}, {"summary", p.summary}, {"snippet", snippet}});
    }
    return json{{"results", out}, {"total", hits.size()}};
}

Result<json> HoudiniDocs::page(const std::string& path, std::size_t offset) {
    const std::lock_guard lock(mutex_);
    if (auto l = load(); !l) {
        return std::unexpected(l.error());
    }
    std::string key = path;
    if (key.size() > 4 && key.compare(key.size() - 4, 4, ".txt") == 0) {
        key.resize(key.size() - 4);
    }
    const auto it = byPath_.find(key);
    if (it == byPath_.end()) {
        return fail("there is no help page '{}': find one with houdini.search_docs", path);
    }
    const Page& p = pages_[it->second];
    const std::size_t from = std::min(offset, p.text.size());
    const std::string part = p.text.substr(from, kPageCap);
    const std::size_t next = from + part.size();
    return json{{"page", p.path}, {"title", p.title}, {"text", part},
                {"nextOffset", next < p.text.size() ? json(next) : json(nullptr)}};
}

// ---- the lane ---------------------------------------------------------------------------------------------------------

HoudiniLane::~HoudiniLane() { stop(); }

void HoudiniLane::configure(HoudiniConfig config) {
    {
        const std::lock_guard lock(mutex_);
        if (config == config_) {
            return;
        }
    }
    stop();
    const std::lock_guard lock(mutex_);
    stopping_.store(false);
    config_ = std::move(config);
    licence_ = Licence::Unknown;
    licenceProblem_.clear();
    capabilities_ = json{{"licence", "unknown"}};
    version_.clear();
    const fs::path help = config_.helpDir.empty() && !config_.hython.empty() ? houdiniHelpDir(config_.hython) : config_.helpDir;
    docs_ = std::make_unique<HoudiniDocs>(help);
    if (config_.probeLicence && executable(config_.hython) && artSandboxSupported() && !config_.home.empty() &&
        !config_.tempParent.empty()) {
        if (auto s = ensureScratchLocked(); s) {
            probe_ = std::thread([this, c = config_, s = scratch_, k = control_] { probe(c, s, k); });
        }
    }
    watchdog_ = std::thread([this] { watch(); });
}

// Ends a session nobody has called for `idleTimeout`, so its licence seat and memory come back.
void HoudiniLane::watch() {
    std::unique_lock lock(mutex_);
    while (!stopping_.load()) {
        if (session_.pid > 0 && !session_.busy) {
            const auto idle = std::chrono::steady_clock::now() - session_.lastUsed;
            if (idle >= config_.idleTimeout) {
                log::info("ai: Houdini: the session had no call for {} s; ending it",
                          std::chrono::duration_cast<std::chrono::seconds>(config_.idleTimeout).count());
                endSessionLocked();
                continue;
            }
            wake_.wait_for(lock, config_.idleTimeout - idle);
        } else {
            wake_.wait(lock);
        }
    }
}

void HoudiniLane::endSessionLocked() {
    if (session_.pid > 0) {
        {
            const std::lock_guard handle(handleMutex_);
            (void)::killpg(session_.pid, SIGKILL);
            if (running_ == session_.pid) {
                running_ = -1;
                runningMark_.clear();
            }
        }
        int status = 0;
        while (::waitpid(session_.pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    // What left the group, whether Houdini was killed here or had died.
    if (!stopRunProcesses(RunProcesses{.mark = session_.mark})) {
        log::warn("ai: Houdini: a process its session started could not be stopped");
    }
    if (session_.input >= 0) {
        ::close(session_.input);
    }
    session_ = Session{};
}

void HoudiniLane::endSession() {
    const std::lock_guard lock(mutex_);
    if (session_.busy) {
        // A call is running in it: kill it; the call reaps it and says the scene is gone.
        const std::lock_guard handle(handleMutex_);
        if (session_.pid > 0) {
            (void)::killpg(session_.pid, SIGKILL);
        }
        return;
    }
    endSessionLocked();
}

pid_t HoudiniLane::sessionPid() const {
    const std::lock_guard lock(mutex_);
    return session_.pid;
}

HoudiniConfig HoudiniLane::config() const {
    const std::lock_guard lock(mutex_);
    return config_;
}

AppStatus HoudiniLane::status() const {
    const std::lock_guard lock(mutex_);
    AppStatus s;
    s.app = "houdini";
    s.title = "Houdini";
    s.version = version_;
    s.capabilities = capabilities_;
    s.installed = executable(config_.hython);
    s.licencePorts = {kLicencePort};
    if (config_.hython.empty()) {
        s.reason = "Houdini was not found: install it from sidefx.com";
    } else if (!s.installed) {
        s.reason = fmt::format("Houdini's hython at '{}' is not an executable file", config_.hython.string());
    } else if (!artSandboxSupported()) {
        s.reason = "Houdini needs the macOS sandbox (sandbox-exec), which this machine does not have";
    } else if (config_.home.empty() || config_.tempParent.empty()) {
        s.reason = "Houdini has no home or temporary folder to sandbox";
    } else if (licence_ == Licence::None) {
        s.reason = licenceProblem_;
    }
    s.available = s.reason.empty();
    return s;
}

std::filesystem::path HoudiniLane::scratch() const {
    const std::lock_guard lock(mutex_);
    return scratch_;
}

std::filesystem::path HoudiniLane::controlFolder() const {
    const std::lock_guard lock(mutex_);
    return control_;
}

void HoudiniLane::waitForProbe() {
    std::thread t;
    {
        const std::lock_guard lock(mutex_);
        t.swap(probe_);
    }
    if (t.joinable()) {
        t.join();
    }
}

bool HoudiniLane::cancelRunning() {
    stops_.stop(); // before the kill, so whoever sees the process die sees why
    bool was = false;
    std::string marks[2];
    {
        const std::lock_guard lock(handleMutex_);
        was = running_ > 0;
        if (running_ > 0) {
            (void)::killpg(running_, SIGKILL);
            marks[0] = runningMark_;
        }
        if (probing_ > 0) {
            (void)::killpg(probing_, SIGKILL);
            marks[1] = probingMark_;
        }
    }
    // What left the group. A short look, as this may be the main thread: the run's own thread takes the time it needs.
    for (const std::string& mark : marks) {
        (void)stopRunProcesses(RunProcesses{.mark = mark}, std::chrono::milliseconds{100});
    }
    return was;
}

void HoudiniLane::stop() {
    stopping_.store(true);
    (void)cancelRunning();
    waitForProbe();
    {
        const std::lock_guard lock(mutex_);
        wake_.notify_all();
    }
    if (watchdog_.joinable()) {
        watchdog_.join();
    }
    const std::lock_guard lock(mutex_);
    endSessionLocked();
    if (!scratch_.empty()) {
        std::error_code ec;
        fs::remove_all(scratch_, ec);
        scratch_.clear();
    }
    if (!control_.empty()) {
        std::error_code ec;
        fs::remove_all(control_, ec);
        control_.clear();
    }
}

Result<void> HoudiniLane::ensureScratchLocked() {
    std::error_code ec;
    if (!scratch_.empty() && !control_.empty() && isRealFolder(scratch_) && isRealFolder(control_)) {
        return {};
    }
    const int n = gScratchCounter.fetch_add(1);
    const fs::path dir = config_.tempParent / fmt::format("avgen-houdini-{}-{}", ::getpid(), n);
    // ADR-3194: Studio's own files beside it, in a folder no run may write. Its name does not begin with the scratch
    // folder's, so no rule for one can match the other.
    const fs::path ctl = config_.tempParent / fmt::format("avgen-houctl-{}-{}", ::getpid(), n);
    for (const fs::path& d : {dir, ctl}) {
        fs::remove_all(d, ec);
        if (::mkdir(d.c_str(), 0700) != 0) {
            return fail("cannot make Houdini's folder '{}': {}", d.string(), std::strerror(errno));
        }
    }
    scratch_ = resolvedPath(dir);
    control_ = resolvedPath(ctl);
    for (const char* sub : {"home", "tmp", "prefs", "probe/art"}) {
        fs::create_directories(scratch_ / sub, ec);
    }
    if (auto w = writePrivate(control_ / "runner.py", houdiniRunnerSource()); !w) {
        return std::unexpected(w.error());
    }
    return {};
}

namespace {

// The sandbox of one Houdini run: the art lane's, plus the licence server's port, no GPU, the shell, and the person's
// Houdini preferences and hserver's folder never opened.
Result<std::string> houdiniProfile(const HoudiniConfig& c, const fs::path& scratch, const fs::path& control,
                                   const fs::path& project, const std::string& mark) {
    const fs::path root = houdiniInstallRoot(c.hython);
    const fs::path bin = resolvedPath(c.hython).parent_path();
    ArtSandbox box;
    box.home = c.home;
    box.project = project;
    box.art = project / "art";
    box.scratch = scratch;
    box.readRoots = {root, control};
    box.names = {c.hython};
    box.runMark = mark;
    // Only these run: hython (and the interpreter it is), husk for Karma previews, and the shell the Karma ROP starts husk
    // with (macOS's /bin/sh runs /bin/bash). Not the GUI applications, the licence tools or hserver.
    for (const char* name : {"hython", "hython3.13", "husk"}) {
        std::error_code ec;
        if (fs::is_regular_file(bin / name, ec)) {
            box.executables.push_back(bin / name);
        }
    }
    box.executables.push_back(resolvedPath(c.hython));
    box.executables.push_back("/bin/sh");
    box.executables.push_back("/bin/bash");
    box.localTcpPorts = {kLicencePort};
    box.denyGpu = true;
    box.neverOpen = {c.home / "Library" / "Preferences" / "houdini", fs::path("/tmp/houdini_temp")};
    return artSandboxProfile(box);
}

} // namespace

Result<fs::path> HoudiniLane::profileFor(const fs::path& project, const std::string& mark) {
    // Under mutex_.
    auto text = houdiniProfile(config_, scratch_, control_, project, mark);
    if (!text) {
        return std::unexpected(text.error());
    }
    const fs::path path = control_ / "sandbox.sb";
    if (auto w = writePrivate(path, *text); !w) {
        return std::unexpected(w.error());
    }
    return path;
}

void HoudiniLane::learnFromResult(const json& result) {
    // Under mutex_.
    if (result.contains("capabilities") && result["capabilities"].is_object()) {
        capabilities_ = result["capabilities"];
        licence_ = Licence::Licensed;
        licenceProblem_.clear();
    }
    if (result.contains("version") && result["version"].is_string()) {
        version_ = result["version"].get<std::string>();
    }
}

void HoudiniLane::probe(HoudiniConfig config, fs::path scratch, fs::path control) {
    const fs::path project = scratch / "probe";
    const std::string mark = newRunMark();
    auto text = houdiniProfile(config, scratch, control, project, mark);
    if (!text) {
        log::warn("ai: Houdini: no sandbox for the licence check: {}", text.error().message);
        return;
    }
    const fs::path profile = control / "probe.sb";
    const fs::path request = control / "probe.json";
    const auto answer = openRunFolder(project);
    if (!answer) {
        return;
    }
    if (!writePrivate(profile, *text) ||
        !writePrivate(request, json{{"mode", "probe"}, {"result", (project / "result.json").string()}, {"art", (project / "art").string()},
                                    {"code", ""}}
                                   .dump())) {
        return;
    }
    if (stopping_.load()) {
        return;
    }
    const ProcessEnd end = runGroup(sandboxedArgv(profile, {config.hython.string(), (control / "runner.py").string(),
                                                            request.string()}),
                                    houdiniEnvironment(scratch, config.hython, 2), project / "art",
                                    control / "probe.log", config.probeTimeout, [this] { return stopping_.load(); }, mark,
                                    probing_, probingMark_, handleMutex_);
    const std::string output = readRunLog(control / "probe.log", 0, kOutputCap);
    const json doc = readAnswer(*answer);
    const std::lock_guard lock(mutex_);
    if (doc.is_object() && doc.value("ok", false)) {
        learnFromResult(doc);
        log::info("ai: Houdini {} found; licence {}", version_, capabilities_.value("licence", "?"));
    } else if (output.find(kNoLicence) != std::string::npos) {
        licence_ = Licence::None;
        licenceProblem_ = "Houdini is not licensed on this machine: sign in with the Houdini Launcher";
        log::info("ai: Houdini is installed but not licensed; the art agent will not use it");
    } else if (end.how == ProcessEnd::How::Exited) {
        log::warn("ai: Houdini's licence check ended without an answer (exit {}): {}", end.exitCode, tidyLog(output));
    }
}

api::CallResult HoudiniLane::call(const std::string& tool, const json& arguments, const fs::path& project,
                                  const std::function<bool()>& asked, const std::string& owner) {
    const std::function<bool()> cancelled = stops_.during(asked);
    if (const AppStatus s = status(); !s.available) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable, s.reason,
                                                  "make the asset with another application (Blender) instead", nullptr});
    }
    if (tool == "houdini.search_docs" || tool == "houdini.read_doc") {
        HoudiniDocs* docs = nullptr;
        {
            const std::lock_guard lock(mutex_);
            docs = docs_.get();
        }
        if (docs == nullptr) {
            return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable, "Houdini's help is not available", "", nullptr});
        }
        Result<json> r = tool == "houdini.search_docs"
                             ? docs->search(arguments.at("query").get<std::string>(), arguments.value("section", std::string{}),
                                            arguments.value("maxResults", 10))
                             : docs->page(arguments.at("page").get<std::string>(),
                                          arguments.value("offset", static_cast<std::size_t>(0)));
        if (!r) {
            return api::CallResult::refused(ToolError{ToolErrorCode::NotFound, r.error().message, "", nullptr});
        }
        api::CallResult out;
        out.result = std::move(*r);
        out.summary = tool == "houdini.search_docs"
                          ? fmt::format("{} help page(s) found", out.result.value("total", 0))
                          : fmt::format("Read '{}'", out.result.value("page", std::string{}));
        return out;
    }
    if (tool == "houdini.run") {
        if (project.empty()) {
            return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio",
                                                      "the person must open or create a project first", nullptr});
        }
        if (projectFolderGone(project)) {
            return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, projectGoneMessage(project), "", nullptr});
        }
        return run(arguments, project, cancelled, owner);
    }
    return api::CallResult::refused(ToolError{ToolErrorCode::NotFound, fmt::format("'{}' is not a Houdini tool", tool), "", nullptr});
}

api::CallResult HoudiniLane::run(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled,
                                 const std::string& owner) {
    std::unique_lock lock(mutex_);
    if (auto s = ensureScratchLocked(); !s) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable, s.error().message, "", nullptr});
    }
    const fs::path realProject = resolvedPath(project);
    std::error_code ec;
    for (const char* sub : {"art", "art/out", "art/preview", "art/work", "art/src/houdini"}) {
        fs::create_directories(realProject / sub, ec);
    }
    // An optional .hip* to open first, inside the project.
    fs::path hip;
    if (arguments.contains("hipFile")) {
        const fs::path given{arguments.at("hipFile").get<std::string>()};
        hip = resolvedPath(given.is_absolute() ? given : realProject / given);
        const std::string ext = hip.extension().string();
        if (!inside(hip, realProject) || (ext != ".hip" && ext != ".hipnc" && ext != ".hiplc") ||
            !fs::is_regular_file(hip, ec)) {
            return api::CallResult::refused(ToolError{ToolErrorCode::InvalidArguments,
                                                      fmt::format("'{}' is not a Houdini file in the project", given.string()),
                                                      "name a .hip, .hipnc or .hiplc file under art/src/houdini", nullptr});
        }
    }
    const std::string code = arguments.at("code").get<std::string>();
    std::string asset;
    if (arguments.contains("asset")) {
        asset = arguments.at("asset").get<std::string>();
        if (!plainAssetName(asset)) {
            return api::CallResult::refused(ToolError{ToolErrorCode::InvalidArguments,
                                                      fmt::format("'{}' is not a plain asset name", asset),
                                                      "letters, digits, - and _ only", nullptr});
        }
    }
    // Studio's files for this call, which it reads and cannot write, and a new folder for what it writes back, held open: a
    // script that swaps it for a link changes nothing Studio reads.
    const fs::path job = control_ / "jobs" / std::to_string(++jobs_);
    fs::create_directories(job, ec);
    auto answer = makeRunFolder(scratch_);
    if (!answer) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal, answer.error().message, "", nullptr});
    }
    const json request{{"code", (job / "code.py").string()},
                       {"result", (answer->path / "result.json").string()},
                       {"art", (realProject / "art").string()},
                       {"hip", hip.empty() ? json(nullptr) : json(hip.string())},
                       {"saveHip", (answer->path / "scene").string()}};
    if (auto w = writePrivate(job / "code.py", code); !w) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal, w.error().message, "", nullptr});
    }
    if (auto w = writePrivate(job / "request.json", request.dump()); !w) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal, w.error().message, "", nullptr});
    }
    std::chrono::milliseconds timeout = config_.callTimeout;
    if (arguments.contains("timeoutSeconds")) {
        timeout = std::min(config_.maxCallTimeout,
                           std::chrono::milliseconds{static_cast<std::int64_t>(arguments.at("timeoutSeconds").get<double>() * 1000.0)});
    }
    // The session (ADR-3122): this delegation's Houdini, else a new one. Another delegation's, a different project's,
    // one that died, or `fresh`: a new process.
    if (session_.pid > 0) {
        int status = 0;
        if (::waitpid(session_.pid, &status, WNOHANG) == session_.pid) {
            session_.pid = -1; // reaped: died while idle
            endSessionLocked();
        }
    }
    const bool fresh = arguments.value("fresh", false);
    if (session_.pid > 0 && (fresh || session_.owner != owner || session_.project != realProject)) {
        endSessionLocked();
    }
    bool started = false;
    if (session_.pid < 0) {
        const std::string mark = newRunMark();
        auto profile = profileFor(realProject, mark);
        if (!profile) {
            return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                      "Houdini's sandbox: " + profile.error().message, "", nullptr});
        }
        const std::vector<std::string> argv =
            sandboxedArgv(*profile, {config_.hython.string(), (control_ / "runner.py").string(), "--serve"});
        const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
        const std::vector<std::string> env = houdiniEnvironment(scratch_, config_.hython, static_cast<int>(cores) - 2);
        const fs::path sessionLog = control_ / fmt::format("session-{}.log", ++sessions_);
        auto spawned = spawnServing(argv, env, realProject / "art", sessionLog);
        if (!spawned) {
            return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                      "Houdini could not be started: " + spawned.error().message, "",
                                                      nullptr});
        }
        session_.pid = spawned->pid;
        session_.mark = mark;
        session_.input = spawned->input;
        session_.owner = owner;
        session_.project = realProject;
        session_.log = sessionLog;
        session_.calls = 0;
        started = true;
    }
    session_.busy = true;
    const int calls = ++session_.calls;
    const pid_t pid = session_.pid;
    const std::string mark = session_.mark;
    const int input = session_.input;
    const fs::path sessionLog = session_.log;
    std::error_code sizeEc;
    const std::uintmax_t logFrom = fs::exists(sessionLog, sizeEc) ? fs::file_size(sessionLog, sizeEc) : 0;
    {
        const std::lock_guard handle(handleMutex_);
        running_ = pid;
        runningMark_ = mark;
    }
    lock.unlock();

    const ArtFolderState before = scanArtFolder(realProject);
    const ArtScratchState scratchBefore = scanArtScratch(realProject);
    const auto began = std::chrono::steady_clock::now();
    ProcessEnd end;
    end.how = ProcessEnd::How::Exited;
    bool died = false;
    const std::string line = (job / "request.json").string() + "\n";
    if (::write(input, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
        died = true; // the session is gone (EPIPE)
    }
    const auto deadline = began + timeout;
    while (!died) {
        if (runFileThere(answer->handle, "result.json")) {
            break;
        }
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            died = true;
            end.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            const std::lock_guard l(mutex_);
            session_.pid = -1; // reaped
            break;
        }
        if (cancelled && cancelled()) {
            end.how = ProcessEnd::How::Cancelled;
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            end.how = ProcessEnd::How::TimedOut;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    // Killed from another thread (Stop, a show) while it ran: that is a cancel, not a crash.
    if (died && cancelled && cancelled()) {
        end.how = ProcessEnd::How::Cancelled;
    }
    const bool lost = died || end.how != ProcessEnd::How::Exited;
    {
        const std::lock_guard l(mutex_);
        session_.busy = false;
        session_.lastUsed = std::chrono::steady_clock::now();
        if (lost) {
            endSessionLocked(); // the scene is gone with the process
        }
        {
            const std::lock_guard handle(handleMutex_);
            running_ = -1;
            runningMark_.clear();
        }
        wake_.notify_all();
    }
    if (!lost) {
        // The session stays, and only it: whatever the script left running (in its group or out of it) ends with the call.
        // An idle Houdini takes no CPU, which is why a show may start beside one.
        (void)stopRunProcesses(RunProcesses{.mark = mark, .except = pid});
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    // The run's scratch goes before the diff, so it is neither listed as produced nor taken for an asset.
    const std::vector<std::string> scratchCleared = pruneRunScratch(realProject, scratchBefore);
    std::vector<std::string> removed;
    std::vector<ProducedFile> produced = producedFiles(realProject, before, scanArtFolder(realProject), &removed);
    const std::string log = tidyLog(readRunLog(sessionLog, logFrom, kOutputCap));
    const json doc = readAnswer(answer->handle);
    if (!lost && !doc.is_object()) {
        // Its answer is not one Studio may read: the process that wrote it is not kept for the next call.
        const std::lock_guard l(mutex_);
        endSessionLocked();
    }
    // ADR-3091 (amended): a finished run that made an asset keeps its source in art/src/houdini: the script, the source
    // of truth, and the scene Houdini saved under the licence's extension.
    json source = nullptr;
    if (end.how == ProcessEnd::How::Exited && doc.is_object() && doc.value("ok", false)) {
        if (asset.empty()) {
            asset = assetFromProduced(produced);
        }
        if (!asset.empty()) {
            // Through no link on either side (ai/run_files). A source this run replaces is kept beside it (<asset>.bak.py,
            // <asset>.bak.<ext>), so it is never lost.
            if (auto dir = openArtFolder(realProject / "art", fs::path("src") / "houdini"); dir) {
                source = json::object();
                if (auto kept = keepText(*dir, asset + ".py", code, asset + ".bak.py"); kept) {
                    source["script"] = "art/src/houdini/" + asset + ".py";
                } else {
                    log::warn("ai: Houdini: could not keep the script of '{}': {}", asset, kept.error().message);
                }
                // The scene, under the extension the licence writes: the runner's own file, never the path it names.
                for (const char* ext : {".hip", ".hipnc", ".hiplc"}) {
                    if (!runFileThere(answer->handle, std::string("scene") + ext)) {
                        continue;
                    }
                    if (auto kept = keepRunFile(answer->handle, std::string("scene") + ext, *dir, asset + ext, asset + ".bak" + ext);
                        kept) {
                        source["scene"] = "art/src/houdini/" + asset + ext;
                    } else {
                        log::warn("ai: Houdini: could not keep the scene of '{}': {}", asset, kept.error().message);
                    }
                }
            } else {
                log::warn("ai: Houdini: could not keep the source of '{}': {}", asset, dir.error().message);
            }
            removed.clear();
            produced = producedFiles(realProject, before, scanArtFolder(realProject), &removed);
        }
    }
    json producedJson = json::array();
    std::string files;
    for (const ProducedFile& f : produced) {
        producedJson.push_back(f.toJson());
        files += (files.empty() ? "" : ", ") + f.path;
    }
    json details{{"produced", producedJson}, {"removed", removed}, {"seconds", seconds}, {"log", log}};
    if (!scratchCleared.empty()) {
        details["scratchCleared"] = scratchCleared;
    }

    lock.lock();
    if (doc.is_object()) {
        learnFromResult(doc);
        details["capabilities"] = capabilities_;
    }
    const bool noLicence = !doc.is_object() && log.find(kNoLicence) != std::string::npos;
    if (noLicence) {
        licence_ = Licence::None;
        licenceProblem_ = "Houdini is not licensed on this machine: sign in with the Houdini Launcher";
    }
    lock.unlock();

    switch (end.how) {
    case ProcessEnd::How::NotStarted:
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable, "Houdini could not be started: " + end.message,
                                                  "", std::move(details)});
    case ProcessEnd::How::Cancelled:
        return api::CallResult::refused(ToolError{ToolErrorCode::Cancelled,
                                                  "'houdini.run' was cut off: AV Gen stopped Houdini, and its scene is gone",
                                                  "do not retry it now", std::move(details)});
    case ProcessEnd::How::TimedOut:
        return api::CallResult::refused(
            ToolError{ToolErrorCode::Busy,
                      fmt::format("'houdini.run' ran past {} s and was stopped; Houdini's scene is gone, so the next "
                                  "run starts from an empty scene",
                                  std::chrono::duration_cast<std::chrono::seconds>(timeout).count()),
                      "split the work into shorter runs, or ask for a longer one with timeoutSeconds (at most 900); "
                      "rebuild what the next run needs, or open the kept .hip file with hipFile",
                      std::move(details)});
    case ProcessEnd::How::Exited:
        break;
    }
    if (noLicence) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Unavailable,
                                                  "Houdini is not licensed on this machine, so it cannot run",
                                                  "make the asset in Blender instead, and say Houdini was not available",
                                                  std::move(details)});
    }
    if (!doc.is_object()) {
        return api::CallResult::refused(ToolError{ToolErrorCode::Internal,
                                                  fmt::format("Houdini ended (exit {}) without a result, and its scene "
                                                              "is gone",
                                                              end.exitCode),
                                                  "read the log; simplify the script; the next run starts from an empty "
                                                  "scene",
                                                  std::move(details)});
    }
    if (!doc.value("ok", false)) {
        std::string error = doc.value("error", std::string("the script failed"));
        if (error.size() > 4000) {
            error = "..." + error.substr(error.size() - 4000);
        }
        return api::CallResult::refused(
            ToolError{ToolErrorCode::Internal, "Houdini: " + error, "fix the script and run it again", std::move(details)});
    }
    api::CallResult r;
    json output = doc.contains("result") ? doc["result"] : json(nullptr);
    if (output.dump().size() > kOutputCap) {
        output = json("(the result was over 32 KB and was cut)");
    }
    r.result = json{{"output", output},
                    {"capabilities", doc.value("capabilities", json::object())},
                    {"version", doc.value("version", std::string{})},
                    {"produced", producedJson},
                    {"removed", removed},
                    {"seconds", seconds},
                    {"source", source},
                    {"session", json{{"started", started}, {"calls", calls}}},
                    {"log", log}};
    if (!scratchCleared.empty()) {
        r.result["scratchCleared"] = scratchCleared;
    }
    if (doc.contains("hipError")) {
        r.result["sceneError"] = doc["hipError"];
    }
    r.summary = fmt::format("Houdini ran for {:.1f} s{}", seconds, files.empty() ? "" : "; produced " + files);
    return r;
}

} // namespace avgen::ai
