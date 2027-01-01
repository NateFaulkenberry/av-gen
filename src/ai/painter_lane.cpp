#include "ai/painter_lane.hpp"

#include "ai/painter_mesh.hpp"

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/designer_lane.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

#include <arpa/inet.h>
#include <fcntl.h>
#include <libproc.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace avgen::ai {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::string_view kLiveWhy = "Painter takes the GPU and opens a window, which a show cannot have";
constexpr const char* kExecutableName = "Adobe Substance 3D Painter";
constexpr std::size_t kResultCap = 4u << 20; // a job's result file, read at most this far
constexpr std::size_t kLargestMesh = std::size_t{1} << 30; // an OBJ
constexpr int kMinSize = 128;
constexpr int kMaxSize = 4096;
constexpr int kDefaultSize = 2048;
constexpr const char* kExportPreset = "glTF PBR Metal Roughness";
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

api::CallResult refused(ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), std::move(details)});
}

json producedJson(const std::vector<ProducedFile>& produced) {
    json out = json::array();
    for (const ProducedFile& f : produced) {
        out.push_back(f.toJson());
    }
    return out;
}

// The library Painter installs: smart materials (.spsm) and materials (.sbsar), by name and group.
struct LibraryEntry {
    std::string name;  // "Copper Worn"
    std::string group; // "Metal"
    fs::path file;
    std::string source = "bundled"; // or "library": the person's own folder
    std::string folders;            // the library's folders above the file ("Stone/Mossy")
};
std::vector<LibraryEntry> libraryOf(const fs::path& app, const char* folder, const char* extension) {
    std::vector<LibraryEntry> out;
    if (app.empty()) {
        return out;
    }
    const fs::path root = app / "Contents" / "Resources" / "starter_assets" / folder;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        // Painter keeps same-named copies in hidden folders (.alg_meta) that it cannot load as materials.
        if (it->path().filename().string().starts_with(".")) {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == extension) {
            out.push_back(LibraryEntry{it->path().stem().string(), it->path().parent_path().filename().string(), it->path()});
        }
    }
    std::sort(out.begin(), out.end(),
              [](const LibraryEntry& a, const LibraryEntry& b) { return std::tie(a.name, a.group) < std::tie(b.name, b.group); });
    return out;
}

// The person's own folder first (a name in both is theirs), then what Painter installs.
std::vector<LibraryEntry> materialsOf(const PainterConfig& c, const char* folder, const char* extension) {
    std::vector<LibraryEntry> out;
    for (const LibraryMaterial& m : listMaterialLibrary(c.materialLibrary, {extension})) {
        out.push_back(LibraryEntry{m.name, m.group, m.file, "library", m.folders});
    }
    std::sort(out.begin(), out.end(),
              [](const LibraryEntry& a, const LibraryEntry& b) { return std::tie(a.name, a.group) < std::tie(b.name, b.group); });
    for (LibraryEntry& e : libraryOf(c.app, folder, extension)) {
        out.push_back(std::move(e));
    }
    return out;
}

// ---- remote scripting over HTTP -------------------------------------------------------------------------------------

bool portOpen(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    ::close(fd);
    return ok;
}

// POST /run.json with the script; the reply's body, or why there was none.
Result<std::string> postScript(int port, const std::string& script, std::chrono::milliseconds timeout) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return fail("cannot open a socket: {}", std::strerror(errno));
    }
    timeval tv{};
    tv.tv_sec = static_cast<long>(timeout.count() / 1000);
    tv.tv_usec = static_cast<int>((timeout.count() % 1000) * 1000);
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        const int err = errno;
        ::close(fd);
        return fail("Painter's remote scripting does not answer: {}", std::strerror(err));
    }
    const std::string body = painterRequestBody(script);
    const std::string request = fmt::format("POST /run.json HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\n"
                                            "Accept: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                            port, body.size(), body);
    std::size_t sent = 0;
    while (sent < request.size()) {
        const ssize_t n = ::send(fd, request.data() + sent, request.size() - sent, 0);
        if (n <= 0) {
            const int err = errno;
            ::close(fd);
            return fail("cannot send to Painter: {}", std::strerror(err));
        }
        sent += static_cast<std::size_t>(n);
    }
    std::string reply;
    char buf[16384];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n > 0) {
            reply.append(buf, static_cast<std::size_t>(n));
            if (reply.size() > (4u << 20)) {
                break;
            }
            // Content-Length reached: done, even if the server keeps the connection.
            const std::size_t head = reply.find("\r\n\r\n");
            if (head != std::string::npos) {
                const std::string headers = lower(reply.substr(0, head));
                const std::size_t cl = headers.find("content-length:");
                if (cl != std::string::npos) {
                    const std::size_t len = static_cast<std::size_t>(std::atoll(headers.c_str() + cl + 15));
                    if (reply.size() >= head + 4 + len) {
                        break;
                    }
                }
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        const int err = errno;
        ::close(fd);
        return fail("Painter did not answer in time: {}", std::strerror(err));
    }
    ::close(fd);
    const std::size_t head = reply.find("\r\n\r\n");
    if (reply.rfind("HTTP/", 0) != 0 || head == std::string::npos) {
        return fail("Painter answered something that is not HTTP");
    }
    const int status = std::atoi(reply.c_str() + reply.find(' ') + 1);
    if (status != 200) {
        return fail("Painter answered HTTP {}", status);
    }
    return reply.substr(head + 4);
}

// ---- processes --------------------------------------------------------------------------------------------------------

