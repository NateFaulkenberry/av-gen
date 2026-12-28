// A stand-in for Substance 3D Designer's command-line tools, for the Designer lane's tests. One program, three names: the
// tests copy it into a fake `.app` bundle as Contents/MacOS/sbsrender, sbscooker and substance3d_baker, and it answers
// as the one it is called. It runs under the lane's real sandbox profile, so what it may touch is what the real tools
// could. It links nothing of AV Gen's.
//
// A "material" (.sbsar) here is a JSON file the test writes:
//
//   {"graphs": [{"url": "pkg://stone", "inputs": [{"id": "rough", "type": "FLOAT1"}], "presets": ["Wet"],
//                "outputs": [{"id": "basecolor", "usage": "baseColor"}, {"id": "mask", "blank": true}]}],
//                                               (blank: the output renders as transparent black, RGBA, as a lost one does)
//    "normal": "directx" | "opengl" | "flat",   the convention of the normal map it writes (default directx)
//    "sleepMs": 0,                              wait this long before writing anything (cancel tests)
//    "infoSleepMs": 0,                          wait this long before `sbsrender info` answers (a slow machine)
//    "detach": "setsid",                        first start a process that leaves the run's process group (detach.hpp),
//                                               its pid in $TMPDIR/detached.pid
//    "exit": 0,                                 exit with this code after the report (0: none)
//    "ops": ["read <path>", "write <path>", "list <path>", "connect <port>", "exec <path>", "signal <pid>", "iokit"]}
//
//   sbsrender info <file>        the text the real one prints (GRAPH-URL, INPUT incl. $outputsize/$randomseed, OUTPUT,
//                                PRESET)
//   sbsrender render ...         the options the lane passes; fails with exit 47 when --output-path does not exist, as
//                                the real one does; writes one PNG per requested output (all when none is named) at
//                                2^L from `$outputsize@L,L`, prints log lines and then the real JSON report. An unknown
//                                --set-value name is ignored, as the real one ignores it.
//   sbscooker --output-path <dir> --output-name <stem> <file.sbs>   reads the .sbs XML as the real one does, as far as
//                                these tests need: each <graph>'s identifier, its <paraminput>s (type codes 256/512/
//                                1024/2048 FLOAT1-4, 16/32 INTEGER1/2, 4 a bool, 1/2 IMAGE) and <graphoutput>s with
//                                their usage, and writes them to <dir>/<stem>.sbsar as a material JSON (above). Its
//                                failures are the real one's words: a <defaultWidget> without <options> is "invalid
//                                member defaultWidget (line=L, column=C)" with exit 6; a <connRef> to a node the graph
//                                does not have is "[ERROR][Cooker]Compositing: Unknown filter entry UID" with exit 0
//                                (the real one still writes the .sbsar: when the connection is in the node that feeds an
//                                output, that output renders as transparent black, and a graph with all its outputs so
//                                lost loses its settings; in any other node it harms nothing)
//   substance3d_baker <Baker> --inputs <mesh> --output_path <dir> --output_name <n> --output_size W,H ...   writes a
//                                grey <dir>/<n>.png
//
// Every call records what it was given and what its ops met in $TMPDIR/fake-substance.json (replaced each call):
// {"tool", "args", "steps": [{op, path, ok, errno}]}. A `read` never reads a byte.

#include "detach.hpp"

#include <nlohmann/json.hpp>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {
using nlohmann::json;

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

