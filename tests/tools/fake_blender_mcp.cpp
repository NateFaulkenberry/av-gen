// A stand-in for `blender-mcp` and for Blender (ADR-2419), for the art lane's tests. It runs under the lane's real
// sandbox profile, so what its "scripts" may touch is exactly what a Blender script could.
//
// A line holding `save_as_mainfile(filepath="<path>"` (Studio's epilogue after every blender.run) writes a stand-in
// .blend there, unless a `fail` came first.
//
// As blender-mcp (no arguments): MCP over stdio. `initialize`, `tools/list` (the nine background tools the lane maps and
// two interactive ones it must not; started as `blender-mcp-omit-<tool>`, it leaves that one out), `tools/call`. `execute_blender_code_for_cli` reads the script after
// the lane's prelude marker one line at a time:
//
//   write <path> <text>    create or overwrite a file              read <path>      open it for reading, then close it
//   list <path>            open a folder and read its entries       connect <port>   TCP to 127.0.0.1:<port>
//   exec <path>            spawn a program                          sleep <ms>
//   blender <ms> <file>    start a child process (as Blender starts helpers), write "<this pid> <child pid>"
//                          to <file>, and wait for the child, which sleeps <ms>
//   usebpy                 fail with "name 'bpy' is not defined" unless the prelude imported bpy (the CLI namespace is empty)
//   signal <pid>           a null signal (kill 0) to a process outside the run
//   selfsignal             fork a child and kill it: the run's own processes stay signalable
//   detach <setsid|double|hop> <file>   start a process that leaves the run's process group (tests/tools/detach.hpp) and
//                          write its pid to <file>
//   launch <app>           ask Launch Services to open an application bundle, as a script could through ctypes
//   fail <message>         answer as a failed tool call (isError)
//   crash <signal> [nofile]  as Blender crashing: write a crash report in TMPDIR (unless `nofile`) and die from that signal
//   symlink <target> <path> make a symbolic link at <path>
//   plant <result|source> <symlink|hardlink|fifo> <target>   as the run ends, replace the run's result file (a direct
//                          run, or Houdini's) or the source scene Studio's epilogue saved with a link to <target> (or a
//                          pipe nobody writes to)
//   glb <path> <r g b> [<er eg eb>]   write a valid GLB: one tall box (an obelisk), that base colour and emission
//   png <path> <r g b>     write a valid 96x160 PNG: a vertical gradient from that colour (0..255) to a darker one
//
// A glb or png path that does not start with '/' is the art folder's, as the lane's prelude makes it the working folder (its
// `AVGEN_ART = "..."` line is read for it, and its out/ and preview/ folders are made as the prelude makes them). The
// demo driver's script (tests/data/studio/c2-demo.ai-script.json) writes its parts this way.
//
// and answers {prelude, blendFile, steps: [{op, path, ok, errno}]}. A `read` never reads a byte: it proves whether the
// sandbox let the file open, and nothing of a file's contents can leave this process.
//
// As Blender run by Studio itself (`--background ... [<file>.blend] --python <run.py>`, ADR-3155): reads Studio's run.py
// for the job file and the result file (its `_AVGEN_JOB = "..."` and `_AVGEN_RESULT = "..."` lines), runs the job as
// `execute_blender_code_for_cli` above, and writes the result file as run.py does: {"ok": true, "result": {prelude,
// blendFile, blendFileExists, steps, result?}} or {"ok": false, "error": ...}.

//
// As Houdini's hython (`<runner.py> <request.json>`, ADR-3092): reads the request Studio wrote ({mode, code, result, art,
// hip}), runs the script file in the same language, and writes the runner's result.json: {ok, result: {steps},
// error, capabilities, version, session: {pid, calls}}. As a session (`<runner.py> --serve`), it reads one request path
// per line on descriptor 3 and answers each the same way, keeping its variables between them, until stdin closes. The licence is the word in a file `fake-licence` beside the executable it was started
// as: `apprentice` (the default: no glTF export), `indie` (glTF allowed), or `none` (prints Houdini's no-licence line and
// exits 3, as hython does). Given `saveHip`, a finished script's scene is "saved" there with the licence's extension
// (.hipnc, .hiplc, .hip) and reported as `hipSaved`. Three more ops, for Houdini's scripts:
//
//   obj <path>             write a small valid OBJ (a box); a relative path is the art folder's
//   env <NAME>             report an environment variable's value (in the step's "value")
//   gpu                    open the GPU (IOKit, the first IOAccelerator): the sandbox decides
//   need <path>            fail unless the file is there (a step that needs an earlier one's output); relative: the art
//                          folder's
//   setvar <name> <value>  keep a value for the session's later calls     getvar <name>  report it (fails when unset)
//   needvar <name>         fail unless an earlier call of this session set it
//   volume <asset>         write art/out/<asset>.density.f32 (an 8^3 ball) and <asset>.volume.json, as
//                          avgen_export_volume does
//   volumeframes <asset> <count>  write art/out/<asset>.density.f32 (count 8^3 frames: a ball whose centre moves along +x
//                          one cell a frame) and <asset>.volume.json, as avgen_export_volume does with a frame range
//   pieces <asset> <count> <frames>  write work/<asset>/<asset>_pieces.obj (count unit boxes along x, a group each) and
//                          out/<asset>.motion.json (every piece falls a metre over the frames), as avgen_export_pieces does
//   points <path> <count>  write a placements file ({"points": [[px..sz] x count]}); a relative path is the art folder's
//   pid                    report this process's pid                       die <code>     exit at once, mid-call

#include "detach.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using nlohmann::json;