// Whether a process other than `ours` (a process group) runs Painter's executable.
bool otherPainterRunning(const fs::path& executable, pid_t ours) {
    std::vector<pid_t> pids(4096);
    const int bytes = ::proc_listpids(PROC_ALL_PIDS, 0, pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (bytes <= 0) {
        return false;
    }
    const std::string want = resolvedPath(executable).string();
    char path[PROC_PIDPATHINFO_MAXSIZE];
    for (int i = 0; i < bytes / static_cast<int>(sizeof(pid_t)); ++i) {
        const pid_t p = pids[static_cast<std::size_t>(i)];
        if (p <= 0) {
            continue;
        }
        if (ours > 0 && ::getpgid(p) == ours) {
            continue;
        }
        if (::proc_pidpath(p, path, sizeof path) > 0 && want == path) {
            return true;
        }
    }
    return false;
}

Result<pid_t> spawnGroup(const std::vector<std::string>& argv, const fs::path& cwd, const fs::path& log,
                         const std::string& mark) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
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
    std::vector<char*> ca;
    for (std::string& s : a) {
        ca.push_back(s.data());
    }
    ca.push_back(nullptr);
    pid_t pid = -1;
    // A normal launch: the person's environment, as when they open Painter, and the run's mark.
    std::string marked = std::string(kRunMarkVariable) + "=" + mark;
    std::vector<char*> ce;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        if (!std::string_view(*e).starts_with(std::string(kRunMarkVariable) + "=")) {
            ce.push_back(*e);
        }
    }
    ce.push_back(marked.data());
    ce.push_back(nullptr);
    const int rc = ::posix_spawn(&pid, a[0].c_str(), &actions, &attr, ca.data(), ce.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        return fail("cannot start Painter: {}", std::strerror(rc));
    }
    return pid;
}

bool groupAlive(pid_t group) { return group > 0 && ::killpg(group, 0) == 0; }

// SIGTERM to Painter, a short wait, then the whole group killed (its aiserver child outlives it), and any of Painter's own
// programs that left the group.
void endGroup(pid_t pid, const RunProcesses& run, std::chrono::milliseconds grace) {
    if (pid <= 0) {
        return;
    }
    (void)::kill(pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + grace;
    int status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    (void)::killpg(pid, SIGKILL);
    (void)::waitpid(pid, &status, WNOHANG);
    for (int i = 0; i < 30 && groupAlive(pid); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        (void)::killpg(pid, SIGKILL);
        (void)::waitpid(pid, &status, WNOHANG);
    }
    if (!stopRunProcesses(run)) {
        log::warn("ai: Painter: a process it started could not be stopped");
    }
}

// ---- the fixed scripts ------------------------------------------------------------------------------------------------

// Shared by every step: the arguments as data, and a writer for the result file. Callbacks reach the writer through
// builtins (a remote script's own names are not visible inside the functions it defines).
constexpr const char* kPrelude = R"(import base64, builtins, json
ARGS = json.loads(base64.b64decode('{}').decode('utf-8'))
def _avgen_put(key, value, path=ARGS['result']):
    import json, os, time
    try:
        data = json.load(open(path))
    except Exception:
        data = {{}}
    data[key] = value
    data[key + '_t'] = time.time()
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        json.dump(data, f, default=str)
    os.replace(tmp, path)
builtins._avgen_put = _avgen_put
def _avgen_name(t):
    return t.name() if callable(t.name) else t.name
)";

constexpr const char* kReady = R"(try:
    import substance_painter.application as app
    _avgen_put('ready', app.version())
except Exception as e:
    _avgen_put('error', 'ready: ' + repr(e))
)";

constexpr const char* kCreate = R"(try:
    import substance_painter.event as ev
    import substance_painter.project as pr
    def _avgen_edition(e):
        import builtins
        builtins._avgen_put('edition', True)
    ev.DISPATCHER.connect(ev.ProjectEditionEntered, _avgen_edition)
    if pr.is_open():
        pr.close()
    settings = pr.Settings(normal_map_format=pr.NormalMapFormat.OpenGL, default_texture_resolution=ARGS['size'])
    pr.create(ARGS['mesh'], settings=settings)
    _avgen_put('created', True)
except Exception as e:
    _avgen_put('error', 'create: ' + repr(e))
)";

constexpr const char* kBake = R"(try:
    import builtins
    import substance_painter.baking as bk
    import substance_painter.event as ev
    import substance_painter.textureset as ts
    sets = ts.all_texture_sets()
    size = int(ARGS['size']).bit_length() - 1
    for t in sets:
        params = bk.BakingParameters.from_texture_set(t)
        common = params.common()
        bk.BakingParameters.set({common['OutputSize']: (size, size)})
    builtins._avgen_bake_queue = list(sets)
    builtins._avgen_bake_results = []
    def _avgen_baked(e):
        import builtins
        import substance_painter.baking as bk
        builtins._avgen_bake_results.append(str(e.status))
        if builtins._avgen_bake_queue:
            bk.bake_async(builtins._avgen_bake_queue.pop(0))
        else:
            builtins._avgen_put('baked', builtins._avgen_bake_results)
    ev.DISPATCHER.connect(ev.BakingProcessEnded, _avgen_baked)
    _avgen_put('sets', [_avgen_name(t) for t in sets])
    bk.bake_async(builtins._avgen_bake_queue.pop(0))
except Exception as e:
    _avgen_put('error', 'bake: ' + repr(e))
)";

constexpr const char* kMaterial = R"(try:
    import substance_painter.layerstack as ls
    import substance_painter.resource as rs
    import substance_painter.textureset as ts
    # The file from Painter's own bundled library (checked by Studio before Painter started), imported into the
    # project: no dependence on the shelf having finished crawling.
    usage = rs.Usage.SMART_MATERIAL if ARGS['kind'] == 'smart' else rs.Usage.BASE_MATERIAL
    res = rs.import_project_resource(ARGS['file'], usage)
    graph = ''
    if ARGS['kind'] == 'smart':
        rid = res.identifier()
    else:
        # A .sbsar imports as a package; set_material_source wants a material graph inside it (the package's own id
        # raises ValueError 'Expected a substance material'). Take the first graph that is a material.
        kids = res.children()
        pick = None
        for k in kids:
            if pick is None and rs.Usage.BASE_MATERIAL in k.usages():
                pick = k
        if pick is None and len(kids) > 0:
            pick = kids[0]
        if pick is None:
            raise RuntimeError('the file holds no material graph')
        rid = pick.identifier()
        graph = pick.gui_name()
    for t in ts.all_texture_sets():
        pos = ls.InsertPosition.from_textureset_stack(t.get_stack())
        if ARGS['kind'] == 'smart':
            ls.insert_smart_material(pos, rid)
        else:
            fill = ls.insert_fill(pos)
            fill.set_material_source(rid)
    _avgen_put('material', ARGS['name'])
    _avgen_put('graph', graph)
