// A stand-in for Substance 3D Painter, for the Painter lane's tests (ADR-3130). The tests copy it into a fake `.app`
// bundle as Contents/MacOS/Adobe Substance 3D Painter. It does what the lane relies on Painter for, and nothing else:
// with --enable-remote-scripting it serves POST /run.json on 127.0.0.1 (the port in AVGEN_FAKE_PAINTER_PORT, else
// 60041), reads the step marker and the base64 JSON arguments out of the Python Studio sends (it never runs Python),
// and does what that step would: writes the result file, the exported maps, the .spp. It links nothing of AV Gen's.
//
//   AVGEN_FAKE_PAINTER_MODE   ok (default) | never-ready (never listens) | quit-on-bake | hang-on-export |
//                             stray-file (the export reports a file outside its folder) | bad-material (the material step reports an error) | python-error (every reply is an error)
//   AVGEN_FAKE_PAINTER_DETACH   a file: also start a helper of its own that leaves the process group, its pid in the file
//   AVGEN_FAKE_WALL_FILE     a file it tries to read, to write and to add one beside; the log's "wall" says what it could
//   AVGEN_FAKE_PAINTER_LOG    a JSON file it appends to: {"argv": [...], "pids": [...], "steps": [{step, args}],
//                             "signals": [...]}
//
// It starts a child that outlives it (as Painter's aiserver does) so the tests can prove the lane kills the group. A
// model holding the text NOUV is a model without UVs: the create step reports an error.

#include "detach.hpp"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern char** environ;
using nlohmann::json;

namespace {

std::string env(const char* k, const char* def = "") {
    const char* v = std::getenv(k);
    return v != nullptr ? v : def;
}

void logJson(const std::string& key, const json& entry) {
    const std::string path = env("AVGEN_FAKE_PAINTER_LOG");
    if (path.empty()) {
        return;
    }
    json all = json::object();
    {
        std::ifstream in(path);
        if (in) {
            all = json::parse(in, nullptr, false);
            if (!all.is_object()) {
                all = json::object();
            }
        }
    }
    if (key == "argv") {
        all["argv"] = entry;
    } else {
        all[key].push_back(entry);
    }
    std::ofstream(path, std::ios::trunc) << all.dump(1);
}

std::string b64decode(const std::string& in) {
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned v = 0;
    int bits = -8;
    for (const char c : in) {
        const std::size_t p = chars.find(c);
        if (p == std::string::npos) {
            continue;
        }
        v = (v << 6) | static_cast<unsigned>(p);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((v >> bits) & 0xffu));
            bits -= 8;
        }
    }
    return out;
}