namespace {

const char* kMarker = "# ---- the art agent's script ----\n";

const std::vector<std::string>& toolNames() {
    static const std::vector<std::string> names{
        "execute_blender_code_for_cli", "get_blendfile_summary_datablocks_for_cli", "get_blendfile_summary_missing_files_for_cli",
        "get_blendfile_summary_of_linked_libraries_for_cli", "get_blendfile_summary_path_info_for_cli",
        "get_blendfile_summary_usage_guess_for_cli", "search_api_docs", "search_manual_docs", "get_python_api_docs",
        // The interactive tools the lane must never re-offer.
        "execute_blender_code", "get_screenshot_of_window_as_image"};
    return names;
}

std::string errnoName(int e) {
    switch (e) {
    case EPERM: return "EPERM";
    case EACCES: return "EACCES";
    case ENOENT: return "ENOENT";
    case ECONNREFUSED: return "ECONNREFUSED";
    default: return std::to_string(e);
    }
}

json step(const std::string& op, const std::string& path, bool ok, int err) {
    json s{{"op", op}, {"path", path}, {"ok", ok}};
    if (!ok) {
        s["errno"] = errnoName(err);
    }
    return s;
}

std::string gArtFolder; // the prelude's AVGEN_ART, for relative paths
std::string gSourceFile; // where Studio's epilogue saved the scene in this run (empty: it did not)
std::string gResultFile; // where a direct run writes its result (empty as blender-mcp)
// `plant`: links left in place of a file Studio reads after the run, applied as the run ends: {what, how, target}.
std::vector<std::array<std::string, 3>> gPlants;
std::map<std::string, std::string> gVars; // setvar/getvar: what survives between the calls of one hython session

std::string resolved(const std::string& path) {
    if (path.empty() || path.front() == '/' || gArtFolder.empty()) {
        return path;
    }
    return gArtFolder + "/" + path;
}

void putU32(std::string& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
    }
}
void putF32(std::string& out, float f) {
    std::uint32_t v = 0;
    std::memcpy(&v, &f, 4);
    putU32(out, v);
}

// One box, 0.6 x 3 x 0.6 standing on y = 0, with per-face normals: 24 vertices, 36 indices.
std::string glbBytes(const std::string& name, const float base[3], const float emissive[3]) {
    const float hx = 0.3f;
    const float hz = 0.3f;
    const float y0 = 0.0f;
    const float y1 = 3.0f;
    struct Face {
        float n[3];
        float v[4][3];
    };
    const Face faces[6] = {
        {{1, 0, 0}, {{hx, y0, -hz}, {hx, y1, -hz}, {hx, y1, hz}, {hx, y0, hz}}},
        {{-1, 0, 0}, {{-hx, y0, hz}, {-hx, y1, hz}, {-hx, y1, -hz}, {-hx, y0, -hz}}},
        {{0, 1, 0}, {{-hx, y1, -hz}, {-hx, y1, hz}, {hx, y1, hz}, {hx, y1, -hz}}},
        {{0, -1, 0}, {{-hx, y0, hz}, {-hx, y0, -hz}, {hx, y0, -hz}, {hx, y0, hz}}},
        {{0, 0, 1}, {{hx, y0, hz}, {hx, y1, hz}, {-hx, y1, hz}, {-hx, y0, hz}}},
        {{0, 0, -1}, {{-hx, y0, -hz}, {-hx, y1, -hz}, {hx, y1, -hz}, {hx, y0, -hz}}},
    };
    std::string bin;
    for (const Face& f : faces) { // positions
        for (const auto& v : f.v) {
            putF32(bin, v[0]);
            putF32(bin, v[1]);
            putF32(bin, v[2]);
        }
    }
    const std::size_t normalsAt = bin.size();
    for (const Face& f : faces) {
        for (int k = 0; k < 4; ++k) {
            putF32(bin, f.n[0]);
            putF32(bin, f.n[1]);
            putF32(bin, f.n[2]);
        }
    }
    const std::size_t indicesAt = bin.size();
    std::string idx;
    for (std::uint16_t face = 0; face < 6; ++face) {
        const std::uint16_t b = static_cast<std::uint16_t>(face * 4);
        for (const std::uint16_t k : {b, static_cast<std::uint16_t>(b + 2), static_cast<std::uint16_t>(b + 1), b,
                                      static_cast<std::uint16_t>(b + 3), static_cast<std::uint16_t>(b + 2)}) {
            idx.push_back(static_cast<char>(k & 0xffu));
            idx.push_back(static_cast<char>(k >> 8));
        }
    }
    bin += idx;
    while (bin.size() % 4 != 0) {
        bin.push_back('\0');
    }
    const json gltf{
        {"asset", {{"version", "2.0"}, {"generator", "avgen fake blender-mcp"}}},
        {"scene", 0},
        {"scenes", json::array({{{"nodes", json::array({0})}}})},
        {"nodes", json::array({{{"name", name}, {"mesh", 0}}})},
        {"meshes", json::array({{{"name", name},
                                  {"primitives", json::array({{{"attributes", {{"POSITION", 0}, {"NORMAL", 1}}},
                                                               {"indices", 2},
                                                               {"material", 0}}})}}})},
        {"materials", json::array({{{"name", name + "_mat"},
                                    {"pbrMetallicRoughness", {{"baseColorFactor", {base[0], base[1], base[2], 1.0}},
                                                              {"metallicFactor", 0.0},
                                                              {"roughnessFactor", 0.85}}},
                                    {"emissiveFactor", {emissive[0], emissive[1], emissive[2]}}}})},
        {"buffers", json::array({{{"byteLength", bin.size()}}})},
        {"bufferViews", json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", normalsAt}, {"target", 34962}},
                                     {{"buffer", 0}, {"byteOffset", normalsAt}, {"byteLength", indicesAt - normalsAt}, {"target", 34962}},
                                     {{"buffer", 0}, {"byteOffset", indicesAt}, {"byteLength", 72}, {"target", 34963}}})},
        {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 24}, {"type", "VEC3"},
                                    {"min", {-hx, y0, -hz}}, {"max", {hx, y1, hz}}},
                                   {{"bufferView", 1}, {"componentType", 5126}, {"count", 24}, {"type", "VEC3"}},
                                   {{"bufferView", 2}, {"componentType", 5123}, {"count", 36}, {"type", "SCALAR"}}})}};
    std::string text = gltf.dump();
    while (text.size() % 4 != 0) {
        text.push_back(' ');
    }
    std::string out = "glTF";
    putU32(out, 2);
    putU32(out, static_cast<std::uint32_t>(12 + 8 + text.size() + 8 + bin.size()));
    putU32(out, static_cast<std::uint32_t>(text.size()));
    putU32(out, 0x4E4F534Au); // JSON
    out += text;
    putU32(out, static_cast<std::uint32_t>(bin.size()));
    putU32(out, 0x004E4942u); // BIN
    out += bin;
    return out;
}