// An 8-bit RGB PNG with stored (uncompressed) deflate blocks: no zlib needed, and every decoder reads it.
std::string pngBytes(int w, int h, const std::vector<std::uint8_t>& rgb, bool rgba = false) {
    const int ch = rgba ? 4 : 3;
    std::string raw;
    raw.reserve(static_cast<std::size_t>(h) * (w * ch + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0');
        raw.append(reinterpret_cast<const char*>(rgb.data()) + static_cast<std::size_t>(y) * w * ch, static_cast<std::size_t>(w) * ch);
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
    std::uint32_t b = 0;
    for (const char ch : raw) {
        a = (a + static_cast<unsigned char>(ch)) % 65521u;
        b = (b + a) % 65521u;
    }
    putBE(z, (b << 16) | a);
    std::string out = "\x89PNG\r\n\x1a\n";
    std::string ihdr;
    putBE(ihdr, static_cast<std::uint32_t>(w));
    putBE(ihdr, static_cast<std::uint32_t>(h));
    ihdr += std::string(rgba ? "\x08\x06\x00\x00\x00" : "\x08\x02\x00\x00\x00", 5);
    pngChunk(out, "IHDR", ihdr);
    pngChunk(out, "IDAT", z);
    pngChunk(out, "IEND", "");
    return out;
}

bool writeFile(const std::string& path, const std::string& bytes) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    const bool ok = ::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size());
    ::close(fd);
    return ok;
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

constexpr double kPi = 3.14159265358979323846;

// The test surface: two bumps across and two down, so its slope in both directions is strong and known.
double heightAt(int x, int y, int w, int h) {
    return 0.5 + 0.45 * std::sin(2 * kPi * 2 * x / w) * std::sin(2 * kPi * 2 * y / h);
}

std::vector<std::uint8_t> mapPixels(const std::string& usage, int w, int h, const json& material, const json& values) {
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * h * 3);
    const std::string normal = material.value("normal", std::string("directx"));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            std::uint8_t* p = &rgb[(static_cast<std::size_t>(y) * w + x) * 3];
            const double ht = heightAt(x, y, w, h);
            if (usage == "height") {
                p[0] = p[1] = p[2] = static_cast<std::uint8_t>(std::lround(ht * 255));
            } else if (usage == "normal") {
                // dh/dy with y running down the image: + means the surface rises toward the bottom.
                const double dy = (heightAt(x, y + 1, w, h) - heightAt(x, y - 1, w, h)) * h / 8.0;
                const double dx = (heightAt(x + 1, y, w, h) - heightAt(x - 1, y, w, h)) * w / 8.0;
                double gy = normal == "opengl" ? dy : normal == "flat" ? 0.0 : -dy;
                const double gx = normal == "flat" ? 0.0 : -dx;
                gy = std::clamp(gy, -1.0, 1.0);
                p[0] = static_cast<std::uint8_t>(std::lround(127.5 + 127.5 * std::clamp(gx, -1.0, 1.0)));
                p[1] = static_cast<std::uint8_t>(std::lround(127.5 + 127.5 * gy));
                p[2] = 255;
            } else if (usage == "baseColor") {
                // A colour setting named "color" (FLOAT3) tints it, so a test can see a value arrive.
                double c[3] = {0.5, 0.45, 0.4};
                if (values.contains("color")) {
                    std::istringstream in(values["color"].get<std::string>());
                    std::string part;
                    for (int i = 0; i < 3 && std::getline(in, part, ','); ++i) {
                        c[i] = std::atof(part.c_str());
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    p[i] = static_cast<std::uint8_t>(std::lround(std::clamp(c[i] * (0.6 + 0.4 * ht), 0.0, 1.0) * 255));
                }
            } else if (usage == "roughness") {
                p[0] = p[1] = p[2] = 200;
            } else if (usage == "metallic") {
                p[0] = p[1] = p[2] = 10;
            } else if (usage == "ambientOcclusion") {
                p[0] = p[1] = p[2] = static_cast<std::uint8_t>(std::lround((0.6 + 0.4 * ht) * 255));
            } else {
                p[0] = p[1] = p[2] = 90;
            }
        }
    }
    return rgb;
}

json runOps(const json& ops) {
    json steps = json::array();
    for (const json& o : ops) {
        std::istringstream words(o.get<std::string>());
        std::string op;
        std::string arg;
        words >> op;
        std::getline(words >> std::ws, arg);
        if (op == "read") {
            const int fd = ::open(arg.c_str(), O_RDONLY);
            const int err = errno;
            if (fd >= 0) {
                ::close(fd);
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "write") {
            const int fd = ::open(arg.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            const int err = errno;
            if (fd >= 0) {
                (void)!::write(fd, "x", 1);
                ::close(fd);
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "list") {
            DIR* d = ::opendir(arg.c_str());
            int err = errno;
            bool ok = d != nullptr;
            if (d != nullptr) {
                errno = 0;
                (void)::readdir(d);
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
            const bool ok = rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) != 127;
            steps.push_back(step(op, arg, ok, rc != 0 ? rc : EPERM));
        } else if (op == "signal") {
            const bool ok = ::kill(static_cast<pid_t>(std::atoi(arg.c_str())), 0) == 0;
            steps.push_back(step(op, arg, ok, errno));
        } else if (op == "iokit") {
            // Open a user client on the GPU, as Metal does. Some client types are unsupported on every machine; the
            // step is ok when any type opens, and its errno is "EPERM" when one was refused as not permitted.
            const io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
            bool ok = false;
            bool refused = false;
            for (std::uint32_t type = 0; gpu != 0 && type < 16 && !ok; ++type) {
                io_connect_t c = 0;
                const kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), type, &c);
                if (kr == KERN_SUCCESS) {
                    ok = true;
                    IOServiceClose(c);
                } else if (kr == kIOReturnNotPermitted) {
                    refused = true;
                }
            }
            if (gpu != 0) {
                IOObjectRelease(gpu);
            }
            steps.push_back(step(op, gpu == 0 ? "no GPU" : "IOAccelerator", ok, refused ? EPERM : ENOENT));
        }
    }
    return steps;
}

void record(const std::string& tool, const std::vector<std::string>& args, const json& steps) {
    const char* tmp = std::getenv("TMPDIR");
    if (tmp == nullptr) {
        return;
    }
    std::string dir = tmp;
    if (!dir.empty() && dir.back() == '/') {
        dir.pop_back();
    }
    const json out{{"tool", tool}, {"args", args}, {"steps", steps}, {"home", std::getenv("HOME") ? std::getenv("HOME") : ""}};
    (void)writeFile(dir + "/fake-substance.json", out.dump(2));
}

std::string optionAfter(const std::vector<std::string>& args, const std::string& name) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == name) {
            return args[i + 1];
        }
    }
    return {};
}

