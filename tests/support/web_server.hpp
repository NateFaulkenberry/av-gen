#pragma once

// A web server of the tests' own, never the internet: tests/tools/fetch_test_server.py on 127.0.0.1, with a certificate made
// for the run. The default policy refuses this Mac's own addresses, so a test that fetches from it uses `policy()`, which lets
// loopback through and trusts that certificate. Every other rule stays on.

#include "assets/web_fetch.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace avgen::testsupport {

inline std::filesystem::path freshDir(const std::string& name) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("avgen_fetch_" + name + "_" + std::to_string(getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return std::filesystem::weakly_canonical(dir);
}
inline std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
inline void spit(const std::filesystem::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
}

struct WebServer {
    std::filesystem::path dir;
    std::filesystem::path files; // served by name
    std::filesystem::path log;
    int port = 0;
    pid_t pid = -1;

    explicit WebServer(const std::string& name) : dir(freshDir("server-" + name)), files(dir / "files"), log(dir / "requests.log") {
        namespace fs = std::filesystem;
        fs::create_directories(files);
        const std::string openssl =
            "/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj /CN=localhost -keyout '" +
            (dir / "key.pem").string() + "' -out '" + (dir / "cert.pem").string() +
            "' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:rebind.example,DNS:inside.example' "
            "-addext 'extendedKeyUsage=serverAuth' -addext 'basicConstraints=critical,CA:FALSE' >/dev/null 2>&1";
        REQUIRE(std::system(openssl.c_str()) == 0);
        const std::string script = (fs::path(AVGEN_SOURCE_DIR) / "tests" / "tools" / "fetch_test_server.py").string();
        const std::string cert = (dir / "cert.pem").string(), key = (dir / "key.pem").string(),
                          filesDir = files.string(), portFile = (dir / "port").string(), logFile = log.string();
        std::vector<const char*> argv{"python3", "-I", script.c_str(), cert.c_str(), key.c_str(), filesDir.c_str(),
                                      portFile.c_str(), logFile.c_str(), nullptr};
        REQUIRE(::posix_spawnp(&pid, "python3", nullptr, nullptr, const_cast<char* const*>(argv.data()), environ) == 0);
        for (int i = 0; i < 200 && !fs::exists(dir / "port"); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        REQUIRE(fs::exists(dir / "port"));
        port = std::stoi(slurp(dir / "port"));
    }
    ~WebServer() {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    [[nodiscard]] std::string url(const std::string& path, const std::string& host = "localhost") const {
        return "https://" + host + ":" + std::to_string(port) + path;
    }
    // The policy the fetching tests use: loopback allowed (the server is on it) and the run's certificate trusted.
    [[nodiscard]] assets::WebFetchPolicy policy() const {
        assets::WebFetchPolicy p;
        p.allowLoopback = true;
        p.extraCaFile = (dir / "cert.pem").string();
        p.totalTimeout = std::chrono::seconds(20);
        return p;
    }
    [[nodiscard]] std::vector<nlohmann::json> requests() const {
        std::vector<nlohmann::json> out;
        if (!std::filesystem::exists(log)) {
            return out; // nobody has asked for anything
        }
        std::istringstream in(slurp(log));
        for (std::string line; std::getline(in, line);) {
            if (!line.empty()) out.push_back(nlohmann::json::parse(line));
        }
        return out;
    }
};

} // namespace avgen::testsupport
