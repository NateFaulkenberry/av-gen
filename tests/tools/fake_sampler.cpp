// A stand-in for Substance 3D Sampler, for the Sampler lane's tests (ADR-3131). The tests copy it into a fake `.app`
// bundle as Contents/MacOS/Adobe Substance 3D Sampler. With `--run-script-silent <script>` it reads the job Studio's
// script would read (the JSON file in AVGEN_SAMPLER_JOB; it never runs Python), writes the maps Sampler would export
// (`<name>_BaseColor.png` ... at 32 px, a DirectX normal tilted against a ramp height) and the result file, then exits.
// It links nothing of AV Gen's.
//
//   AVGEN_FAKE_SAMPLER_MODE   ok (default) | linger (never exits after the job) | error (the job reports an error) |
//                             hang (never finishes the job)
//   AVGEN_FAKE_SAMPLER_PROBE  a localhost port it tries to connect to first; the outcome goes into the result file as
//                             "network": "connected" | "refused: <errno>" (the lane's profile must refuse it)
//   AVGEN_FAKE_SAMPLER_DETACH   a file: also start a helper of its own that leaves the process group, its pid in the file
//   AVGEN_FAKE_WALL_FILE     a file it tries to read, to write and to add one beside; the log's "wall" says what it could
//   AVGEN_FAKE_SAMPLER_LOG    a JSON file it writes: {"argv": [...], "pids": [...], "job": {...}}

#include "detach.hpp"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
std::string png(int w, int h, const std::vector<std::uint8_t>& rgb) {
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0');
        raw.append(reinterpret_cast<const char*>(rgb.data()) + static_cast<std::size_t>(y) * w * 3, static_cast<std::size_t>(w) * 3);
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
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", "");
    return out;
}

void put(const std::string& path, const std::string& key, const json& value) {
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

std::string probe(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    const int err = errno;
    ::close(fd);
    return ok ? std::string("connected") : std::string("refused: ") + std::strerror(err);
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv, argv + argc);
    json log{{"argv", args}, {"pids", json::array({static_cast<int>(::getpid())})}};
    const std::string logPath = env("AVGEN_FAKE_SAMPLER_LOG");
    const auto save = [&] {
        if (!logPath.empty()) {
            std::ofstream(logPath, std::ios::trunc) << log.dump(1);
        }
    };
    save();
    if (const std::string file = env("AVGEN_FAKE_SAMPLER_DETACH"); !file.empty()) {
        detach("double", file);
    }
    if (std::find(args.begin(), args.end(), "--run-script-silent") == args.end()) {
        return 2;
    }
    // A helper that outlives Sampler if nobody kills the group.
    {
        pid_t child = -1;
        char sleepPath[] = "/bin/sleep";
        char forever[] = "600";
        char* cargv[] = {sleepPath, forever, nullptr};
        (void)::posix_spawn(&child, sleepPath, nullptr, nullptr, cargv, environ);
    }
    if (const std::string file = env("AVGEN_FAKE_WALL_FILE"); !file.empty()) { // a file of the person's: may it be opened?
        const bool read = std::ifstream(file).good();
        const bool write = std::ofstream(file, std::ios::app).good();
        log["wall"] = json{{"read", read}, {"write", write}, {"beside", std::ofstream(file + ".new").good()}};
        save();
    }
    std::ifstream jf(env("AVGEN_SAMPLER_JOB"));
    const json job = json::parse(jf, nullptr, false);
    if (!job.is_object()) {
        return 3;
    }
    log["job"] = job;
    { // the picture it was given: gone with the job's folder when the test looks
        std::ifstream image(job.value("image", std::string{}), std::ios::binary | std::ios::ate);
        log["imageBytes"] = image ? static_cast<long long>(image.tellg()) : -1;
    }
    save();
    const std::string result = job.value("result", std::string{});
    const std::string mode = env("AVGEN_FAKE_SAMPLER_MODE", "ok");
    if (const std::string p = env("AVGEN_FAKE_SAMPLER_PROBE"); !p.empty()) {
        const std::string outcome = probe(std::atoi(p.c_str()));
        put(result, "network", outcome);
        log["network"] = outcome;
        save();
    }
    put(result, "started", true);
    if (mode == "hang") {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    if (mode == "error") {
        put(result, "error", "RuntimeError: the image could not be read");
        return 0;
    }
    const int n = 32;
    const std::string name = job.value("name", std::string{});
    const std::string dir = job.value("export", std::string{});
    // A height ramp rising toward the bottom of the image; the normal leans down the image (-green): DirectX.
    std::vector<std::uint8_t> height(n * n * 3), normal(n * n * 3), flat(n * n * 3);
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * n + x) * 3;
            height[i] = height[i + 1] = height[i + 2] = static_cast<std::uint8_t>(y * 255 / (n - 1));
            normal[i] = 128;
            normal[i + 1] = 90;
            normal[i + 2] = 230;
        }
    }
    const auto solid = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        std::vector<std::uint8_t> v(n * n * 3);
        for (std::size_t i = 0; i < v.size(); i += 3) {
            v[i] = r;
            v[i + 1] = g;
            v[i + 2] = b;
        }
        return v;
    };
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> maps{
        {"BaseColor", solid(150, 90, 70)}, {"Normal", normal},          {"Roughness", solid(200, 200, 200)},
        {"Metallic", solid(0, 0, 0)},      {"AmbientOcclusion", solid(230, 230, 230)}, {"Height", height}};
    json files = json::array();
    for (const auto& [map, px] : maps) {
        const std::string file = name + "_" + map + ".png";
        std::ofstream(dir + "/" + file, std::ios::binary | std::ios::trunc) << png(n, n, px);
        files.push_back(file);
    }
    put(result, "computed", true);
    put(result, "exported", json{{"status", "WaitStatus.no_timeout"}, {"files", files}});
    if (mode == "linger") {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    return 0;
}