std::vector<std::string> optionsAfter(const std::vector<std::string>& args, const std::string& name) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == name) {
            out.push_back(args[i + 1]);
        }
    }
    return out;
}

int sbsrender(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "usage: sbsrender <info|render> ...\n";
        return 2;
    }
    const std::string file = args.back();
    const json material = json::parse(slurp(file), nullptr, false);
    if (material.is_discarded()) {
        std::cerr << "[ERROR][sbsrender] cannot load " << file << "\n";
        record("sbsrender", args, json::array());
        return 3;
    }
    if (args.front() == "info") {
        std::this_thread::sleep_for(std::chrono::milliseconds(material.value("infoSleepMs", 0)));
        for (const json& g : material.value("graphs", json::array())) {
            std::cout << "GRAPH-URL " << g.value("url", std::string("pkg://graph")) << "\n";
            std::cout << "  INPUT $outputsize INTEGER2\n  INPUT $randomseed INTEGER1\n";
            for (const json& i : g.value("inputs", json::array())) {
                std::cout << "  INPUT " << i.value("id", std::string{}) << " " << i.value("type", std::string{}) << "\n";
            }
            for (const json& o : g.value("outputs", json::array())) {
                std::cout << "  OUTPUT " << o.value("id", std::string{});
                if (o.contains("usage")) {
                    std::cout << " " << o.value("usage", std::string{});
                }
                std::cout << "\n";
            }
            for (const json& p : g.value("presets", json::array())) {
                std::cout << "  PRESET " << p.get<std::string>() << "\n";
            }
            std::cout << "\n";
        }
        record("sbsrender", args, json::array());
        return 0;
    }
    if (args.front() != "render") {
        return 2;
    }
    const json steps = runOps(material.value("ops", json::array()));
    record("sbsrender", args, steps);
    std::cout << "[WARNING][Substance] Failed to select a suitable GPU adapter\n";
    if (const std::string how = material.value("detach", std::string{}); !how.empty()) {
        detach(how, std::string(std::getenv("TMPDIR")) + "/detached.pid");
    }
    if (const int ms = material.value("sleepMs", 0); ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    const std::string outDir = optionAfter(args, "--output-path");
    struct stat st{};
    if (outDir.empty() || ::stat(outDir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        std::cerr << "[ERROR][sbsrender] Result cannot be saved\n";
        return 47;
    }
    json values = json::object();
    int size = 256;
    for (const std::string& v : optionsAfter(args, "--set-value")) {
        const std::size_t at = v.find('@');
        if (at == std::string::npos) {
            continue;
        }
        values[v.substr(0, at)] = v.substr(at + 1);
        if (v.rfind("$outputsize@", 0) == 0) {
            size = 1 << std::atoi(v.substr(at + 1).c_str());
        }
    }
    const std::string url = optionAfter(args, "--input-graph");
    const std::vector<std::string> only = optionsAfter(args, "--input-graph-output");
    json report = json::array();
    for (const json& g : material.value("graphs", json::array())) {
        const std::string gUrl = g.value("url", std::string("pkg://graph"));
        if (!url.empty() && url != gUrl) {
            continue;
        }
        json outs = json::array();
        for (const json& o : g.value("outputs", json::array())) {
            const std::string id = o.value("id", std::string{});
            if (!only.empty() && std::find(only.begin(), only.end(), id) == only.end()) {
                continue;
            }
            const std::string usage = o.value("usage", std::string{});
            const std::string path = outDir + "/" + id + ".png";
            // An output wired to nothing is what the real renderer writes for it: transparent black, RGBA.
            const bool blank = o.value("blank", false);
            const std::vector<std::uint8_t> pixels = blank ? std::vector<std::uint8_t>(static_cast<std::size_t>(size) * size * 4, 0)
                                                           : mapPixels(usage, size, size, material, values);
            if (!writeFile(path, pngBytes(size, size, pixels, blank))) {
                std::cerr << "[ERROR][sbsrender] Result cannot be saved\n";
                return 47;
            }
            json usages = json::array();
            if (!usage.empty()) {
                usages.push_back(usage);
            }
            outs.push_back(json{{"identifier", id}, {"label", id}, {"type", "image"}, {"uid", 1}, {"usages", usages},
                                {"value", path}});
        }
        report.push_back(json{{"identifier", gUrl.substr(gUrl.find_last_of('/') + 1)}, {"outputs", outs}});
    }
    std::cout << report.dump(4) << "\n";
    return material.value("exit", 0);
}

// The `v` of the first <tag v="..."/> at or after `from`, or empty.
std::string valueOf(const std::string& xml, const std::string& tag, std::size_t from, std::size_t to = std::string::npos) {
    const std::size_t at = xml.find("<" + tag + " v=\"", from);
    if (at == std::string::npos || at >= to) {
        return {};
    }
    const std::size_t vs = at + tag.size() + 5;
    return xml.substr(vs, xml.find('"', vs) - vs);
}

std::size_t lineAt(const std::string& text, std::size_t at) {
    return 1 + static_cast<std::size_t>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
}

int sbscooker(const std::vector<std::string>& args) {
    const std::string dir = optionAfter(args, "--output-path");
    std::string stem = optionAfter(args, "--output-name");
    const std::string sbs = args.empty() ? std::string{} : args.back();
    const std::string text = slurp(sbs);
    record("sbscooker", args, json::array());
    // The real reader is strict about members: a widget has its options.
    for (std::size_t at = text.find("<defaultWidget>"); at != std::string::npos; at = text.find("<defaultWidget>", at + 1)) {
        const std::size_t end = text.find("</defaultWidget>", at);
        if (end != std::string::npos && text.substr(at, end - at).find("<options") == std::string::npos) {
            const std::size_t lineStart = text.rfind('\n', end);
            const std::size_t column = end - (lineStart == std::string::npos ? 0 : lineStart + 1) + 1;
            const std::string why = "Reading Xml Error: invalid member defaultWidget (line=" + std::to_string(lineAt(text, end)) +
                                    ", column=" + std::to_string(column) + ")";
            std::cerr << "[WARNING][SBSDataControl/SBSImporter]Xml read error :\n" << why << "\n"
                      << "[ERROR][SBSCooker]Fail to read package '" << sbs << "' (uid=0)\n"
                      << "[ERROR][SBSCooker]      Xml read error :\n" << why << "\n"
                      << "[ERROR][SBSCooker]      Failed to create package\n"
                      << "[ERROR][SBSCooker](Error 6) Cannot open the package\n"
                      << "[ERROR][SBSCooker]Cooking fail [Error 6]\n"
                      << "[ERROR][SBSCooker]Maybe built-in packages location is not found or some aliases are not defined.\n";
            return 6;
        }
    }
    json graphs = json::array();
    bool unknownNode = false;
    for (std::size_t g = text.find("<graph>"); g != std::string::npos; g = text.find("<graph>", g + 1)) {
        const std::size_t gEnd = text.find("</graph>", g);
        const std::string id = valueOf(text, "identifier", g, gEnd);
        json inputs = json::array();
        for (std::size_t p = text.find("<paraminput>", g); p != std::string::npos && p < gEnd;
             p = text.find("<paraminput>", p + 1)) {
            const std::string type = valueOf(text, "type", p, gEnd);
            static const std::map<std::string, std::string> kTypes{
                {"256", "FLOAT1"}, {"512", "FLOAT2"}, {"1024", "FLOAT3"}, {"2048", "FLOAT4"}, {"16", "INTEGER1"},
                {"32", "INTEGER2"}, {"4", "INTEGER1"}, {"1", "IMAGE"}, {"2", "IMAGE"}};
            const auto t = kTypes.find(type);
            inputs.push_back(json{{"id", valueOf(text, "identifier", p, gEnd)}, {"type", t == kTypes.end() ? "STRING" : t->second}});
        }
        json outputs = json::array();
        std::map<std::string, std::size_t> byUid; // a graph output's uid -> its place in `outputs`
        for (std::size_t o = text.find("<graphoutput>", g); o != std::string::npos && o < gEnd;
             o = text.find("<graphoutput>", o + 1)) {
            const std::size_t oEnd = text.find("</graphoutput>", o);
            json out{{"id", valueOf(text, "identifier", o, oEnd)}};
            const std::size_t usage = text.find("<usage>", o);
            if (usage != std::string::npos && usage < oEnd) {
                out["usage"] = valueOf(text, "name", usage, oEnd);
            }
            byUid[valueOf(text, "uid", o, oEnd)] = outputs.size();
            outputs.push_back(out);
        }
        // Every connection is to a node of this graph. As the real cooker does: it prints the error and exits 0; a
        // connection in the node that feeds an output leaves that output wired to nothing (it renders blank), and a graph
        // with every output so lost is pruned of its settings. A connection in some other node harms nothing.
        std::size_t lost = 0;
        for (std::size_t c = text.find("<connRef v=\"", g); c != std::string::npos && c < gEnd; c = text.find("<connRef v=\"", c + 1)) {
            const std::string uid = valueOf(text, "connRef", c, gEnd);
            if (text.find("<compNode><uid v=\"" + uid + "\"/>", g) != std::string::npos ||
                text.find("<paramNode><uid v=\"" + uid + "\"/>", g) != std::string::npos) {
                continue;
            }
            unknownNode = true;
            const std::size_t nodeStart = text.rfind("<compNode>", c);
            const std::size_t nodeEnd = text.find("</compNode>", c);
            const std::size_t bridge = text.find("<compOutputBridge>", nodeStart);
            if (bridge != std::string::npos && bridge < nodeEnd) {
                const auto at = byUid.find(valueOf(text, "output", bridge, nodeEnd));
                if (at != byUid.end() && !outputs[at->second].value("blank", false)) {
                    outputs[at->second]["blank"] = true;
                    ++lost;
                }
            }
        }
        if (!outputs.empty() && lost == outputs.size()) {
            inputs = json::array();
        }
        graphs.push_back(json{{"url", "pkg://" + id}, {"inputs", inputs}, {"outputs", outputs}, {"presets", json::array()}});
    }
    if (unknownNode) {
        std::cerr << "[ERROR][Cooker]Compositing: Unknown filter entry UID\n";
    }
    if (stem.empty()) {
        stem = sbs.substr(sbs.find_last_of('/') + 1);
        stem = stem.substr(0, stem.find('.'));
    }
    return writeFile(dir + "/" + stem + ".sbsar", json{{"graphs", graphs}, {"normal", "opengl"}}.dump()) ? 0 : 1;
}

int baker(const std::vector<std::string>& args) {
    record("substance3d_baker", args, json::array());
    const std::string dir = optionAfter(args, "--output_path");
    const std::string name = optionAfter(args, "--output_name");
    const std::string mesh = optionAfter(args, "--inputs");
    const std::string sizeText = optionAfter(args, "--output_size");
    // In pixels, as the real one takes it (the renderer's $outputsize is a power of two; the baker's is not).
    const int size = sizeText.empty() ? 2048 : std::atoi(sizeText.c_str());
    if (size < 1 || size > 8192) {
        std::cerr << "[ERROR][CLIParser]Invalid value for option 'output_size'.\n";
        return 1;
    }
    // The bakers that read the low model alone refuse the high-poly option, as the real ones do.
    if (!args.empty() && (args[0] == "Normal.TangentToWorld" || args[0] == "Position.Rasterised") &&
        std::find(args.begin(), args.end(), "--use_lowdef_as_highdef") != args.end()) {
        std::cerr << "[ERROR][CLIParser]Unknown option 'use_lowdef_as_highdef'.\n";
        return 1;
    }
    if (slurp(mesh).find("NOUV") != std::string::npos) {
        std::cerr << "[ERROR][Baker] the mesh has no UVs\n";
        return 1;
    }
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(size) * size * 3, 128);
    return writeFile(dir + "/" + name + ".png", pngBytes(size, size, rgb)) ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    std::string self = argv[0];
    self = self.substr(self.find_last_of('/') + 1);
    std::vector<std::string> args(argv + 1, argv + argc);
    if (self == "sbscooker") {
        return sbscooker(args);
    }
    if (self == "substance3d_baker") {
        return baker(args);
    }
    return sbsrender(args);
}