except Exception as e:
    _avgen_put('error', 'material: ' + repr(e))
)";

constexpr const char* kExport = R"(try:
    import os
    import substance_painter.export as ex
    import substance_painter.textureset as ts
    presets = ex.list_predefined_export_presets()
    # No generator expressions in these scripts: they cannot see the script's own names (ARGS) when Painter runs it.
    preset = None
    for p in presets:
        if p.name == ARGS['preset']:
            preset = p
    if preset is None:
        raise RuntimeError('no export preset ' + ARGS['preset'])
    config = {'exportShaderParams': False, 'exportPath': ARGS['folder'], 'defaultExportPreset': preset.url,
              'exportList': [{'rootPath': _avgen_name(t)} for t in ts.all_texture_sets()],
              'exportParameters': [{'parameters': {'fileFormat': 'png', 'bitDepth': '8', 'paddingAlgorithm': 'infinite',
                                                   'sizeLog2': int(ARGS['size']).bit_length() - 1}}]}
    result = ex.export_project_textures(config)
    files = [f for v in result.textures.values() for f in v]
    note = ''
    if ARGS.get('height'):
        # The height map, white high, as one more grey file per texture set. It is optional: a set without a height
        # channel still exports its other maps, and the reason goes back with them.
        try:
            hp = {'name': 'avgen_height', 'maps': [{'fileName': '$textureSet_height', 'channels': [
                {'destChannel': 'L', 'srcChannel': 'L', 'srcMapType': 'documentMap', 'srcMapName': 'height'}],
                'parameters': {'fileFormat': 'png', 'bitDepth': '8', 'dithering': False}}]}
            hc = {'exportShaderParams': False, 'exportPath': ARGS['folder'], 'exportPresets': [hp],
                  'defaultExportPreset': 'avgen_height',
                  'exportList': [{'rootPath': _avgen_name(t)} for t in ts.all_texture_sets()],
                  'exportParameters': [{'parameters': {'paddingAlgorithm': 'infinite',
                                                       'sizeLog2': int(ARGS['size']).bit_length() - 1}}]}
            hr = ex.export_project_textures(hc)
            hfiles = [f for v in hr.textures.values() for f in v]
            files = files + hfiles
            if not hfiles:
                note = 'no height map: ' + str(hr.message)
        except Exception as e:
            note = 'no height map: ' + repr(e)
    _avgen_put('exported', {'status': str(result.status), 'message': result.message, 'files': files, 'heightNote': note})
except Exception as e:
    _avgen_put('error', 'export: ' + repr(e))
)";

constexpr const char* kSave = R"(try:
    import substance_painter.project as pr
    pr.save_as(ARGS['spp'])
    _avgen_put('saved', ARGS['spp'])
except Exception as e:
    _avgen_put('error', 'save: ' + repr(e))
)";

constexpr const char* kClose = R"(try:
    import substance_painter.project as pr
    if pr.is_open():
        pr.close()
    _avgen_put('closed', True)
except Exception as e:
    _avgen_put('error', 'close: ' + repr(e))
)";

// The first file Painter reports that is not in the folder of the job: an exported one, or the saved project. Empty: none.
std::string strayFile(const json& done, const fs::path& exportDir, const fs::path& spp) {
    if (done.contains("exported") && done.at("exported").is_object()) {
        for (const json& f : done.at("exported").value("files", json::array())) {
            const fs::path p = f.is_string() ? fs::path(f.get<std::string>()) : fs::path{};
            if (!p.is_absolute() || !inside(resolvedPath(p), resolvedPath(exportDir))) {
                return f.is_string() ? f.get<std::string>() : f.dump();
            }
        }
    }
    const json saved = done.value("saved", json(nullptr));
    return !saved.is_string() || saved.get<std::string>() != spp.string() ? saved.dump() : std::string{};
}

// The key each step's script writes when it is done.
const char* doneKey(PainterStep s) {
    switch (s) {
    case PainterStep::Ready:
        return "ready";
    case PainterStep::Create:
        return "edition";
    case PainterStep::Bake:
        return "baked";
    case PainterStep::Material:
        return "material";
    case PainterStep::Export:
        return "exported";
    case PainterStep::Save:
        return "saved";
    case PainterStep::Close:
        return "closed";
    }
    return "";
}

json readResult(const fs::path& p) {
    bool over = false;
    const auto text = readRunFile(p, kResultCap, over);
    const json j = text && !over ? json::parse(*text, nullptr, false) : json();
    return j.is_object() ? j : json::object();
}

// ---- the tool table ---------------------------------------------------------------------------------------------------

ToolAnnotations textureAnnotations() {
    ToolAnnotations a;
    a.mutatesSession = true; // files under art/, outside the snapshot domain
    a.idempotent = false;
    a.undoable = false;
    a.requiresMainThread = false;
    a.supportsCancellation = true;
    a.expensive = true;
    a.permissions = {"write", "subprocess", "gpu"};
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

json inputSchemaFor(std::string_view tool) {
    if (tool == "painter.list_materials") {
        return schema::object(
            {{"query", schema::string("Words to match in a name or group (\"rust\", \"worn metal\"); empty lists everything")},
             {"kind", schema::string("smart (default): smart materials, which react to the model's shape; material: plain "
                                     "materials for a fill",
                                     {"smart", "material"})},
             {"limit", schema::integer("At most this many (default 50)", 1, 300)}},
            {});
    }
    return schema::object(
        {{"mesh", schema::string("The model to texture, inside the project: OBJ with UVs, or a GLB or FBX (converted "
                                 "with Blender first) (\"art/work/crate/crate.obj\")")},
         {"asset", schema::string("The asset's name: maps go to art/work/<asset>/maps/<asset>_<map>.png and the project "
                                  "to art/src/painter/<asset>.spp. Lower case letters, digits, '_' and '-'.")},
         {"smartMaterial", schema::string("A smart material from painter.list_materials (\"Copper Worn\"): wear, dirt and "
                                          "edges that follow the model's baked shape")},
         {"material", schema::string("Or a plain material from painter.list_materials kind material, as one fill")},
         {"size", schema::integer("Texture width and height in pixels, a power of two (default 2048)", kMinSize, kMaxSize)}},
        {"mesh", "asset"});
}

constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

} // namespace