std::uint32_t crc32(const std::string& data) {
    std::uint32_t crc = 0xffffffffu;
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
void chunk(std::string& out, const char* type, const std::string& data) {
    putBE(out, static_cast<std::uint32_t>(data.size()));
    const std::string body = std::string(type, 4) + data;
    out += body;
    putBE(out, crc32(body) ^ 0xffffffffu);
}
// An 8-bit RGB PNG of one colour, stored deflate.
std::string png(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0');
        for (int x = 0; x < w; ++x) {
            raw.push_back(static_cast<char>(r));
            raw.push_back(static_cast<char>(g));
            raw.push_back(static_cast<char>(b));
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
    std::uint32_t bb = 0;
    for (const char ch : raw) {
        a = (a + static_cast<unsigned char>(ch)) % 65521u;
        bb = (bb + a) % 65521u;
    }
    putBE(z, (bb << 16) | a);
    std::string out = "\x89PNG\r\n\x1a\n";
    std::string ihdr;
    putBE(ihdr, static_cast<std::uint32_t>(w));
    putBE(ihdr, static_cast<std::uint32_t>(h));
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", "");
    return out;
}

void putResult(const std::string& path, const std::string& key, const json& value) {
    json data = json::object();
    {
        std::ifstream in(path);
        if (in) {
            data = json::parse(in, nullptr, false);
            if (!data.is_object()) {
                data = json::object();
            }
        }
    }
    data[key] = value;
    std::ofstream(path + ".tmp", std::ios::trunc) << data.dump();
    std::rename((path + ".tmp").c_str(), path.c_str());
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

// The texture sets an OBJ names (`usemtl`), in order; one default set when it names none.
std::vector<std::string> textureSets(const std::string& mesh) {
    std::vector<std::string> out;
    std::istringstream in(slurp(mesh));
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("usemtl ", 0) == 0) {
            const std::string name = line.substr(7);
            if (std::find(out.begin(), out.end(), name) == out.end()) {
                out.push_back(name);
            }
        }
    }
    if (out.empty()) {
        out.push_back("DefaultMaterial");
    }
    return out;
}

std::string gMesh;

// One step, as Painter would do it. Returns the reply body.
std::string doStep(const std::string& step, const json& args) {
    const std::string mode = env("AVGEN_FAKE_PAINTER_MODE", "ok");
    json seen{{"step", step}, {"args", args}};
    if (step == "create") { // what Painter would open, kept: the job's folder is gone when the test looks
        seen["model"] = slurp(args.value("mesh", std::string{}));
    } else if (step == "material") {
        seen["material"] = slurp(args.value("file", std::string{}));
    }
    logJson("steps", seen);
    if (mode == "python-error") {
        return R"({"error": {"description": "NameError: something went wrong in the script"}})";
    }
    const std::string result = args.value("result", std::string{});
    if (step == "ready") {
        putResult(result, "ready", "12.2.1-fake");
    } else if (step == "create") {
        gMesh = args.value("mesh", std::string{});
        if (slurp(gMesh).find("NOUV") != std::string::npos) {
            putResult(result, "error", "create: ProjectError('the mesh has no UVs')");
        } else {
            putResult(result, "created", true);
            putResult(result, "edition", true);
        }
    } else if (step == "bake") {
        if (mode == "quit-on-bake") {
            std::exit(3);
        }
        putResult(result, "sets", textureSets(gMesh));
        putResult(result, "baked", json::array({"BakingStatus.Success"}));
    } else if (step == "material") {
        if (mode == "bad-material") {
            putResult(result, "error", "material: ValueError('not a smart material')");
        } else {
            putResult(result, "material", args.value("name", std::string{}));
        }
    } else if (step == "export") {
        if (mode == "hang-on-export") {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }
        const std::string folder = args.value("folder", std::string{});
        const int size = std::max(1, std::min(64, args.value("size", 64)));
        json files = json::array();
        for (const std::string& set : textureSets(gMesh)) {
            const std::vector<std::pair<std::string, std::string>> maps{
                {"baseColor", png(size, size, 180, 90, 40)},
                {"occlusionRoughnessMetallic", png(size, size, 255, 140, 200)},
                {"normal", png(size, size, 128, 128, 255)}};
            std::vector<std::pair<std::string, std::string>> all = maps;
            if (args.value("height", false) && mode != "no-height") {
                all.push_back({"height", png(size, size, 200, 200, 200)});
            }
            for (const auto& [map, bytes] : all) {
                const std::string path = folder + "/" + set + "_" + map + ".png";
                std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
                files.push_back(path);
            }
        }
        if (mode == "stray-file") { // a map somewhere else, as a texture set's odd name could make it
            files.push_back(folder + "/../../elsewhere.png");
        }
        putResult(result, "exported",
                  json{{"status", "ExportStatus.Success"}, {"message", ""}, {"files", files},
                       {"heightNote", mode == "no-height" ? "no height map: the set has no height channel" : ""}});
    } else if (step == "save") {
        std::ofstream(args.value("spp", std::string{}), std::ios::binary | std::ios::trunc) << "fake spp";
        putResult(result, "saved", args.value("spp", std::string{}));
    } else if (step == "close") {
        putResult(result, "closed", true);
    }
    return "null";
}

void onTerm(int sig) {
    logJson("signals", sig);
    std::_Exit(0);
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv, argv + argc);
    logJson("argv", args);
    if (const std::string file = env("AVGEN_FAKE_WALL_FILE"); !file.empty()) { // a file of the person's: may it be opened?
        const bool read = std::ifstream(file).good();
        const bool write = std::ofstream(file, std::ios::app).good();
        logJson("wall", json{{"read", read}, {"write", write}, {"beside", std::ofstream(file + ".new").good()}});
    }
    logJson("pids", static_cast<int>(::getpid()));
    if (const std::string file = env("AVGEN_FAKE_PAINTER_DETACH"); !file.empty()) {
        detach("double", file);
    }
    std::signal(SIGTERM, onTerm);
    if (std::find(args.begin(), args.end(), "--enable-remote-scripting") == args.end()) {
        return 2;
    }
    // A child that outlives Painter, as its aiserver does.
    {
        pid_t child = -1;
        char sleepPath[] = "/bin/sleep";
        char forever[] = "600";
        char* cargv[] = {sleepPath, forever, nullptr};
        (void)::posix_spawn(&child, sleepPath, nullptr, nullptr, cargv, environ);
    }
    if (env("AVGEN_FAKE_PAINTER_MODE") == "never-ready") {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    const int port = std::atoi(env("AVGEN_FAKE_PAINTER_PORT", "60041").c_str());
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 8) != 0) {
        return 4;
    }
    for (;;) {
        const int c = ::accept(fd, nullptr, nullptr);
        if (c < 0) {
            continue;
        }
        std::string req;
        char buf[8192];
        std::size_t need = std::string::npos;
        for (;;) {
            const ssize_t n = ::recv(c, buf, sizeof buf, 0);
            if (n <= 0) {
                break;
            }
            req.append(buf, static_cast<std::size_t>(n));
            const std::size_t head = req.find("\r\n\r\n");
            if (head != std::string::npos && need == std::string::npos) {
                std::string h = req.substr(0, head);
                std::transform(h.begin(), h.end(), h.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                const std::size_t cl = h.find("content-length:");
                need = head + 4 + (cl == std::string::npos ? 0 : static_cast<std::size_t>(std::atoll(h.c_str() + cl + 15)));
            }
            if (need != std::string::npos && req.size() >= need) {
                break;
            }
        }
        std::string reply = "null";
        const std::size_t head = req.find("\r\n\r\n");
        if (req.rfind("POST /run.json ", 0) == 0 && head != std::string::npos) {
            const json body = json::parse(req.substr(head + 4), nullptr, false);
            const std::string script = body.is_object() ? b64decode(body.value("python", std::string{})) : std::string{};
            const std::string marker = "# avgen-painter-step: ";
            const std::size_t m = script.find(marker);
            const std::size_t q = script.find("b64decode('");
            if (m != std::string::npos && q != std::string::npos) {
                const std::string step = script.substr(m + marker.size(), script.find('\n', m) - m - marker.size());
                const std::size_t start = q + 11;
                const std::string data = b64decode(script.substr(start, script.find('\'', start) - start));
                reply = doStep(step, json::parse(data, nullptr, false));
            } else {
                reply = R"({"error": {"description": "not a script the stand-in knows"}})";
            }
        }
        const std::string out = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(reply.size()) +
                                "\r\nConnection: close\r\n\r\n" + reply;
        (void)::send(c, out.data(), out.size(), 0);
        ::close(c);
    }
}