std::uint32_t crc32(const std::string& data, std::uint32_t crc = 0xffffffffu) {
    for (const char ch : data) {
        crc ^= static_cast<unsigned char>(ch);
        for (int k = 0; k < 8; ++k) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}
void putBE(std::string& out, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) {
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
    }
}
void pngChunk(std::string& out, const char* type, const std::string& data) {
    putBE(out, static_cast<std::uint32_t>(data.size()));
    const std::string body = std::string(type, 4) + data;
    out += body;
    putBE(out, crc32(body) ^ 0xffffffffu);
}

// An RGB PNG with stored (uncompressed) deflate blocks: no zlib needed, and every decoder reads it.
std::string pngBytes(int r, int g, int b) {
    const int w = 96;
    const int h = 160;
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0'); // filter: none
        const double t = 1.0 - 0.6 * y / (h - 1);
        for (int x = 0; x < w; ++x) {
            const bool seam = std::abs(x - w / 2) < 3 && (y / 12) % 2 == 0;
            raw.push_back(static_cast<char>(seam ? 40 : static_cast<int>(r * t)));
            raw.push_back(static_cast<char>(seam ? 230 : static_cast<int>(g * t)));
            raw.push_back(static_cast<char>(seam ? 255 : static_cast<int>(b * t)));
        }
    }
    std::string z = "\x78\x01";
    for (std::size_t at = 0; at < raw.size();) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? '\x01' : '\x00');
        z.push_back(static_cast<char>(n & 0xffu));
        z.push_back(static_cast<char>(n >> 8));
        z.push_back(static_cast<char>(~n & 0xffu));
        z.push_back(static_cast<char>((~n >> 8) & 0xffu));
        z.append(raw, at, n);
        at += n;
    }
    std::uint32_t a = 1;
    std::uint32_t bsum = 0;
    for (const char ch : raw) {
        a = (a + static_cast<unsigned char>(ch)) % 65521u;
        bsum = (bsum + a) % 65521u;
    }
    putBE(z, (bsum << 16) | a);
    std::string out = "\x89PNG\r\n\x1a\n";
    std::string ihdr;
    putBE(ihdr, w);
    putBE(ihdr, h);
    ihdr += std::string("\x08\x02\x00\x00\x00", 5); // 8-bit RGB
    pngChunk(out, "IHDR", ihdr);
    pngChunk(out, "IDAT", z);
    pngChunk(out, "IEND", "");
    return out;
}

bool writeFile(const std::string& path, const std::string& bytes, int& err) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    err = errno;
    if (fd < 0 && err == ENOENT) { // the folder is not there yet (a script's makedirs): make it, then try once more
        for (std::size_t at = path.find('/', 1); at != std::string::npos; at = path.find('/', at + 1)) {
            ::mkdir(path.substr(0, at).c_str(), 0755);
        }
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        err = errno;
    }
    if (fd < 0) {
        return false;
    }
    (void)!::write(fd, bytes.data(), bytes.size());
    ::close(fd);
    return true;
}

// The script's `result` as the fake models the real server: it needs an object to return as structured content.
json gResult;
bool gResultSet = false;
// Whether the prelude put `bpy` in the script's namespace: the real CLI path runs `exec(code, {'result': {}})`, nothing
// pre-imported, so a script that uses bpy without importing it fails with "name 'bpy' is not defined".
bool gBpyImported = false;
bool gResultBad = false;