// ---- public helpers ---------------------------------------------------------------------------------------------------

fs::path painterExecutable(const fs::path& app) { return app / "Contents" / "MacOS" / kExecutableName; }

fs::path locatePainter(std::string_view configured) {
    const fs::path app = configured.empty() ? fs::path(kPainterDefaultApp) : fs::path(std::string(configured));
    return executable(painterExecutable(app)) ? app : fs::path{};
}

const char* painterStepName(PainterStep s) {
    switch (s) {
    case PainterStep::Ready:
        return "ready";
    case PainterStep::Create:
        return "create";
    case PainterStep::Bake:
        return "bake";
    case PainterStep::Material:
        return "material";
    case PainterStep::Export:
        return "export";
    case PainterStep::Save:
        return "save";
    case PainterStep::Close:
        return "close";
    }
    return "";
}

std::string base64Encode(std::string_view bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) | (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out += kB64[(v >> 18) & 63];
        out += kB64[(v >> 12) & 63];
        out += kB64[(v >> 6) & 63];
        out += kB64[v & 63];
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        out += kB64[(v >> 18) & 63];
        out += kB64[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) | (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out += kB64[(v >> 18) & 63];
        out += kB64[(v >> 12) & 63];
        out += kB64[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string painterStepScript(PainterStep step, const json& args) {
    const char* body = "";
    switch (step) {
    case PainterStep::Ready:
        body = kReady;
        break;
    case PainterStep::Create:
        body = kCreate;
        break;
    case PainterStep::Bake:
        body = kBake;
        break;
    case PainterStep::Material:
        body = kMaterial;
        break;
    case PainterStep::Export:
        body = kExport;
        break;
    case PainterStep::Save:
        body = kSave;
        break;
    case PainterStep::Close:
        body = kClose;
        break;
    }
    // The arguments are base64 of JSON: nothing in them can end the string they sit in or become code.
    return fmt::format("# avgen-painter-step: {}\n", painterStepName(step)) +
           fmt::format(fmt::runtime(kPrelude), base64Encode(args.dump())) + body;
}

std::string painterRequestBody(std::string_view script) { return json{{"python", base64Encode(script)}}.dump(); }

std::string painterReplyError(std::string_view body) {
    const json j = json::parse(body, nullptr, false);
    if (j.is_object() && j.contains("error")) {
        const json& e = j.at("error");
        if (e.is_object() && e.contains("description") && e.at("description").is_string()) {
            return e.at("description").get<std::string>();
        }
        return e.dump();
    }
    return {};
}

std::vector<std::string> painterArgv(const fs::path& executable, int vramBudgetMb) {
    return {executable.string(), "--enable-remote-scripting", "--disable-version-checking", "--vram-budget",
            std::to_string(std::clamp(vramBudgetMb, 512, 65536))};
}

std::string painterMapForFile(std::string_view fileName) {
    std::string stem{fileName};
    if (const std::size_t dot = stem.rfind('.'); dot != std::string::npos) {
        stem.resize(dot);
    }
    static const std::vector<std::pair<std::string, std::string>> kSuffixes{
        {"_occlusionRoughnessMetallic", "orm"}, {"_baseColor", "baseColor"}, {"_normal", "normal"}, {"_emissive", "emissive"}, {"_height", "height"}};
    for (const auto& [suffix, map] : kSuffixes) {
        if (stem.size() > suffix.size() && stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return map;
        }
    }
    return {};
}

const std::vector<PainterToolSpec>& painterToolSpecs() {
    static const std::vector<PainterToolSpec> specs{
        {"painter.list_materials", "List Painter's smart materials",
         "The smart materials (worn metal, painted wood, dirty plastic: layers that react to the model's edges, cavities "
         "and AO) and plain materials Substance 3D Painter installs, by name and group. painter.texture takes one by name.",
         true, false},
        {"painter.texture", "Texture one model in Painter",
         "Texture one model in Substance 3D Painter: Studio opens Painter (a window shows briefly), loads the model, bakes "
         "its mesh maps, applies the smart material (or a plain material fill) to every texture set, exports "
         "art/work/<asset>/maps/<asset>_baseColor.png, _orm.png (R occlusion, G roughness, B metallic) and _normal.png "
         "(OpenGL) and _height.png (grey, white high; its depth in metres is yours to choose), saves the editable project as art/src/painter/<asset>.spp, and closes Painter. About 20 s for a "
         "simple model at 2048. The model needs UVs. A run is cut off when a show starts.",
         false, true},
    };
    return specs;
}

const PainterToolSpec* findPainterTool(std::string_view name) {
    for (const PainterToolSpec& s : painterToolSpecs()) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

bool isPainterTool(std::string_view name) { return findPainterTool(name) != nullptr; }

std::vector<Tool> painterToolDefinitions() {
    std::vector<Tool> out;
    for (const PainterToolSpec& s : painterToolSpecs()) {
        Tool t;
        t.definition.name = s.name;
        t.definition.title = s.title;
        t.definition.description = s.description;
        t.definition.inputSchema = inputSchemaFor(s.name);
        t.definition.annotations = s.readOnly ? listAnnotations() : textureAnnotations();
        t.execute = [name = s.name](const json&, ToolContext&) {
            return ToolResult::failure(ToolErrorCode::Unavailable,
                                       fmt::format("'{}' runs only on AV Gen Studio's art lane, for its art agent", name));
        };
        out.push_back(std::move(t));
    }
    return out;
}

// ---- status -----------------------------------------------------------------------------------------------------------

json PainterStatus::toJson() const {
    return json{{"app", "painter"},       {"available", available},          {"installed", installed}, {"reason", reason},
                {"version", version},     {"smartMaterials", smartMaterials}, {"materials", materials}};
}

AppStatus PainterStatus::appStatus() const {
    AppStatus a;
    a.app = "painter";
    a.title = artAppTitle("painter");
    a.available = available;
    a.installed = installed;
    a.reason = reason;
    a.version = version;
    a.window = AppWindow::StudioOwned;
    a.needsGpu = true;
    a.capabilities = json{{"smartMaterials", smartMaterials}, {"materials", materials}, {"maxSize", kMaxSize},
                          {"meshFormats", json::array({"obj", "fbx", "glb"})}};
    return a;
}

PainterLane::~PainterLane() { stop(); }

void PainterLane::configure(PainterConfig config) {
    {
        const std::lock_guard lock(mutex_);
        if (config == config_) {
            config_.personsPainterOpen = config.personsPainterOpen;
            return;
        }
    }
    stop();
    const std::lock_guard lock(mutex_);
    config_ = std::move(config);
}

PainterConfig PainterLane::config() const {
    const std::lock_guard lock(mutex_);
    return config_;
}

PainterStatus PainterLane::status() const {
    const PainterConfig c = config();
    PainterStatus s;
    s.installed = !c.app.empty();
    if (!artSandboxSupported()) {
        s.reason = "Substance 3D Painter runs with the person's files closed by the macOS sandbox (sandbox-exec), which this "
                   "machine does not have";
    } else if (c.app.empty()) {
        s.reason = "Substance 3D Painter was not found: install it with Adobe Creative Cloud";
    } else if (!executable(painterExecutable(c.app))) {
        s.reason = "this Substance 3D Painter has no executable";
    } else if (c.tempParent.empty()) {
        s.reason = "the art lane has no temporary folder";
    }
    s.available = s.reason.empty();
    if (s.installed) {
        s.version = designerVersion(c.app);
        s.smartMaterials = static_cast<int>(libraryOf(c.app, "smart-materials", ".spsm").size());
        s.materials = static_cast<int>(libraryOf(c.app, "materials", ".sbsar").size());
    }
    return s;
}

fs::path PainterLane::scratch() const {
    const std::lock_guard lock(mutex_);
    return scratch_;
}

Result<void> PainterLane::ensureScratchLocked() {
    if (!scratch_.empty()) {
        return {};
    }
    std::error_code ec;
    const fs::path dir = config_.tempParent / fmt::format("avgen-painter-{}-{}", ::getpid(), gScratchCounter.fetch_add(1));
    fs::create_directories(dir, ec);
    if (ec) {
        return fail("cannot make the Painter lane's scratch folder: {}", ec.message());
    }
    scratch_ = resolvedPath(dir);
    return {};
}

bool PainterLane::cancelRunning() {
    stops_.stop(); // before the kill, so whoever sees the process die sees why
    RunProcesses run;
    {
        const std::lock_guard lock(handleMutex_);
        if (running_ <= 0) {
            return false;
        }
        (void)::killpg(running_, SIGKILL);
        run = runningRun_;
    }
    // What left the group. A short look, as this may be the main thread: the job's own thread takes the time it needs.
    (void)stopRunProcesses(run, std::chrono::milliseconds{100});
    return true;
}

void PainterLane::stop() {
    (void)cancelRunning();
    fs::path dir;
    {
        const std::lock_guard lock(mutex_);
        dir = scratch_;
        scratch_.clear();
    }
    if (!dir.empty()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}

api::CallResult PainterLane::call(const std::string& tool, const json& arguments, const fs::path& project,
                                  const std::function<bool()>& asked) {
    const std::function<bool()> cancelled = stops_.during(asked);
    if (!isPainterTool(tool)) {
        return refused(ToolErrorCode::NotFound, fmt::format("'{}' is not a Painter tool", tool));
    }
    if (const PainterStatus s = status(); !s.available) {
        return refused(ToolErrorCode::Unavailable, "Substance 3D Painter is not available: " + s.reason,
                       "use the Designer wear route or Blender instead, and say why in the report");
    }
    if (!arguments.is_object()) {
        return refused(ToolErrorCode::InvalidArguments, "the arguments must be an object");
    }
    // Only the keys the tool's schema names: anything else (code, a script) is refused, never ignored.
    static const std::map<std::string, std::set<std::string>> kKeys{
        {"painter.list_materials", {"query", "kind", "limit"}},
        {"painter.texture", {"mesh", "asset", "smartMaterial", "material", "size"}}};
    for (const auto& [key, value] : arguments.items()) {
        if (!kKeys.at(tool).contains(key)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not an argument of {}", key, tool),
                           "Painter runs only Studio's own steps: choose the model and the material");
        }
    }
    try {
        if (tool == "painter.list_materials") {
            return listMaterials(arguments);
        }
        if (project.empty()) {
            return refused(ToolErrorCode::FailedPrecondition, "no project is open in AV Gen Studio",
                           "the person must open or create a project first");
        }
        if (projectFolderGone(project)) {
            return refused(ToolErrorCode::FailedPrecondition, projectGoneMessage(project));
        }
        return texture(arguments, project, cancelled);
    } catch (const json::exception& e) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("an argument has the wrong type: {}", e.what()));
    }
}

api::CallResult PainterLane::listMaterials(const json& arguments) const {
    const std::string kind = arguments.value("kind", std::string("smart"));
    if (kind != "smart" && kind != "material") {
        return refused(ToolErrorCode::InvalidArguments, "kind is smart or material");
    }
    const int limit = std::clamp(arguments.value("limit", 50), 1, 300);
    std::vector<std::string> words;
    {
        std::istringstream in(lower(arguments.value("query", std::string{})));
        std::string w;
        while (in >> w) {
            words.push_back(w);
        }
    }
    const PainterConfig c = config();
    const auto entries = kind == "smart" ? materialsOf(c, "smart-materials", ".spsm") : materialsOf(c, "materials", ".sbsar");
    json items = json::array();
    int matched = 0;
    for (const LibraryEntry& e : entries) {
        const std::string hay = lower(e.name + " " + e.group + " " + e.folders);
        if (!std::all_of(words.begin(), words.end(), [&](const std::string& w) { return hay.find(w) != std::string::npos; })) {
            continue;
        }
        ++matched;
        if (static_cast<int>(items.size()) < limit) {
            items.push_back(json{{"name", e.name}, {"group", e.group}, {"source", e.source}});
        }
    }
    api::CallResult r;
    r.result = json{{"kind", kind}, {"materials", items}, {"matched", matched}};
    r.summary = fmt::format("{} {} material{}", matched, kind == "smart" ? "smart" : "plain", matched == 1 ? "" : "s");
    return r;
}

api::CallResult PainterLane::texture(const json& arguments, const fs::path& project, const std::function<bool()>& cancelled) {
    // ---- the arguments, all checked before Painter starts ----
    const std::string asset = arguments.value("asset", std::string{});
    if (!std::regex_match(asset, kNamePattern)) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a usable asset name", asset),
                       "lower case letters, digits, '_' and '-', starting with a letter or digit");
    }
    const int size = arguments.value("size", kDefaultSize);
    if (size < kMinSize || size > kMaxSize || (size & (size - 1)) != 0) {
        return refused(ToolErrorCode::OutOfRange, fmt::format("size {} is not a power of two from {} to {}", size, kMinSize, kMaxSize));
    }
    if (!arguments.contains("mesh") || !arguments.at("mesh").is_string()) {
        return refused(ToolErrorCode::InvalidArguments, "name the model to texture");
    }
    const fs::path root = resolvedPath(project);
    const fs::path given{arguments.at("mesh").get<std::string>()};
    const fs::path mesh = resolvedPath(given.is_absolute() ? given : root / given);
    {
        std::error_code ec;
        const std::string ext = lower(mesh.extension().string());
        if (!inside(mesh, root) || !fs::is_regular_file(mesh, ec)) {
            return refused(ToolErrorCode::NotFound, fmt::format("there is no model '{}' in the project", given.string()));
        }
        if (ext != ".obj") { // the art lane has made an OBJ of a GLB or an FBX before this (ADR-3457)
            return refused(ToolErrorCode::InvalidArguments,
                           fmt::format("Painter takes an OBJ, not '{}'", ext),
                           "export the model as OBJ with blender.run, or pass a GLB or FBX so Studio converts it");
        }
    }
    const PainterConfig c = config();
    std::string kind;
    std::string name;
    fs::path libraryFile;
    if (arguments.contains("smartMaterial") && arguments.contains("material")) {
        return refused(ToolErrorCode::InvalidArguments, "give smartMaterial or material, not both");
    }
    if (arguments.contains("smartMaterial") || arguments.contains("material")) {
        kind = arguments.contains("smartMaterial") ? "smart" : "material";
        name = arguments.at(kind == "smart" ? "smartMaterial" : "material").get<std::string>();
        const auto entries =
            kind == "smart" ? materialsOf(c, "smart-materials", ".spsm") : materialsOf(c, "materials", ".sbsar");
        // The list shows a name and its group, so "Stone/rock_face" is taken as well as "rock_face".
        const auto hit = std::find_if(entries.begin(), entries.end(),
                                      [&](const LibraryEntry& e) {
                                          return e.name == name || e.group + "/" + e.name == name || e.folders + "/" + e.name == name;
                                      });
        if (hit == entries.end()) {
            return refused(ToolErrorCode::NotFound, fmt::format("Painter has no {} '{}'", kind == "smart" ? "smart material" : "material", name),
                           "pick one from painter.list_materials");
        }
        libraryFile = resolvedPath(hit->file);
    }
    if (c.personsPainterOpen ? c.personsPainterOpen() : otherPainterRunning(painterExecutable(c.app), -1)) {
        return refused(ToolErrorCode::Busy, "Substance 3D Painter is already open on this Mac",
                       "the person must close their Painter first; Studio never uses theirs", json{{"personsPainterOpen", true}});
    }
    if (portOpen(c.port)) {
        return refused(ToolErrorCode::Busy, fmt::format("something already listens on Painter's remote-scripting port {}", c.port),
                       "close whatever uses it, then try again");
    }

    // ---- one Painter at a time ----
    fs::path runDir;
    {
        std::unique_lock handle(handleMutex_);
        if (running_ > 0) {
            return refused(ToolErrorCode::Busy, "Painter is already working on another model", "wait for it to finish");
        }
        running_ = 0; // claimed; the group below
    }
    struct Release {
        PainterLane& lane;
        ~Release() {
            const std::lock_guard lock(lane.handleMutex_);
            lane.running_ = -1;
            lane.runningRun_ = {};
        }
    } release{*this};
    {
        const std::lock_guard lock(mutex_);
        if (auto s = ensureScratchLocked(); !s) {
            return refused(ToolErrorCode::Internal, s.error().message);
        }
        runDir = scratch_ / fmt::format("job-{}", ++runs_);
    }
    std::error_code ec;
    fs::remove_all(runDir, ec);
    fs::create_directories(runDir / "export", ec);
    // What Painter opens is Studio's own (ADR-3457): a model can name other files, and a script
    // that still runs could change the project's file after it was checked.
    fs::create_directories(runDir / "in", ec);
    fs::create_directories(runDir / "save", ec);
    const auto dropped = [&](ToolErrorCode code, const std::string& message, const std::string& recovery) {
        std::error_code rm;
        fs::remove_all(runDir, rm);
        return refused(code, message, recovery);
    };
    const fs::path ownMesh = runDir / "in" / "model.obj";
    {
        bool over = false;
        const auto text = readRunFile(mesh, kLargestMesh, over);
        if (!text || over) {
            return dropped(ToolErrorCode::InvalidArguments,
                             over ? "the model is too large for Painter" : "the model could not be read", "pass a simpler model");
        }
        const auto clean = cleanPainterMesh(*text, "model.mtl");
        if (!clean) {
            return dropped(ToolErrorCode::InvalidArguments, clean.error().message, "export the model as OBJ again, with its UVs");
        }
        std::ofstream(ownMesh, std::ios::binary) << clean->obj;
        std::ofstream(runDir / "in" / "model.mtl", std::ios::binary) << clean->materials;
    }
    if (!libraryFile.empty() && !inside(libraryFile, resolvedPath(c.app))) { // the person's library; Painter's own files are in its bundle
        const auto from = openRunFolder(libraryFile.parent_path());
        const auto to = openRunFolder(runDir / "in");
        const Result<void> copied = !from ? Result<void>(std::unexpected(from.error()))
                                    : !to ? Result<void>(std::unexpected(to.error()))
                                          : keepRunFile(*from, libraryFile.filename().string(), *to, libraryFile.filename().string(), "");
        if (!copied) {
            return dropped(ToolErrorCode::Internal, "the material could not be read: " + copied.error().message, "pick another one");
        }
        libraryFile = runDir / "in" / libraryFile.filename();
    }
    const fs::path result = runDir / "result.json";
    const fs::path outRel = fs::path("art") / "work" / asset / "maps";
    const fs::path srcRel = fs::path("art") / "src" / "painter" / (asset + ".spp");
    const fs::path ownSpp = runDir / "save" / (asset + ".spp"); // Studio copies it into the project once Painter has ended
    fs::create_directories(project / "art", ec);
    if (auto to = openArtFolder(project / "art", outRel.lexically_relative("art")); !to) {
        return dropped(ToolErrorCode::Internal, to.error().message, "");
    }
    if (auto ok = clearArtTarget(project, project / srcRel); !ok) {
        return dropped(ToolErrorCode::Internal, ok.error().message, "");
    }
    const ArtFolderState before = scanArtFolder(project);
    const auto began = std::chrono::steady_clock::now();

    // Painter runs as a normal launch, so its mark is in its environment, and only its own programs are stopped by it: what
    // it asks of Creative Cloud's services is the person's.
    const RunProcesses mine{.mark = newRunMark(), .byEnvironment = true, .within = c.app};
    const fs::path bundle = resolvedPath(c.app);
    const auto wall = personalWallProfile({.home = c.home, .job = runDir, .readRoots = {bundle}});
    if (!wall) {
        return dropped(ToolErrorCode::Internal, wall.error().message, "");
    }
    std::ofstream(runDir / "wall.sb") << *wall;
    auto pid = spawnGroup(sandboxedArgv(runDir / "wall.sb", painterArgv(painterExecutable(c.app), c.vramBudgetMb)), runDir, runDir / "painter.log", mine.mark);
    if (!pid) {
        return refused(ToolErrorCode::Internal, pid.error().message);
    }
    {
        const std::lock_guard lock(handleMutex_);
        running_ = *pid;
        runningRun_ = mine;
    }
    json timings = json::object();
    const auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    // Whatever happens from here, Painter ends with the call and nothing half-written stays.
    const auto abandon = [&](ToolErrorCode code, const std::string& message, const std::string& recovery) {
        endGroup(*pid, mine, std::chrono::milliseconds{2000});
        std::vector<std::string> removed;
        for (const ProducedFile& f : producedFiles(project, before, scanArtFolder(project), &removed)) {
            std::error_code rm;
            fs::remove(project / f.path, rm);
        }
        return refused(code, message, recovery, json{{"timings", timings}, {"produced", json::array()}});
    };
    const auto cut = [&] { return cancelled && cancelled(); };

    // ---- ready: the port opens within the deadline, or Painter is waiting on someone ----
    const auto readyBy = std::chrono::steady_clock::now() + c.readyTimeout;
    for (;;) {
        if (cut()) {
            return abandon(ToolErrorCode::Cancelled, "painter.texture was cut off: AV Gen stopped Painter", "do not retry it now");
        }
        int status = 0;
        if (::waitpid(*pid, &status, WNOHANG) == *pid) {
            if (cut()) {
                return abandon(ToolErrorCode::Cancelled, "painter.texture was cut off: AV Gen stopped Painter", "do not retry it now");
            }
            return abandon(ToolErrorCode::Internal, "Painter quit while starting",
                           "open Painter yourself once to see what it needs, then try again");
        }
        if (portOpen(c.port)) {
            break;
        }
        if (std::chrono::steady_clock::now() > readyBy) {
            return abandon(ToolErrorCode::Unavailable,
                           fmt::format("Painter didn't become ready within {} s",
                                       std::chrono::duration_cast<std::chrono::seconds>(c.readyTimeout).count()),
                           "it may be waiting on a prompt (a recovered project, a licence, an update): the person opens "
                           "Painter once, answers it and closes it");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    timings["ready"] = elapsed();

    // ---- the steps ----
    const auto runStep = [&](PainterStep step, json args) -> std::optional<api::CallResult> {
        args["result"] = result.string();
        const auto sent = std::chrono::steady_clock::now();
        auto reply = postScript(c.port, painterStepScript(step, args), std::chrono::milliseconds{60000});
        if (!reply) {
            return abandon(cut() ? ToolErrorCode::Cancelled : ToolErrorCode::Internal,
                           cut() ? "painter.texture was cut off: AV Gen stopped Painter"
                                 : fmt::format("Painter's {} step failed: {}", painterStepName(step), reply.error().message),
                           cut() ? "do not retry it now" : "try again; if it keeps failing, the person opens Painter to look");
        }
        if (const std::string err = painterReplyError(*reply); !err.empty()) {
            return abandon(ToolErrorCode::Internal, fmt::format("Painter's {} step failed: {}", painterStepName(step), err), "");
        }
        const auto by = sent + c.stepTimeout;
        for (;;) {
            const json r = readResult(result);
            if (r.contains("error")) {
                return abandon(ToolErrorCode::Internal, fmt::format("Painter: {}", r.at("error").get<std::string>()),
                               "check the model has UVs and the material name is Painter's");
            }
            if (r.contains(doneKey(step))) {
                timings[painterStepName(step)] =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - sent).count();
                return std::nullopt;
            }
            if (cut()) {
                return abandon(ToolErrorCode::Cancelled, "painter.texture was cut off: AV Gen stopped Painter", "do not retry it now");
            }
            int status = 0;
            if (::waitpid(*pid, &status, WNOHANG) == *pid) {
                return cut() ? abandon(ToolErrorCode::Cancelled, "painter.texture was cut off: AV Gen stopped Painter", "do not retry it now")
                             : abandon(ToolErrorCode::Internal, fmt::format("Painter quit during its {} step", painterStepName(step)), "");
            }
            if (std::chrono::steady_clock::now() > by) {
                return abandon(ToolErrorCode::Busy, fmt::format("Painter's {} step ran too long", painterStepName(step)),
                               "try a smaller size or a simpler model");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    };
    const fs::path exportDir = runDir / "export";
    if (auto r = runStep(PainterStep::Ready, json::object())) {
        return *r;
    }
    if (auto r = runStep(PainterStep::Create, json{{"mesh", ownMesh.string()}, {"size", size}})) {
        return *r;
    }
    if (auto r = runStep(PainterStep::Bake, json{{"size", size}})) {
        return *r;
    }
    if (!name.empty()) {
        if (auto r = runStep(PainterStep::Material, json{{"kind", kind}, {"name", name}, {"file", libraryFile.string()}})) {
            return *r;
        }
    }
    if (auto r = runStep(PainterStep::Export, json{{"folder", exportDir.string()}, {"preset", kExportPreset}, {"size", size}, {"height", true}})) {
        return *r;
    }
    if (auto r = runStep(PainterStep::Save, json{{"spp", ownSpp.string()}})) {
        return *r;
    }
    if (auto r = runStep(PainterStep::Close, json::object())) {
        return *r;
    }
    const json done = readResult(result);
    const std::string heightNote = done.contains("exported") && done.at("exported").is_object()
                                       ? done.at("exported").value("heightNote", std::string{})
                                       : std::string{};
    endGroup(*pid, mine, std::chrono::milliseconds{10000});
    timings["total"] = elapsed();

    // ---- what Painter says it wrote is where it was told to write (ADR-3457) ----
    if (const std::string stray = strayFile(done, exportDir, ownSpp); !stray.empty()) {
        log::warn("ai: Painter says it wrote '{}', outside the folder of its job", stray);
        return dropped(ToolErrorCode::Internal, "Painter wrote a file outside the folder it was given, so nothing of this job was kept",
                       "give the model and its materials plain names and try again; tell the person if it happens again");
    }

    // ---- the maps under the shared names ----
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(exportDir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().extension() == ".png") {
            files.push_back(it->path());
        }
    }
    std::sort(files.begin(), files.end());
    std::set<std::string> sets;
    for (const fs::path& f : files) {
        const std::string stem = f.stem().string();
        const std::string map = painterMapForFile(f.filename().string());
        if (!map.empty()) {
            sets.insert(stem.substr(0, stem.rfind('_')));
        }
    }
    json maps = json::object();
    for (const fs::path& f : files) {
        const std::string map = painterMapForFile(f.filename().string());
        if (map.empty()) {
            continue;
        }
        const std::string stem = f.stem().string();
        const std::string set = stem.substr(0, stem.rfind('_'));
        const std::string out = sets.size() == 1 ? fmt::format("{}_{}.png", asset, map) : fmt::format("{}_{}_{}.png", asset, set, map);
        // Through no link on either side (ai/run_files).
        auto from = openRunFolder(f.parent_path());
        auto to = openArtFolder(project / "art", outRel.lexically_relative("art"));
        const Result<void> kept = !from ? Result<void>(std::unexpected(from.error()))
                                  : !to ? Result<void>(std::unexpected(to.error()))
                                        : keepRunFile(*from, f.filename().string(), *to, out, "");
        if (!kept) {
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}': {}", out, kept.error().message));
        }
        if (sets.size() == 1) {
            maps[map] = (outRel / out).generic_string();
        } else {
            maps[set][map] = (outRel / out).generic_string();
        }
    }
    if (!maps.empty()) {
        auto from = openRunFolder(ownSpp.parent_path());
        auto to = openArtFolder(project / "art", srcRel.parent_path().lexically_relative("art"));
        const Result<void> kept = !from ? Result<void>(std::unexpected(from.error()))
                                  : !to ? Result<void>(std::unexpected(to.error()))
                                        : keepRunFile(*from, ownSpp.filename().string(), *to, srcRel.filename().string(), "");
        if (!kept) {
            return refused(ToolErrorCode::Internal, fmt::format("cannot write '{}': {}", srcRel.generic_string(), kept.error().message));
        }
    }
    fs::remove_all(runDir, ec);
    if (maps.empty()) {
        return refused(ToolErrorCode::Internal, "Painter exported no maps", "check the model has UVs");
    }
    {
        json handoff{{"step", "painter.texture"}, {"asset", asset}, {"mesh", (fs::relative(mesh, root)).generic_string()},
                     {"size", size}, {"maps", maps}, {"normal", "opengl"}, {"source", srcRel.generic_string()}};
        if (!name.empty()) {
            handoff[kind == "smart" ? "smartMaterial" : "material"] = name;
        }
        if (auto to = openArtFolder(project / "art", outRel.lexically_relative("art")); to) {
            (void)keepText(*to, "handoff.json", handoff.dump(2) + "\n", "");
        }
    }
    std::vector<std::string> removed;
    const std::vector<ProducedFile> produced = producedFiles(project, before, scanArtFolder(project), &removed);
    api::CallResult r;
    r.result = json{{"maps", maps},
                    {"folder", outRel.generic_string()},
                    {"source", fs::exists(project / srcRel) ? json(srcRel.generic_string()) : json(nullptr)},
                    {"size", size},
                    {"seconds", timings.value("total", 0.0)},
                    {"timings", timings},
                    {"painterVersion", done.value("ready", std::string{})},
                    {"produced", producedJson(produced)},
                    {"removed", removed}};
    if (!heightNote.empty()) {
        r.result["heightNote"] = heightNote;
    }
    std::string list;
    for (const auto& [k, v] : maps.items()) {
        list += (list.empty() ? "" : ", ") + k;
    }
    r.summary = fmt::format("textured {} in Painter in {:.0f} s: {}", asset, timings.value("total", 0.0), list);
    return r;
}

} // namespace avgen::ai