json runScript(const std::string& script, bool& failed, std::string& failure) {
    json steps = json::array();
    std::istringstream lines(script);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string op;
        words >> op;
        // An indented line is the body of Python the fake does not run (Studio's epilogues), not one of its ops.
        if (op.empty() || op[0] == '#' || line[0] == ' ' || line[0] == '\t') {
            continue;
        }
        // Studio's epilogue (ADR-3091): `...save_as_mainfile(filepath="<path>", ...)` saves the scene, unless the
        // script failed first (Python would never reach it).
        if (const auto at = line.find("save_as_mainfile(filepath=\""); at != std::string::npos) {
            if (!failed) {
                const std::size_t from = at + std::string("save_as_mainfile(filepath=\"").size();
                const std::string file = line.substr(from, line.find('"', from) - from);
                int err = 0;
                const bool ok = writeFile(file, "BLENDER-v405 fake scene\n", err);
                steps.push_back(step("save", file, ok, err));
                gSourceFile = file;
            }
            continue;
        }
        std::string arg;
        words >> arg;
        if (op == "glb" || op == "png" || op == "obj" || op == "need" || op == "points") { // these take art-relative paths; the others are as they were
            arg = resolved(arg);
        }
        if (op == "glb") {
            float base[3] = {0.5f, 0.5f, 0.5f};
            float emissive[3] = {0.0f, 0.0f, 0.0f};
            words >> base[0] >> base[1] >> base[2];
            if (!(words >> emissive[0] >> emissive[1] >> emissive[2])) {
                emissive[0] = emissive[1] = emissive[2] = 0.0f;
            }
            std::string stem = arg.substr(arg.find_last_of('/') + 1);
            stem = stem.substr(0, stem.find('.'));
            int err = 0;
            const bool ok = writeFile(arg, glbBytes(stem, base, emissive), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "png") {
            int r = 128;
            int g = 128;
            int b = 128;
            words >> r >> g >> b;
            int err = 0;
            const bool ok = writeFile(arg, pngBytes(r, g, b), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "obj") {
            const std::string text = "# avgen fake hython\no box\nv -0.5 0 -0.5\nv 0.5 0 -0.5\nv 0.5 0 0.5\nv -0.5 0 0.5\n"
                                     "v -0.5 1 -0.5\nv 0.5 1 -0.5\nv 0.5 1 0.5\nv -0.5 1 0.5\n"
                                     "f 1 2 3 4\nf 8 7 6 5\nf 1 5 6 2\nf 2 6 7 3\nf 3 7 8 4\nf 4 8 5 1\n";
            const std::string dir = arg.substr(0, arg.find_last_of('/'));
            ::mkdir(dir.c_str(), 0755);
            int err = 0;
            const bool ok = writeFile(arg, text, err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "need") {
            struct stat st {};
            const bool ok = ::stat(arg.c_str(), &st) == 0 && S_ISREG(st.st_mode);
            steps.push_back(step(op, arg, ok, ENOENT));
            if (!ok) {
                failed = true;
                failure = "the file " + arg + " is not there";
            }
        } else if (op == "setvar") {
            std::string value;
            words >> value;
            gVars[arg] = value;
            steps.push_back(step(op, arg, true, 0));
        } else if (op == "getvar") {
            const auto it = gVars.find(arg);
            json st = step(op, arg, it != gVars.end(), ENOENT);
            st["value"] = it != gVars.end() ? it->second : std::string();
            steps.push_back(st);
        } else if (op == "points") {
            // Placements for a scatter, as avgen_export_points writes them: <count> along X, two metres apart.
            std::string count;
            words >> count;
            json pts = json::array();
            for (int i = 0; i < std::max(1, std::atoi(count.c_str())); ++i) {
                pts.push_back(json::array({2.0 * i, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0}));
            }
            int err = 0;
            const bool ok = writeFile(arg, json{{"points", pts}, {"units", "metres"}, {"upAxis", "Y"}}.dump(), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "volume") {
            // A volume as avgen_export_volume writes one: an 8^3 ball of density 1 in [-4, 4]^3, and its description.
            const std::string out = gArtFolder.empty() ? std::string("out") : gArtFolder + "/out";
            std::vector<float> v;
            for (int k = 0; k < 8; ++k) {
                for (int j = 0; j < 8; ++j) {
                    for (int i = 0; i < 8; ++i) {
                        const float x = (i + 0.5f) / 8.0f - 0.5f, y = (j + 0.5f) / 8.0f - 0.5f, z = (k + 0.5f) / 8.0f - 0.5f;
                        v.push_back(x * x + y * y + z * z < 0.16f ? 1.0f : 0.0f);
                    }
                }
            }
            const std::string raw = out + "/" + arg + ".density.f32";
            int err = 0;
            bool ok = writeFile(raw, std::string(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(float)), err);
            const std::string rel = "art/out/" + arg + ".density.f32";
            const json desc{{"asset", arg}, {"resolution", {8, 8, 8}}, {"boundsMin", {-4, -4, -4}}, {"boundsMax", {4, 4, 4}},
                            {"file", rel}, {"format", "float32"}, {"peak", 1.0},
                            {"grid", {{"name", arg}, {"mode", "scalar"}, {"resolution", {8, 8, 8}},
                                      {"boundsMin", {-4, -4, -4}}, {"boundsMax", {4, 4, 4}}, {"initialFile", rel}}},
                            {"field", {{"name", arg + "Density"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", arg}}}}},
                            {"environment", {{"volumeDensityField", arg + "Density"}, {"volumeDensity", 1.0}, {"fogHeightFalloff", 0.0}}},
                            {"volume", {{"id", arg}, {"type", "volume"}, {"name", arg}, {"owner", {{"kind", "world"}}},
                                        {"timing", {{"fadeIn", 0.0}, {"fadeOut", 0.0}}},
                                        {"parameters", {{"centerX", 0.0}, {"centerY", 0.0}, {"centerZ", 0.0}, {"sizeX", 8.0},
                                                        {"sizeY", 8.0}, {"sizeZ", 8.0}, {"density", 1.0},
                                                        {"grid", arg + "Density"}, {"temperatureGrid", ""}}}}}};
            ok = ok && writeFile(out + "/" + arg + ".volume.json", desc.dump(1), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "volumeframes") {
            // ADR-3148: a sequence as avgen_export_volume(frames=...) writes one: `count` frames of an 8^3 ball in
            // [-4, 4]^3 whose centre is cell 2 + f on x in frame f, back to back in one file, and its description.
            const std::string asset = arg;
            int count = 0;
            words >> count;
            const std::string out = gArtFolder.empty() ? std::string("out") : gArtFolder + "/out";
            std::vector<float> v;
            for (int f = 0; f < count; ++f) {
                for (int k = 0; k < 8; ++k) {
                    for (int j = 0; j < 8; ++j) {
                        for (int i = 0; i < 8; ++i) {
                            const float x = i - (2.0f + f), y = j - 3.5f, z = k - 3.5f;
                            v.push_back(x * x + y * y + z * z < 4.0f ? 1.0f : 0.0f);
                        }
                    }
                }
            }
            const std::string raw = out + "/" + asset + ".density.f32";
            int err = 0;
            bool ok = count > 1 &&
                      writeFile(raw, std::string(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(float)), err);
            const std::string rel = "art/out/" + asset + ".density.f32";
            const json grid{{"name", asset},         {"mode", "scalar"},          {"resolution", {8, 8, 8}},
                            {"boundsMin", {-4, -4, -4}}, {"boundsMax", {4, 4, 4}}, {"framesFile", rel},
                            {"frameCount", count},   {"frameRate", 24.0}};
            const json desc{{"asset", asset}, {"resolution", {8, 8, 8}}, {"boundsMin", {-4, -4, -4}}, {"boundsMax", {4, 4, 4}},
                            {"file", rel}, {"format", "float32"}, {"frames", count}, {"fps", 24.0}, {"peak", 1.0},
                            {"grid", grid},
                            {"field", {{"name", asset + "Density"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", asset}}}}},
                            {"environment", {{"volumeDensityField", asset + "Density"}, {"volumeDensity", 1.0}, {"fogHeightFalloff", 0.0}}},
                            {"volume", {{"id", asset}, {"type", "volume"}, {"name", asset}, {"owner", {{"kind", "world"}}},
                                        {"timing", {{"fadeIn", 0.0}, {"fadeOut", 0.0}}},
                                        {"parameters", {{"centerX", 0.0}, {"centerY", 0.0}, {"centerZ", 0.0}, {"sizeX", 8.0},
                                                        {"sizeY", 8.0}, {"sizeZ", 8.0}, {"density", 1.0},
                                                        {"grid", asset + "Density"}, {"temperatureGrid", ""}}}}}};
            ok = ok && writeFile(out + "/" + asset + ".volume.json", desc.dump(1), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "pieces") {
            // ADR-3149: rigid pieces as avgen_export_pieces writes them.
            const std::string asset = arg;
            int count = 0;
            int frames = 0;
            words >> count >> frames;
            const std::string art = gArtFolder.empty() ? std::string(".") : gArtFolder;
            std::string obj = "# avgen fake hython\n";
            json pieces = json::array();
            for (int p = 0; p < count; ++p) {
                const float x = 2.0f * static_cast<float>(p);
                obj += "g piece_" + std::to_string(p) + "\n";
                for (int c = 0; c < 8; ++c) {
                    obj += "v " + std::to_string(x - 0.5f + static_cast<float>(c & 1)) + " " +
                           std::to_string(static_cast<float>((c >> 1) & 1)) + " " +
                           std::to_string(-0.5f + static_cast<float>((c >> 2) & 1)) + "\n";
                }
                const int b = 8 * p + 1;
                obj += "f " + std::to_string(b) + " " + std::to_string(b + 1) + " " + std::to_string(b + 3) + " " +
                       std::to_string(b + 2) + "\n";
                pieces.push_back({{"name", "piece" + std::to_string(p)}, {"bone", "piece_" + std::to_string(p)},
                                  {"pivot", {x, 0.5, 0.0}}, {"points", 8}});
            }
            json tracks = json::array();
            for (int f = 0; f < frames; ++f) {
                json row = json::array();
                const double drop = frames > 1 ? -static_cast<double>(f) / (frames - 1) : 0.0;
                for (int p = 0; p < count; ++p) {
                    row.push_back({0.0, drop, 0.0, 0.0, 0.0, 0.0, 1.0});
                }
                tracks.push_back(row);
            }
            int err = 0;
            ::mkdir((art + "/work").c_str(), 0755); // the real helper makes its work folder
            ::mkdir((art + "/work/" + asset).c_str(), 0755);
            bool ok = count > 0 && frames > 1 && writeFile(art + "/work/" + asset + "/" + asset + "_pieces.obj", obj, err);
            const json motion{{"asset", asset}, {"fps", 24.0}, {"frames", frames}, {"firstFrame", 1}, {"units", "metres"},
                              {"upAxis", "Y"}, {"obj", "art/work/" + asset + "/" + asset + "_pieces.obj"},
                              {"pieces", pieces}, {"tracks", tracks}};
            ok = ok && writeFile(art + "/out/" + asset + ".motion.json", motion.dump(), err);
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "needvar") {
            const bool there = gVars.contains(arg);
            steps.push_back(step(op, arg, there, ENOENT));
            if (!there) {
                failed = true;
                failure = "no variable '" + arg + "': the scene of an earlier run is not here";
            }
        } else if (op == "pid") {
            json st = step(op, "self", true, 0);
            st["value"] = std::to_string(::getpid());
            steps.push_back(st);
        } else if (op == "crash") {
            std::string how;
            words >> how;
            if (const char* tmp = std::getenv("TMPDIR"); tmp != nullptr && how != "nofile") {
                const std::string report =
                    "# Blender 5.2.1, Commit date: 2026-08-24 16:50, Hash 0000000000\n"
                    "bpy.ops.object.bake(type='EMIT')  # Operator\n\n"
                    "# backtrace\n"
                    "0   Blender                             0x0000000105898878 _ZN7blender33BLI_system_backtrace_with_os_infoEP7__sFILEPKv + 56\n"
                    "1   Blender                             0x0000000104f96f6c _ZN7blenderL19sig_handle_crash_fnEi + 84\n"
                    "2   libsystem_platform.dylib            0x000000019fd12144 _sigtramp + 56\n"
                    "3   Blender                             0x00000001084189a0 _ZN3cclL21svm_node_attr_surfaceEPKNS_22ThreadKernelGlobalsCPUEPNS_10ShaderDataEPfRKNS_11SVMNodeAttrE + 1396\n"
                    "4   Blender                             0x000000010843f3f0 _ZN3cclL17integrate_surfaceILj1979EEEiPKNS_22ThreadKernelGlobalsCPUE + 2676\n"
                    "\n# Python backtrace\n";
                int err = 0;
                writeFile(std::string(tmp) + "blender.crash.txt", report, err);
            }
            std::cout << "Fra:1 baking\n" << std::flush;
            ::signal(std::atoi(arg.c_str()), SIG_DFL);
            ::raise(std::atoi(arg.c_str()));
        } else if (op == "die") {
            std::cout.flush();
            ::_exit(std::atoi(arg.c_str()));
        } else if (op == "env") {
            const char* v = std::getenv(arg.c_str());
            json st = step(op, arg, v != nullptr, ENOENT);
            st["value"] = v != nullptr ? std::string(v) : std::string();
            steps.push_back(st);
        } else if (op == "gpu") {
#if defined(__APPLE__)
            const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
            io_connect_t connect = 0;
            const kern_return_t kr = service != 0 ? IOServiceOpen(service, mach_task_self(), 0, &connect) : KERN_FAILURE;
            if (connect != 0) {
                IOServiceClose(connect);
            }
            if (service != 0) {
                IOObjectRelease(service);
            }
            json st = step(op, "IOAccelerator", kr == KERN_SUCCESS, EPERM);
            st["found"] = service != 0;
            steps.push_back(st);
#else
            steps.push_back(step(op, "IOAccelerator", false, ENOENT));
#endif
        } else if (op == "write") {
            std::string text;
            std::getline(words, text);
            const int fd = ::open(arg.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            const int err = errno;
            if (fd >= 0) {
                (void)!::write(fd, text.data(), text.size());
                ::close(fd);
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "read") {
            const int fd = ::open(arg.c_str(), O_RDONLY);
            const int err = errno;
            if (fd >= 0) {
                ::close(fd); // opened, never read
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "list") {
            DIR* d = ::opendir(arg.c_str());
            int err = errno;
            bool ok = d != nullptr;
            if (d != nullptr) {
                errno = 0;
                (void)::readdir(d); // the read is what file-read-data guards on a folder
                err = errno;
                ok = err == 0;
                ::closedir(d);
            }
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "connect") {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            int err = errno;
            bool ok = false;
            if (fd >= 0) {
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(static_cast<std::uint16_t>(std::atoi(arg.c_str())));
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
                err = errno;
                ::close(fd);
            }
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "exec") {
            pid_t pid = -1;
            char* argv[] = {arg.data(), nullptr};
            const int rc = ::posix_spawn(&pid, arg.c_str(), nullptr, nullptr, argv, environ);
            int status = 0;
            if (rc == 0) {
                ::waitpid(pid, &status, 0);
            }
            // sandbox-exec's exec deny surfaces as the child's exec failing: spawn reports it, or the child exits 127.
            const bool ok = rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) != 127;
            steps.push_back(step(op, arg, ok, rc != 0 ? rc : EPERM));
        } else if (op == "signal") {
            // A null signal to a process outside the run: the sandbox decides whether it may reach it at all.
            const bool ok = ::kill(static_cast<pid_t>(std::atoi(arg.c_str())), 0) == 0;
            steps.push_back(step(op, arg, ok, errno));
        } else if (op == "selfsignal") {
            // The run's own child (as Blender is blender-mcp's): it must stay killable from inside the sandbox.
            const pid_t child = ::fork();
            if (child == 0) {
                std::this_thread::sleep_for(std::chrono::seconds(30));
                ::_exit(0);
            }
            const bool ok = child > 0 && ::kill(child, SIGKILL) == 0;
            const int err = errno;
            int status = 0;
            if (child > 0) {
                ::waitpid(child, &status, 0);
            }
            steps.push_back(step(op, "child", ok, err));
        } else if (op == "detach") {
            std::string file;
            words >> file;
            detach(arg, file);
            steps.push_back(step(op, file, true, 0));
        } else if (op == "launch") {
#if defined(__APPLE__)
            const CFURLRef url = CFURLCreateFromFileSystemRepresentation(
                nullptr, reinterpret_cast<const UInt8*>(arg.data()), static_cast<CFIndex>(arg.size()), true);
            const OSStatus status = LSOpenCFURLRef(url, nullptr);
            CFRelease(url);
            steps.push_back(step(op, arg, status == noErr, static_cast<int>(status)));
#else
            steps.push_back(step(op, arg, false, ENOENT));
#endif
        } else if (op == "sleep") {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(arg.c_str())));
            steps.push_back(step(op, arg, true, 0));
        } else if (op == "blender") {
            std::string file;
            words >> file;
            const int ms = std::atoi(arg.c_str());
            const pid_t child = ::fork();
            if (child == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                ::_exit(0);
            }
            const std::string pids = std::to_string(::getpid()) + " " + std::to_string(child) + "\n";
            const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                (void)!::write(fd, pids.data(), pids.size());
                ::close(fd);
            }
            int status = 0;
            ::waitpid(child, &status, 0);
            steps.push_back(step(op, file, true, 0));
        } else if (op == "result" || op == "resultbad") {
            // `result = <json>` in the script; `resultbad` is a value json cannot hold (a set, a bpy object).
            std::string rest;
            std::getline(words, rest);
            gResult = op == "result" ? json::parse(arg + rest, nullptr, false) : json(nullptr);
            if (gResult.is_discarded()) {
                gResult = nullptr;
            }
            gResultBad = op == "resultbad";
            gResultSet = true;
        } else if (op == "symlink") {
            std::string path;
            words >> path;
            const bool ok = ::symlink(arg.c_str(), path.c_str()) == 0;
            steps.push_back(step(op, path, ok, errno));
        } else if (op == "plant") {
            // `plant <result|source> <symlink|hardlink> <target>`: as the run ends, that file is replaced by a link to
            // `target` (as a save_post handler or an atexit hook could do), for Studio to refuse to follow.
            std::string how;
            std::string target;
            words >> how >> target;
            gPlants.push_back({arg, how, target});
        } else if (op == "usebpy") {
            if (!gBpyImported) {
                failed = true;
                failure = "Blender error: name 'bpy' is not defined";
            }
        } else if (op == "fail") {
            failed = true;
            std::getline(words, failure);
            failure = arg + failure;
        }
    }
    return steps;
}

// One `execute_blender_code_for_cli` (or one direct run): the lane's prelude, the agent's script and Studio's epilogues
// in `code`; answers {prelude, blendFile, blendFileExists, steps, result?}, or sets `failed`.
json executeCode(const std::string& code, const std::string& blendFile, bool& failed, std::string& failure) {
    const std::size_t at = code.find(kMarker);
    std::string script = at == std::string::npos ? code : code.substr(at + std::strlen(kMarker));
    // Studio runs the agent's script from a string so an error names its line: unwrap it.
    if (script.starts_with("_avgen_script = ")) {
        const std::size_t eol = script.find('\n');
        const json literal = json::parse(script.substr(16, eol - 16), nullptr, false);
        // The wrapper's last line ends "from None"; Studio's epilogues follow it.
        const std::size_t end = script.find(") from None\n", eol);
        const std::string after = end == std::string::npos ? std::string{} : script.substr(end + 12);
        if (literal.is_string()) {
            script = literal.get<std::string>() + "\n" + after;
        }
    }
    gArtFolder.clear();
    gSourceFile.clear();
    gPlants.clear();
    if (const std::size_t art = code.find("AVGEN_ART = \""); art != std::string::npos && art < at) {
        const std::size_t from = art + std::strlen("AVGEN_ART = \"");
        gArtFolder = code.substr(from, code.find('"', from) - from);
        ::mkdir((gArtFolder + "/out").c_str(), 0755);
        ::mkdir((gArtFolder + "/preview").c_str(), 0755);
    }
    gResultSet = gResultBad = false;
    gBpyImported = at != std::string::npos && code.substr(0, at).find("\nimport bpy, bmesh, mathutils\n") != std::string::npos;
    json steps = runScript(script, failed, failure);
    // Studio's normaliser (appended to the script) wraps a value that is not a dict; without it the
    // real server answers a non-object result with an error.
    const bool normalised = code.find("_avgen_value") != std::string::npos;
    json resultOut;
    if (!failed && gResultSet) {
        if (gResultBad && normalised) {
            failed = true;
            failure = "result is not JSON-serializable: Object of type set is not JSON serializable";
        } else if (gResultBad || (!gResult.is_object() && !normalised)) {
            failed = true;
            failure = "structuredContent must be an object";
        } else {
            resultOut = gResult.is_object() ? gResult : json{{"_avgen_value", gResult}};
        }
    }
    json out{{"prelude", at != std::string::npos && code.find("compute_device_type = \"NONE\"") != std::string::npos},
             {"blendFile", blendFile},
             {"blendFileExists", !blendFile.empty() && ::access(blendFile.c_str(), F_OK) == 0},
             {"steps", steps}};
    if (!resultOut.is_null()) {
        out["result"] = resultOut;
    }
    if (failed) {
        out = json{{"error", failure}};
    }
    return out;
}

void plantAt(const std::string& file, const std::string& how, const std::string& target) {
    ::unlink(file.c_str());
    if (how == "hardlink") {
        (void)::link(target.c_str(), file.c_str());
    } else if (how == "fifo") {
        (void)::mkfifo(file.c_str(), 0600);
    } else {
        (void)::symlink(target.c_str(), file.c_str());
    }
}

// The links `plant` asked for, now that the run's files are written.
void applyPlants() {
    for (const auto& [what, how, target] : gPlants) {
        const std::string& file = what == "result" ? gResultFile : gSourceFile;
        if (!file.empty()) {
            plantAt(file, how, target);
        }
    }
    gPlants.clear();
}

// A `NAME = "<json string>"` line of Studio's run.py, or empty.
std::string runnerValue(const std::string& runner, const std::string& name) {
    const std::string key = "\n" + name + " = ";
    const std::size_t at = runner.find(key);
    if (at == std::string::npos) {
        return {};
    }
    const std::size_t from = at + key.size();
    const json v = json::parse(runner.substr(from, runner.find('\n', from) - from), nullptr, false);
    return v.is_string() ? v.get<std::string>() : std::string{};
}

// As Blender run by Studio itself (ADR-3155): `--background ... [<file>.blend] --python <run.py>`. Reads run.py for the
// job and the result file, runs the job as execute_blender_code_for_cli would, and writes Studio's result file through a
// temporary name and a rename, as run.py does: {"ok": true, "result": ...} or {"ok": false, "error": ...}.
int actAsDirectBlender(int argc, char** argv) {
    std::string runnerPath;
    std::string blend;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--python" && i + 1 < argc) {
            runnerPath = argv[++i];
        } else if (a == "--python-exit-code" && i + 1 < argc) {
            ++i;
        } else if (a.size() > 6 && a.ends_with(".blend") && a[0] != '-') {
            blend = a;
        }
    }
    std::ifstream runnerIn(runnerPath);
    const std::string runner((std::istreambuf_iterator<char>(runnerIn)), std::istreambuf_iterator<char>());
    const std::string jobPath = runnerValue(runner, "_AVGEN_JOB");
    gResultFile = runnerValue(runner, "_AVGEN_RESULT");
    if (jobPath.empty() || gResultFile.empty()) {
        std::cerr << "fake blender: no job in " << runnerPath << "\n";
        return 1;
    }
    std::ifstream jobIn(jobPath);
    if (!jobIn) {
        std::cerr << "fake blender: cannot read the job " << jobPath << "\n";
        return 1;
    }
    const std::string code((std::istreambuf_iterator<char>(jobIn)), std::istreambuf_iterator<char>());
    std::cout << "fake blender: running " << jobPath << "\n";
    std::cout.flush();
    bool failed = false;
    std::string failure;
    const json out = executeCode(code, blend, failed, failure);
    const json doc = failed ? json{{"ok", false}, {"error", failure}} : json{{"ok", true}, {"result", out}};
    {
        std::ofstream o(gResultFile + ".tmp");
        o << doc.dump();
    }
    std::rename((gResultFile + ".tmp").c_str(), gResultFile.c_str());
    applyPlants();
    return 0;
}

void send(const json& j) {
    std::cout << j.dump() << "\n";
    std::cout.flush();
}

json textResult(const json& structured, bool isError) {
    return json{{"content", json::array({json{{"type", "text"}, {"text", structured.dump()}}})},
                {"structuredContent", structured},
                {"isError", isError}};
}

int actAsBlender(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--python") {
            return actAsDirectBlender(argc, argv);
        }
    }
    return 2;
}

} // namespace

// As hython: the licence beside the executable, then the runner's request in and its result file out.
std::string fakeLicence(const char* self) {
    const std::string path = self;
    const std::string dir = path.find('/') == std::string::npos ? "." : path.substr(0, path.find_last_of('/'));
    std::string licence = "apprentice";
    std::ifstream in(dir + "/fake-licence");
    if (in) {
        in >> licence;
    }
    return licence;
}

// One request: run its script (unless it is the probe), save the scene when asked, and write the result through a
// temporary file and a rename, as the runner does.
void serveRequest(const json& req, const std::string& licence, int calls) {
    gArtFolder = req.value("art", std::string{});
    const bool apprentice = licence == "apprentice";
    json doc{{"ok", true},
             {"version", "22.0.fake"},
             {"capabilities", {{"licence", licence}, {"gltfExport", !apprentice}, {"objExport", true},
                               {"watermarkedRenders", apprentice}}}};
    if (req.value("mode", std::string{}) != "probe") {
        std::ifstream codeIn(req.value("code", std::string{}));
        const std::string script((std::istreambuf_iterator<char>(codeIn)), std::istreambuf_iterator<char>());
        bool failed = false;
        std::string failure;
        const json steps = runScript(script, failed, failure);
        doc["ok"] = !failed;
        doc["result"] = json{{"steps", steps}, {"hip", req.value("hip", json(nullptr))}};
        if (failed) {
            doc["error"] = failure;
        }
        doc["session"] = json{{"pid", ::getpid()}, {"calls", calls}};
        std::cout << "fake hython ran " << steps.size() << " step(s)\n";
        std::cout.flush();
    }
    // The runner saves the scene after a script that finished, under the extension the licence writes (ADR-3091).
    if (doc.value("ok", false) && req.contains("saveHip") && req["saveHip"].is_string()) {
        const std::string ext = apprentice ? ".hipnc" : licence == "indie" ? ".hiplc" : ".hip";
        const std::string hip = req["saveHip"].get<std::string>() + ext;
        int err = 0;
        if (writeFile(hip, "HouNC fake scene\n", err)) {
            doc["hipSaved"] = hip;
            gSourceFile = hip;
        }
    }
    const std::string result = req.value("result", std::string{});
    // Studio reads the result as soon as it is there: a planted one takes its place, the scene's link is there before it.
    gResultFile.clear();
    std::array<std::string, 3> planted;
    for (const auto& p : gPlants) {
        if (p[0] == "result") {
            planted = p;
        }
    }
    applyPlants();
    if (!planted[0].empty()) {
        plantAt(result, planted[1], planted[2]);
        return;
    }
    {
        std::ofstream out(result + ".tmp");
        out << doc.dump();
    }
    std::rename((result + ".tmp").c_str(), result.c_str());
}

int actAsHython(char** argv) {
    const std::string licence = fakeLicence(argv[0]);
    if (licence == "none") {
        std::cout << "No licenses could be found to run this application.\n";
        std::cout.flush();
        return 3;
    }
    // A session: one request path per line on descriptor 3, until it closes (stdin is /dev/null, as for the runner).
    if (std::string(argv[2]) == "--serve") {
        FILE* requests = ::fdopen(3, "r");
        if (requests == nullptr) {
            std::cerr << "fake hython: no request pipe\n";
            return 2;
        }
        (void)::fcntl(3, F_SETFD, FD_CLOEXEC);
        char* buffer = nullptr;
        std::size_t capacity = 0;
        int calls = 0;
        while (::getline(&buffer, &capacity, requests) > 0) {
            std::string line = buffer;
            while (!line.empty() && line.back() == '\n') {
                line.pop_back();
            }
            std::ifstream reqIn(line);
            const json req = json::parse(reqIn, nullptr, false);
            if (!req.is_object()) {
                std::cerr << "fake hython: no request at " << line << "\n";
                continue;
            }
            serveRequest(req, licence, ++calls);
        }
        std::free(buffer);
        return 0;
    }
    std::ifstream reqIn(argv[2]);
    const json req = json::parse(reqIn, nullptr, false);
    if (!req.is_object()) {
        std::cerr << "fake hython: no request\n";
        return 2;
    }
    serveRequest(req, licence, 1);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]).ends_with(".py")) {
        return actAsHython(argv);
    }
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--background") {
            return actAsBlender(argc, argv);
        }
    }
    // Its environment is the lane's, built from nothing, so a test names the tool to leave out in the launcher's own
    // name: a link called `blender-mcp-omit-<tool>`.
    std::vector<std::string> omit;
    {
        const std::string self = argv[0];
        const std::string base = self.substr(self.find_last_of('/') + 1);
        const std::string key = "blender-mcp-omit-";
        if (base.rfind(key, 0) == 0) {
            omit.push_back(base.substr(key.size()));
        }
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        json req = json::parse(line, nullptr, false);
        if (!req.is_object() || !req.contains("method")) {
            continue;
        }
        const std::string method = req["method"];
        if (!req.contains("id")) {
            continue; // notifications: initialized, cancelled
        }
        const json id = req["id"];
        if (method == "initialize") {
            send(json{{"jsonrpc", "2.0"},
                      {"id", id},
                      {"result", json{{"protocolVersion", "2025-06-18"},
                                      {"capabilities", json{{"tools", json::object()}}},
                                      {"serverInfo", json{{"name", "fake-blender-mcp"}, {"version", "0.1"}}}}}});
        } else if (method == "tools/list") {
            json tools = json::array();
            for (const std::string& n : toolNames()) {
                if (std::find(omit.begin(), omit.end(), n) == omit.end()) {
                    tools.push_back(json{{"name", n}, {"inputSchema", json{{"type", "object"}}}});
                }
            }
            send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json{{"tools", tools}}}});
        } else if (method == "tools/call") {
            const std::string name = req["params"].value("name", "");
            const json args = req["params"].value("arguments", json::object());
            if (name == "execute_blender_code_for_cli") {
                bool failed = false;
                std::string failure;
                json out = executeCode(args.value("code", ""), args.value("blend_file", ""), failed, failure);
                applyPlants();
                send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", textResult(out, failed)}});
            } else {
                send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", textResult(json{{"tool", name}, {"arguments", args}}, false)}});
            }
        } else {
            send(json{{"jsonrpc", "2.0"}, {"id", id}, {"error", json{{"code", -32601}, {"message", "no such method"}}}});
        }
    }
    return 0;
}
