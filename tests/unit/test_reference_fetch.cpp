// ADR-3102: reference.fetch_image. Every fetch here goes to a local HTTPS server this file starts
// (tests/tools/fetch_test_server.py, with a certificate made for the run), never to the internet. The server is on
// 127.0.0.1, which the default policy refuses: the tests that fetch from it inject a policy (SessionOptions::webFetchPolicy,
// which nothing under src/ sets: the hygiene case at the end) that lets loopback through and trusts the run's certificate.
// Every other guard stays on, and each one has a negative case.

#include "ai/agent_roles.hpp"
#include "ai/context.hpp"
#include "ai/control_plane.hpp"
#include "ai/tool_api.hpp"
#include "api/reference_tools.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "assets/web_fetch.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_fetch_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void spit(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
}

std::string code(const api::CallResult& r) {
    if (r.error) UNSCOPED_INFO(r.error->message);
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

std::vector<std::uint8_t> tinyPng(std::uint32_t w, std::uint32_t h, const fs::path& scratch) {
    std::vector<std::uint8_t> rgba(std::size_t(w) * h * 4, 200);
    const fs::path file = scratch / "tiny-src.png";
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
    const std::string bytes = slurp(file);
    fs::remove(file);
    return {bytes.begin(), bytes.end()};
}

// The local server: a certificate for localhost, 127.0.0.1 and two names the tests pin, and the fixture files.
struct Server {
    fs::path dir;
    fs::path files;
    fs::path log;
    int port = 0;
    pid_t pid = -1;
    std::vector<std::uint8_t> png;

    explicit Server(const std::string& name) : dir(freshDir("server-" + name)), files(dir / "files"), log(dir / "requests.log") {
        fs::create_directories(files);
        const std::string openssl =
            "/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj /CN=localhost -keyout '" +
            (dir / "key.pem").string() + "' -out '" + (dir / "cert.pem").string() +
            "' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:rebind.example,DNS:inside.example' "
            "-addext 'extendedKeyUsage=serverAuth' -addext 'basicConstraints=critical,CA:FALSE' >/dev/null 2>&1";
        REQUIRE(std::system(openssl.c_str()) == 0);

        png = tinyPng(4, 3, dir);
        spit(files / "ok.png", std::string(png.begin(), png.end()));
        spit(files / "page.html", "<!doctype html><html><body><img src=\"ok.png\"></body></html>");
        spit(files / "pic.svg", "<?xml version=\"1.0\"?>\n<svg xmlns=\"http://www.w3.org/2000/svg\"><script>alert(1)</script></svg>");
        spit(files / "pic.webp", std::string("RIFF\x24\0\0\0WEBPVP8 ", 16) + std::string(32, '\0'));
        // Decompression bombs: a real PNG whose header declares 20000 x 10000 pixels (which stb's own limit would
        // still decode, 800 MB), and one declaring 100000 x 100000 (which stb's header read refuses itself).
        const auto declaring = [&](std::uint32_t w, std::uint32_t h) {
            std::string bomb(png.begin(), png.end());
            const auto put32 = [&](std::size_t at, std::uint32_t v) {
                for (int i = 0; i < 4; ++i) bomb[at + i] = static_cast<char>((v >> (24 - 8 * i)) & 0xFF);
            };
            put32(16, w);
            put32(20, h);
            return bomb;
        };
        spit(files / "bomb.png", declaring(20000, 10000));
        spit(files / "giant.png", declaring(100000, 100000));
        spit(files / "zip.png", std::string("PK\x03\x04", 4) + std::string(60, '\0'));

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
    ~Server() {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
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
    [[nodiscard]] std::vector<json> requests() const {
        std::vector<json> out;
        std::istringstream in(slurp(log));
        for (std::string line; std::getline(in, line);) {
            if (!line.empty()) out.push_back(json::parse(line));
        }
        return out;
    }
};

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    Rig(const std::string& name, std::optional<assets::WebFetchPolicy> policy, bool network = true)
        : root(freshDir(name)) {
        fs::create_directories(root / "work");
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root / "work"};
        o.permissions.network = network;
        if (policy) {
            o.webFetchPolicy = std::make_shared<const assets::WebFetchPolicy>(*policy);
        }
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path create(const std::string& name) {
        const auto r = s->call("project.create", json{{"path", (root / "work" / name / "").string()}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        return fs::path(r.result.at("folder").get<std::string>());
    }
    // Runs the fetch to its end: {"code": the error code or "none", "message", "result"}.
    json fetch(const json& args, const char* tool = "reference.fetch_image") {
        const api::CallResult started = s->call(tool, args);
        if (!started.success) {
            return json{{"code", code(started)}, {"message", started.error->message}, {"recovery", started.error->recovery},
                        {"details", started.error->details}};
        }
        REQUIRE(started.job.has_value());
        const api::CallResult done = s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 60000}});
        REQUIRE(done.success);
        const json& job = done.result;
        INFO(job.dump(2));
        if (job.at("state") == "succeeded") {
            return json{{"code", "none"}, {"result", job.at("result")}};
        }
        if (!job.contains("error")) {
            return json{{"code", "job-" + job.at("state").get<std::string>()}, {"message", job.dump()}};
        }
        const json& e = job.at("error");
        return json{{"code", e.value("code", std::string("?"))}, {"message", e.value("message", std::string())}};
    }
};

std::vector<std::string> filesIn(const fs::path& dir) {
    std::vector<std::string> out;
    if (!fs::exists(dir)) return out;
    for (const auto& e : fs::directory_iterator(dir)) out.push_back(e.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

// ---- the address guard -------------------------------------------------------------------------------------------------

TEST_CASE("web fetch: every loopback, private, link-local, CGNAT, multicast and reserved address is refused",
          "[reference][fetch][security]") {
    for (const char* blocked :
         {"127.0.0.1", "127.255.0.9", "0.0.0.0", "10.1.2.3", "172.16.0.1", "172.31.255.255", "192.168.1.1",
          "169.254.169.254", "169.254.0.1", "100.64.0.1", "100.127.255.254", "224.0.0.1", "239.255.255.250",
          "240.0.0.1", "255.255.255.255", "192.0.2.1", "198.18.0.1", "::", "::1", "::ffff:127.0.0.1",
          "::ffff:10.0.0.1", "::ffff:169.254.169.254", "fc00::1", "fd12:3456::1", "fe80::1", "fec0::1", "ff02::1",
          "64:ff9b::a00:1", "64:ff9b::7f00:1", "2002:a00:1::", "2002:7f00:1::", "2001:db8::1", "2001::1", "100::1"}) {
        INFO(blocked);
        CHECK(assets::blockedAddressTextReason(blocked).has_value());
        // And as the socket address the connection would use.
        sockaddr_storage ss{};
        if (::inet_pton(AF_INET, blocked, &reinterpret_cast<sockaddr_in*>(&ss)->sin_addr) == 1) {
            ss.ss_family = AF_INET;
        } else {
            REQUIRE(::inet_pton(AF_INET6, blocked, &reinterpret_cast<sockaddr_in6*>(&ss)->sin6_addr) == 1);
            ss.ss_family = AF_INET6;
        }
        CHECK(assets::blockedAddressReason(reinterpret_cast<const sockaddr&>(ss)).has_value());
    }
    for (const char* open : {"93.184.215.14", "8.8.8.8", "1.1.1.1", "172.32.0.1", "100.128.0.1", "2606:4700::1111",
                             "2a00:1450:4001::200e", "64:ff9b::808:808"}) {
        INFO(open);
        CHECK_FALSE(assets::blockedAddressTextReason(open).has_value());
    }
    CHECK(*assets::blockedAddressTextReason("169.254.169.254") == "link-local (the cloud metadata address is here)");
    CHECK(*assets::blockedAddressTextReason("::1") == "loopback");
}

TEST_CASE("web fetch: only an https URL to a public host without credentials passes the first check",
          "[reference][fetch][security]") {
    const auto kind = [](const std::string& url) {
        const auto e = assets::checkWebUrl(url);
        return e ? e->kind : std::string("ok");
    };
    CHECK(kind("https://images.example.org/brick.png") == "ok");
    CHECK(kind("HTTPS://images.example.org/brick.png") == "ok");
    CHECK(kind("http://images.example.org/brick.png") == "scheme");
    CHECK(kind("file:///etc/passwd") == "scheme");
    CHECK(kind("data:image/png;base64,iVBORw0KGgo=") == "scheme");
    CHECK(kind("ftp://images.example.org/brick.png") == "scheme");
    CHECK(kind("javascript:alert(1)") == "scheme");
    CHECK(kind("avgen://project/x.png") == "scheme");
    CHECK(kind("https://user:secret@images.example.org/brick.png") == "credentials");
    CHECK(kind("https://user@images.example.org/brick.png") == "credentials");
    CHECK(kind("https://169.254.169.254/latest/meta-data/") == "address");
    CHECK(kind("https://127.0.0.1/x.png") == "address");
    CHECK(kind("https://10.0.0.7/x.png") == "address");
    CHECK(kind("https://[::1]/x.png") == "address");
    CHECK(kind("https://[::ffff:192.168.0.1]/x.png") == "address");
    CHECK(kind("https://[fd00::1]/x.png") == "address");
    CHECK(kind("https://2130706433/x.png") == "address"); // 127.0.0.1 written as one number
    CHECK(kind("https://0x7f.1/x.png") == "address");
    CHECK(kind("") == "invalid-url");
    CHECK(kind("https://images.example.org/a b.png") == "invalid-url");
    CHECK(kind("https://images.example.org/a\nb.png") == "invalid-url");
    // A policy that lets loopback through (the tests' own) lets nothing else through.
    assets::WebFetchPolicy loop;
    loop.allowLoopback = true;
    CHECK_FALSE(assets::checkWebUrl("https://127.0.0.1/x.png", loop).has_value());
    CHECK(assets::checkWebUrl("https://10.0.0.7/x.png", loop)->kind == "address");
    CHECK(assets::checkWebUrl("https://169.254.169.254/", loop)->kind == "address");
    CHECK(assets::checkWebUrl("http://127.0.0.1/x.png", loop)->kind == "scheme");
}

TEST_CASE("web fetch: the release policy is the strict one", "[reference][fetch][security]") {
    const assets::WebFetchPolicy p;
    CHECK_FALSE(p.allowLoopback);
    CHECK(p.extraCaFile.empty());
    CHECK(p.pinnedNames.empty());
    CHECK(p.maxBytes == 25u * 1024 * 1024);
    CHECK(p.maxRedirects == 5);
    CHECK(std::string(assets::kWebFetchUserAgent) == "AVGen-ReferenceFetch/1");
}

// ---- names -------------------------------------------------------------------------------------------------------------

TEST_CASE("reference names: one plain name, never a path; the bytes decide the extension", "[reference][fetch][security]") {
    const auto name = [](const std::optional<std::string>& given, const std::string& url = "https://x.example/a/b.png") {
        const auto r = api::referenceBaseName(given, url);
        return r ? *r : std::string("refused");
    };
    CHECK(name("brick wall") == "brick wall");
    CHECK(name("brick.png") == "brick");
    CHECK(name("brick.JPEG") == "brick");
    CHECK(name("v1.2 moss") == "v1.2 moss");
    for (const char* bad : {"../evil", "../../etc/passwd", "a/b", "a\\b", "/abs", ".hidden", "..", ".", "...", "",
                            "  ", "evil:name", "a*b", "name\x01"}) {
        INFO(bad);
        CHECK(name(std::string(bad)) == "refused");
    }
    CHECK(name(std::string("x\0y", 3)) == "refused");
    CHECK(name(std::string(81, 'a')) == "refused");
    // From the URL: the last part of its path, cleaned.
    CHECK(name(std::nullopt, "https://x.example/textures/Old%20Brick.JPG?size=large#top") == "Old-20Brick");
    CHECK(name(std::nullopt, "https://x.example/") == "image");
    CHECK(name(std::nullopt, "https://x.example") == "image");
    CHECK(name(std::nullopt, "https://x.example/..") == "image");
    CHECK(name(std::nullopt, "https://x.example/%2e%2e%2f%2e%2e%2fetc") == "-2e-2e-2f-2e-2e-2fetc");
}

TEST_CASE("reference names: a taken name gets -2, -3; a link at the name is never written through",
          "[reference][fetch][security]") {
    const fs::path dir = freshDir("reserve");
    spit(dir / "brick.png", "old");
    const fs::path outside = dir / "outside.txt";
    spit(outside, "keep");
    fs::create_symlink(outside, dir / "brick-2.png");
    const auto first = api::reserveReferenceNames(dir, "brick", "png");
    REQUIRE(first.has_value());
    CHECK(first->image.filename() == "brick-3.png");
    CHECK(first->source.filename() == "brick-3.source.json");
    const auto second = api::reserveReferenceNames(dir, "brick", "png");
    REQUIRE(second.has_value());
    CHECK(second->image.filename() == "brick-4.png");
    CHECK(slurp(dir / "brick.png") == "old");
    CHECK(slurp(outside) == "keep");
    // A taken source note blocks its image name too.
    spit(dir / "moss.source.json", "{}");
    CHECK(api::reserveReferenceNames(dir, "moss", "jpg")->image.filename() == "moss-2.jpg");
    fs::remove_all(dir);
}

// ---- the tool ----------------------------------------------------------------------------------------------------------

TEST_CASE("reference.fetch_image saves the image and a source note in references/web/", "[reference][fetch]") {
    Server server("ok");
    Rig rig("ok", server.policy());
    const fs::path project = rig.create("Courtyard");
    const json r = rig.fetch(json{{"url", server.url("/redirect?to=" + server.url("/ok.png"))},
                                  {"name", "brick wall"},
                                  {"purpose", "brick reference for the courtyard material"}});
    INFO(r.dump(2));
    REQUIRE(r.at("code") == "none");
    const json& res = r.at("result");
    const fs::path web = project / "references" / "web";
    CHECK(fs::path(res.at("path").get<std::string>()) == web / "brick wall.png");
    CHECK(res.at("relativePath") == "references/web/brick wall.png");
    CHECK(res.at("width") == 4);
    CHECK(res.at("height") == 3);
    CHECK(res.at("bytes") == server.png.size());
    CHECK(res.at("container") == "png");
    CHECK(slurp(web / "brick wall.png") == std::string(server.png.begin(), server.png.end()));
    const json note = json::parse(slurp(web / "brick wall.source.json"));
    CHECK(note.at("url") == server.url("/redirect?to=" + server.url("/ok.png")));
    CHECK(note.at("finalUrl") == server.url("/ok.png"));
    CHECK(note.at("redirects") == json::array({server.url("/ok.png")}));
    CHECK(note.at("contentType") == "image/png");
    CHECK(note.at("bytes") == server.png.size());
    CHECK(note.at("sha256").get<std::string>().size() == 64);
    CHECK(note.at("sha256") == res.at("sha256"));
    CHECK(note.at("width") == 4);
    CHECK(note.at("height") == 3);
    CHECK(note.at("purpose") == "brick reference for the courtyard material");
    CHECK(std::regex_match(note.at("fetchedAt").get<std::string>(), std::regex(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ)")));

    // The same name again: -2, the first untouched.
    const json again = rig.fetch(json{{"url", server.url("/ok.png")}, {"name", "brick wall.png"}});
    REQUIRE(again.at("code") == "none");
    CHECK(again.at("result").at("relativePath") == "references/web/brick wall-2.png");
    CHECK(filesIn(web) == std::vector<std::string>{"brick wall-2.png", "brick wall-2.source.json", "brick wall.png",
                                                   "brick wall.source.json"});
    // No name: from the URL.
    const json unnamed = rig.fetch(json{{"url", server.url("/ok.png")}});
    REQUIRE(unnamed.at("code") == "none");
    CHECK(unnamed.at("result").at("relativePath") == "references/web/ok.png");
}

TEST_CASE("reference.fetch_image sends no cookie, no credentials, nothing about the person or the project",
          "[reference][fetch][security]") {
    Server server("headers");
    Rig rig("headers", server.policy());
    rig.create("Private Name");
    REQUIRE(rig.fetch(json{{"url", server.url("/setcookie")}, {"purpose", "secret purpose text"}}).at("code") == "none");
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].at("path") == "/setcookie");
    CHECK(requests[1].at("path") == "/ok.png");
    for (const json& req : requests) {
        INFO(req.dump(2));
        json headers;
        for (const auto& [k, v] : req.at("headers").items()) {
            std::string lower = k;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
            headers[lower] = v;
        }
        CHECK(headers.at("user-agent") == "AVGen-ReferenceFetch/1");
        CHECK_FALSE(headers.contains("cookie"));
        CHECK_FALSE(headers.contains("authorization"));
        CHECK_FALSE(headers.contains("proxy-authorization"));
        CHECK_FALSE(headers.contains("referer"));
        const std::string all = req.dump();
        CHECK(all.find("Private Name") == std::string::npos);
        CHECK(all.find("secret purpose") == std::string::npos);
        CHECK(all.find(getenv("USER") ? getenv("USER") : "\x01") == std::string::npos);
    }
}

TEST_CASE("reference.fetch_image refuses what is not a PNG, JPEG or HDR, and saves nothing", "[reference][fetch][security]") {
    Server server("formats");
    Rig rig("formats", server.policy());
    const fs::path project = rig.create("Formats");
    struct Case {
        const char* path;
        const char* code;
        const char* says;
    };
    for (const Case& c : {Case{"/pic.svg", "UNSUPPORTED", "SVG"}, Case{"/page.html", "UNSUPPORTED", "html"},
                          Case{"/pic.webp", "UNSUPPORTED", "webp"}, Case{"/zip.png", "UNSUPPORTED", "zip"},
                          Case{"/bomb.png", "INVALID_ARGUMENTS", "20000 x 10000"},
                          Case{"/giant.png", "UNSUPPORTED", "does not read"}}) {
        INFO(c.path);
        const json r = rig.fetch(json{{"url", server.url(c.path)}});
        INFO(r.dump(2));
        CHECK(r.at("code") == c.code);
        CHECK(r.at("message").get<std::string>().find(c.says) != std::string::npos);
    }
    CHECK(filesIn(project / "references" / "web").empty());
}

TEST_CASE("reference.fetch_image stops a file past 25 MB, declared or streamed", "[reference][fetch][security]") {
    Server server("big");
    Rig rig("big", server.policy());
    const fs::path project = rig.create("Big");
    for (const char* path : {"/big", "/big-declared"}) {
        INFO(path);
        const json r = rig.fetch(json{{"url", server.url(path)}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "INVALID_ARGUMENTS");
        CHECK(r.at("message").get<std::string>().find("larger than 25 MB") != std::string::npos);
    }
    CHECK(filesIn(project / "references" / "web").empty());
}

TEST_CASE("reference.fetch_image: redirects are checked hop by hop", "[reference][fetch][security]") {
    Server server("redirects");
    Rig rig("redirects", server.policy());
    const fs::path project = rig.create("Redirects");
    SECTION("to a private address") {
        const json r = rig.fetch(json{{"url", server.url("/redirect?to=https://10.0.0.1/x.png")}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("message").get<std::string>().find("10.0.0.1 is private") != std::string::npos);
    }
    SECTION("to the metadata address") {
        const json r = rig.fetch(json{{"url", server.url("/redirect?to=https://169.254.169.254/latest/meta-data/")}});
        CHECK(r.at("code") == "PERMISSION_DENIED");
    }
    SECTION("to a name that resolves to a private address") {
        assets::WebFetchPolicy p = server.policy();
        p.pinnedNames = {"inside.example:" + std::to_string(server.port) + ":10.0.0.1"};
        Rig pinned("redirects-pinned", p);
        pinned.create("Pinned");
        const std::string to = "https://inside.example:" + std::to_string(server.port) + "/ok.png";
        const json r = pinned.fetch(json{{"url", server.url("/redirect?to=" + to)}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("message").get<std::string>().find("10.0.0.1 is private") != std::string::npos);
    }
    SECTION("from https down to http") {
        const json r = rig.fetch(json{{"url", server.url("/redirect?to=http://localhost:" + std::to_string(server.port) + "/ok.png")}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("message").get<std::string>().find("leave https") != std::string::npos);
    }
    SECTION("to file:") {
        const json r = rig.fetch(json{{"url", server.url("/redirect?to=file:///etc/passwd")}});
        CHECK(r.at("code") == "PERMISSION_DENIED");
    }
    SECTION("more than five") {
        const json r = rig.fetch(json{{"url", server.url("/chain/0")}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("message").get<std::string>().find("more than 5 redirects") != std::string::npos);
        // The first request and five redirects followed: six, never a seventh.
        CHECK(server.requests().size() == 6);
    }
    SECTION("a chain that ends in an image is followed") {
        const std::string five = server.url("/redirect?to=" + server.url("/redirect?to=" + server.url("/ok.png")));
        CHECK(rig.fetch(json{{"url", five}}).at("code") == "none");
    }
    CHECK(filesIn(project / "references" / "web").size() <= 2);
}

TEST_CASE("reference.fetch_image connects only to the address it checked: a name that resolves to loopback is refused",
          "[reference][fetch][security]") {
    Server server("rebind");
    const std::string url = "https://rebind.example:" + std::to_string(server.port) + "/ok.png";
    const std::string pin = "rebind.example:" + std::to_string(server.port) + ":127.0.0.1";
    // The control: with loopback allowed, the pinned name reaches the server, so the refusal below is the guard's.
    {
        assets::WebFetchPolicy p = server.policy();
        p.pinnedNames = {pin};
        Rig rig("rebind-control", p);
        rig.create("Control");
        CHECK(rig.fetch(json{{"url", url}}).at("code") == "none");
    }
    // The strict policy (the release one, plus only the run's certificate and the name's answer): refused at connect.
    assets::WebFetchPolicy strict;
    strict.extraCaFile = server.policy().extraCaFile;
    strict.pinnedNames = {pin};
    Rig rig("rebind", strict);
    const fs::path project = rig.create("Rebind");
    const std::size_t before = server.requests().size();
    const json r = rig.fetch(json{{"url", url}});
    INFO(r.dump(2));
    CHECK(r.at("code") == "PERMISSION_DENIED");
    CHECK(r.at("message").get<std::string>().find("127.0.0.1 is loopback") != std::string::npos);
    CHECK(server.requests().size() == before); // never connected
    CHECK(filesIn(project / "references" / "web").empty());
}

TEST_CASE("reference.fetch_image under the release policy never reaches this machine", "[reference][fetch][security]") {
    Server server("release");
    assets::WebFetchPolicy trustOnly; // the release policy; only the certificate added, so a refusal is not a TLS one
    trustOnly.extraCaFile = server.policy().extraCaFile;
    for (const std::optional<assets::WebFetchPolicy>& policy : {std::optional<assets::WebFetchPolicy>(),
                                                                std::optional<assets::WebFetchPolicy>(trustOnly)}) {
        Rig rig("release", policy);
        rig.create("Release");
        for (const std::string& url : {server.url("/ok.png"), server.url("/ok.png", "127.0.0.1"),
                                       server.url("/ok.png", "[::1]")}) {
            INFO(url);
            const json r = rig.fetch(json{{"url", url}});
            INFO(r.dump(2));
            CHECK(r.at("code") == "PERMISSION_DENIED");
        }
    }
    CHECK(server.requests().empty());
}

TEST_CASE("reference.fetch_image: the name, the project and the permission are checked before anything is fetched",
          "[reference][fetch][security]") {
    Server server("pre");
    SECTION("a name with a path in it") {
        Rig rig("pre-name", server.policy());
        const fs::path project = rig.create("Names");
        for (const char* bad : {"../../escape", "../web2/x", "sub/x", ".hidden", ".."}) {
            INFO(bad);
            const json r = rig.fetch(json{{"url", server.url("/ok.png")}, {"name", bad}});
            CHECK(r.at("code") == "INVALID_ARGUMENTS");
            CHECK(r.at("details").at("field") == "name");
        }
        CHECK_FALSE(fs::exists(project / "references"));
        CHECK_FALSE(fs::exists(project.parent_path() / "escape.png"));
    }
    SECTION("no project folder") {
        Rig rig("pre-project", server.policy());
        const json r = rig.fetch(json{{"url", server.url("/ok.png")}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "FAILED_PRECONDITION");
        CHECK(r.at("message").get<std::string>().find("never been saved") != std::string::npos);
    }
    SECTION("a session without the network permission") {
        Rig rig("pre-network", server.policy(), false);
        rig.create("NoNet");
        const json r = rig.fetch(json{{"url", server.url("/ok.png")}});
        INFO(r.dump(2));
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("recovery") == "start the session with --allow-network");
    }
    CHECK(server.requests().empty());
}

// ---- who may fetch -----------------------------------------------------------------------------------------------------

TEST_CASE("reference.fetch_image: all three roles may fetch, Studio's session may reach the web, and every role is told "
          "when to fetch and that the source is kept",
          "[reference][fetch][ai]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o = ai::studioSessionOptions();
    o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
    CHECK(o.permissions.network);
    CHECK(o.webFetchPolicy == nullptr); // Studio fetches under the release policy
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    const ai::ToolRegistry& tools = (*s)->tools();
    const ai::Tool* tool = tools.find("reference.fetch_image");
    REQUIRE(tool != nullptr);
    CHECK(tool->definition.annotations.permissions == std::vector<std::string>{"write", "network"});
    for (const char* role : {"avgen", "engine", "art"}) {
        INFO(role);
        CHECK(ai::roleMayCall(role, "reference.fetch_image", tools));
    }
    const std::string orchestrator = ai::claudeRoleText();
    CHECK(orchestrator.find("reference.fetch_image") != std::string::npos);
    for (const ai::AgentRole& role : ai::defaultAgentRoles()) {
        if (role.name == ai::kReviewerRole) {
            continue; // ADR-3371: it brings nothing in
        }
        INFO(role.name);
        CHECK(role.prompt.find("reference.fetch_image") != std::string::npos);
        CHECK(role.prompt.find("where it came from") != std::string::npos);
    }
    CHECK(orchestrator.find("where it came from") != std::string::npos);
    // An engine API session is offered no network unless it asks (--allow-network).
    CHECK_FALSE(api::SessionPermissions{}.network);
}

// ---- nothing outside the tests loosens the policy ---------------------------------------------------------------------

TEST_CASE("reference.fetch_image: no product code sets the fetch policy (the tests' loopback door)", "[reference][fetch][hygiene]") {
    const std::regex sets(R"(\bwebFetchPolicy\s*=[^=])");
    std::vector<std::string> offenders;
    for (const auto& e : fs::recursive_directory_iterator(fs::path(AVGEN_SOURCE_DIR) / "src")) {
        if (!e.is_regular_file()) continue;
        const std::string ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" && ext != ".h") continue;
        std::istringstream in(slurp(e.path()));
        for (std::string line; std::getline(in, line);) {
            if (std::regex_search(line, sets)) offenders.push_back(e.path().string() + ": " + line);
        }
    }
    INFO(json(offenders).dump(2));
    CHECK(offenders.empty());
    // And allowLoopback is only ever read in the product.
    const std::string fetch = slurp(fs::path(AVGEN_SOURCE_DIR) / "src" / "assets" / "web_fetch.cpp");
    CHECK_FALSE(std::regex_search(fetch, std::regex(R"(allowLoopback\s*=[^=])")));
}

// ---- Save As carries the references -----------------------------------------------------------------------------------

TEST_CASE("project.save_as carries references/, web fetches and their notes included", "[reference][project]") {
    Rig rig("saveas", std::nullopt);
    const fs::path project = rig.create("Source");
    fs::create_directories(project / "references" / "web");
    spit(project / "references" / "web" / "brick.png", "png bytes");
    spit(project / "references" / "web" / "brick.source.json", "{\"url\":\"https://x.example/brick.png\"}");
    spit(project / "references" / "moodboard.jpg", "jpg bytes");
    const auto r = rig.s->call("project.save_as", json{{"path", (rig.root / "work" / "Copy" / "").string()}});
    INFO(code(r));
    REQUIRE(r.success);
    const fs::path copy = rig.root / "work" / "Copy";
    CHECK(slurp(copy / "references" / "web" / "brick.png") == "png bytes");
    CHECK(slurp(copy / "references" / "web" / "brick.source.json") == "{\"url\":\"https://x.example/brick.png\"}");
    CHECK(slurp(copy / "references" / "moodboard.jpg") == "jpg bytes");
}

// ---- reference.fetch_file (ADR-3102 amendment): a model or an animation file --------------------------------------------

namespace {

// A minimal glTF 2.0 binary: the header and one JSON chunk, padded to four bytes as the format asks.
std::string glb(const std::string& jsonText, int lengthSkew = 0) {
    std::string j = jsonText;
    while (j.size() % 4 != 0) j += ' ';
    const auto le = [](std::uint32_t v) {
        std::string out(4, '\0');
        for (int i = 0; i < 4; ++i) out[i] = static_cast<char>((v >> (8 * i)) & 0xFF);
        return out;
    };
    return "glTF" + le(2) + le(std::uint32_t(20 + j.size() + lengthSkew)) + le(std::uint32_t(j.size())) + le(0x4E4F534A) + j;
}

std::string fbxBinary(std::uint32_t version) {
    std::string out("Kaydara FBX Binary  \0\x1a\0", 23);
    for (int i = 0; i < 4; ++i) out += static_cast<char>((version >> (8 * i)) & 0xFF);
    return out + std::string(64, '\0');
}

const std::string kBvh = "HIERARCHY\nROOT hip\n{\nOFFSET 0 0 0\nCHANNELS 6 Xposition Yposition Zposition Zrotation "
                         "Xrotation Yrotation\nEnd Site\n{\nOFFSET 0 10 0\n}\n}\nMOTION\nFrames: 2\nFrame Time: "
                         "0.0333333\n0 0 0 0 0 0\n0 0 1 0 0 0\n";

void serveModels(Server& server) {
    spit(server.files / "walk.bvh", kBvh);
    spit(server.files / "deer.glb", glb(R"({"asset":{"version":"2.0"},"scenes":[{"nodes":[]}]})"));
    spit(server.files / "unicorn.fbx", fbxBinary(7400));
    spit(server.files / "ascii.fbx", "; FBX 7.4.0 project file\nFBXHeaderExtension: {\n}\n");
    spit(server.files / "old.fbx", fbxBinary(6100));
    spit(server.files / "cut.glb", glb(R"({"asset":{"version":"2.0"}})", 64));
    spit(server.files / "outside.glb", glb(R"({"asset":{"version":"2.0"},"buffers":[{"uri":"../secret.bin","byteLength":4}]})"));
    spit(server.files / "gltf1.glb", glb(R"({"asset":{"version":"1.0"}})"));
    spit(server.files / "binary.bvh", std::string("HIERARCHY\nROOT a\n{\n\0\0\0}\nMOTION\nFrames: 1\n", 40));
    spit(server.files / "scene.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"uri":"scene.bin"}]})");
}

json fileArgs(const std::string& url, const std::string& name = {}) {
    json a{{"url", url},
           {"licence", "CC0 1.0"},
           {"pageUrl", "https://example.org/motions/walk"},
           {"licenceUrl", "https://creativecommons.org/publicdomain/zero/1.0/"},
           {"licenceText", "No rights reserved."},
           {"purpose", "a walk to retarget onto the deer"}};
    if (!name.empty()) a["name"] = name;
    return a;
}

} // namespace

TEST_CASE("reference.fetch_file saves a BVH, a GLB and a binary FBX with a note of the page and the licence",
          "[reference][fetch][rig]") {
    Server server("files");
    serveModels(server);
    Rig rig("files", server.policy());
    const fs::path project = rig.create("Forest");
    const fs::path web = project / "references" / "web";
    struct Case {
        const char* path;
        const char* name;
        const char* saved;
        const char* format;
    };
    for (const Case& c : {Case{"/walk.bvh", "deer walk", "deer walk.bvh", "bvh"}, Case{"/deer.glb", "", "deer.glb", "glb"},
                          Case{"/unicorn.fbx", "unicorn.fbx", "unicorn.fbx", "fbx"}}) {
        INFO(c.path);
        const json r = rig.fetch(fileArgs(server.url(c.path), c.name), "reference.fetch_file");
        INFO(r.dump(2));
        REQUIRE(r.at("code") == "none");
        const json& res = r.at("result");
        CHECK(res.at("relativePath") == std::string("references/web/") + c.saved);
        CHECK(res.at("format") == c.format);
        CHECK(slurp(web / c.saved) == slurp(server.files / fs::path(c.path).filename()));
        const std::string stem = fs::path(c.saved).stem().string();
        const json note = json::parse(slurp(web / (stem + ".source.json")));
        CHECK(note.at("url") == server.url(c.path));
        CHECK(note.at("pageUrl") == "https://example.org/motions/walk");
        CHECK(note.at("licence") == "CC0 1.0");
        CHECK(note.at("licenceUrl") == "https://creativecommons.org/publicdomain/zero/1.0/");
        CHECK(note.at("licenceText") == "No rights reserved.");
        CHECK(note.at("format") == c.format);
        CHECK(note.at("sha256") == res.at("sha256"));
        CHECK(note.at("purpose") == "a walk to retarget onto the deer");
    }
    // A taken name gets -2; nothing is overwritten.
    const json again = rig.fetch(fileArgs(server.url("/walk.bvh"), "deer walk"), "reference.fetch_file");
    REQUIRE(again.at("code") == "none");
    CHECK(again.at("result").at("relativePath") == "references/web/deer walk-2.bvh");
    // A long licence text is kept, cut at 20,000 characters, and says so.
    json longText = fileArgs(server.url("/walk.bvh"), "long licence");
    longText["licenceText"] = std::string(30000, 'x');
    const json cut = rig.fetch(longText, "reference.fetch_file");
    REQUIRE(cut.at("code") == "none");
    const json note = json::parse(slurp(web / "long licence.source.json"));
    CHECK(note.at("licenceText").get<std::string>().size() == 20000);
    CHECK(note.at("licenceTextTruncated") == true);
}

TEST_CASE("reference.fetch_file refuses what is not a GLB, binary FBX, BVH or zip of them, and saves nothing",
          "[reference][fetch][rig][security]") {
    Server server("file-formats");
    serveModels(server);
    Rig rig("file-formats", server.policy());
    const fs::path project = rig.create("Formats");
    struct Case {
        const char* path;
        const char* says;
    };
    for (const Case& c : {Case{"/page.html", "web page"}, Case{"/ascii.fbx", "ASCII FBX"}, Case{"/old.fbx", "6100"},
                          Case{"/cut.glb", "declared length"}, Case{"/outside.glb", "other files"},
                          Case{"/gltf1.glb", "glTF 2.0"}, Case{"/binary.bvh", "bytes a motion-capture text does not"},
                          Case{"/ok.png", "reference.fetch_image"}, Case{"/scene.gltf", ".gltf"},
                          Case{"/pic.svg", "image (svg)"}}) {
        INFO(c.path);
        const json r = rig.fetch(fileArgs(server.url(c.path)), "reference.fetch_file");
        INFO(r.dump(2));
        CHECK(r.at("code") == "UNSUPPORTED");
        CHECK(r.at("message").get<std::string>().find(c.says) != std::string::npos);
    }
    CHECK(filesIn(project / "references" / "web").empty());
}

TEST_CASE("reference.fetch_file: https only, public addresses only, a licence and a plain name, all before any fetch",
          "[reference][fetch][rig][security]") {
    Server server("file-pre");
    serveModels(server);
    Rig rig("file-pre", server.policy());
    const fs::path project = rig.create("Pre");
    for (const char* url : {"http://example.org/walk.bvh", "file:///etc/passwd", "ftp://example.org/walk.bvh",
                            "https://10.0.0.1/walk.bvh", "https://169.254.169.254/latest/meta-data/",
                            "https://192.168.1.10/walk.bvh", "https://[fd00::1]/walk.bvh",
                            "https://user:secret@example.org/walk.bvh"}) {
        INFO(url);
        const json r = rig.fetch(fileArgs(url), "reference.fetch_file");
        INFO(r.dump(2));
        CHECK((r.at("code") == "PERMISSION_DENIED" || r.at("code") == "INVALID_ARGUMENTS"));
        CHECK(r.at("details").at("field") == "url");
    }
    for (const char* bad : {"../../escape", "../web2/x", "sub/x", "a\\b", ".hidden", ".."}) {
        INFO(bad);
        const json r = rig.fetch(fileArgs(server.url("/walk.bvh"), bad), "reference.fetch_file");
        CHECK(r.at("code") == "INVALID_ARGUMENTS");
        CHECK(r.at("details").at("field") == "name");
    }
    for (const json& licence : {json(nullptr), json(""), json("   "), json(std::string(201, 'c'))}) {
        json a = fileArgs(server.url("/walk.bvh"));
        if (licence.is_null()) {
            a.erase("licence");
        } else {
            a["licence"] = licence;
        }
        const json r = rig.fetch(a, "reference.fetch_file");
        INFO(r.dump(2));
        CHECK(r.at("code") == "INVALID_ARGUMENTS");
    }
    CHECK(server.requests().empty());
    CHECK_FALSE(fs::exists(project / "references" / "web"));
    // A redirect to a private address, and the release policy, refuse just as an image's fetch does.
    const json redirected = rig.fetch(fileArgs(server.url("/redirect?to=https://10.0.0.1/walk.bvh")), "reference.fetch_file");
    CHECK(redirected.at("code") == "PERMISSION_DENIED");
    Rig release("file-release", std::nullopt);
    release.create("Release");
    const json r = release.fetch(fileArgs(server.url("/walk.bvh")), "reference.fetch_file");
    CHECK(r.at("code") == "PERMISSION_DENIED");
    CHECK(server.requests().size() == 1); // the redirect's first hop only
}

TEST_CASE("reference.fetch_file stops a file past its cap, declared or streamed; the release cap is 100 MB",
          "[reference][fetch][rig][security]") {
    CHECK(assets::WebFetchPolicy{}.maxFileBytes == 100u * 1024 * 1024);
    CHECK(assets::WebFetchPolicy{}.maxBytes == 25u * 1024 * 1024); // images keep theirs
    Server server("file-big");
    assets::WebFetchPolicy policy = server.policy();
    policy.maxFileBytes = 2u * 1024 * 1024;
    Rig rig("file-big", policy);
    const fs::path project = rig.create("Big");
    for (const char* path : {"/big", "/big-declared"}) {
        INFO(path);
        const json r = rig.fetch(fileArgs(server.url(path)), "reference.fetch_file");
        INFO(r.dump(2));
        CHECK(r.at("code") == "INVALID_ARGUMENTS");
        CHECK(r.at("message").get<std::string>().find("larger than 2 MB") != std::string::npos);
    }
    CHECK(filesIn(project / "references" / "web").empty());
}

TEST_CASE("reference.fetch_file unpacks a zip into its own folder, keeping only models, animations, textures and text; "
          "a path that climbs out refuses the whole archive",
          "[reference][fetch][rig][security]") {
    Server server("file-zip");
    Rig rig("file-zip", server.policy());
    const fs::path project = rig.create("Zips");
    const fs::path web = project / "references" / "web";
    const json ok = rig.fetch(fileArgs(server.url("/zip/ok"), "mocap pack"), "reference.fetch_file");
    INFO(ok.dump(2));
    REQUIRE(ok.at("code") == "none");
    CHECK(ok.at("result").at("format") == "zip");
    CHECK(ok.at("result").at("relativePath") == "references/web/mocap pack");
    CHECK(fs::is_regular_file(web / "mocap pack" / "pack" / "walk.bvh"));
    CHECK(fs::is_regular_file(web / "mocap pack" / "pack" / "readme.txt"));
    CHECK(fs::is_regular_file(web / "mocap pack" / "pack" / "tex.png"));
    CHECK_FALSE(fs::exists(web / "mocap pack" / "pack" / "run.py"));
    CHECK_FALSE(fs::exists(web / "mocap pack" / "pack" / "tool.exe"));
    CHECK_FALSE(fs::exists(web / "mocap pack" / "pack" / "fake.glb"));
    const json note = json::parse(slurp(web / "mocap pack.source.json"));
    CHECK(note.at("licence") == "CC0 1.0");
    CHECK(note.at("files") == json::array({"pack/walk.bvh", "pack/readme.txt", "pack/tex.png"}));
    std::set<std::string> skipped;
    for (const json& sk : note.at("skipped")) skipped.insert(sk.at("name").get<std::string>());
    CHECK(skipped == std::set<std::string>{"pack/run.py", "pack/tool.exe", "pack/fake.glb"});
    // No executable bit survives.
    const auto perms = fs::status(web / "mocap pack" / "pack" / "walk.bvh").permissions();
    CHECK((perms & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) == fs::perms::none);
    // Zip-slip and an absolute entry refuse the whole archive: nothing is unpacked, inside or outside the project.
    for (const char* kind : {"slip", "abs"}) {
        INFO(kind);
        const json r = rig.fetch(fileArgs(server.url(std::string("/zip/") + kind), kind), "reference.fetch_file");
        INFO(r.dump(2));
        CHECK(r.at("code") == "UNSUPPORTED");
        CHECK_FALSE(fs::exists(web / kind));
        CHECK_FALSE(fs::exists(web / (std::string(kind) + ".source.json")));
    }
    CHECK_FALSE(fs::exists(project / "references" / "evil.bvh"));
    CHECK_FALSE(fs::exists(web.parent_path() / "evil.bvh"));
    CHECK_FALSE(fs::exists("/tmp/evil.bvh"));
    // A zip with no model or animation in it is not kept either.
    const json none = rig.fetch(fileArgs(server.url("/zip/nomodel"), "empty pack"), "reference.fetch_file");
    CHECK(none.at("code") == "UNSUPPORTED");
    CHECK_FALSE(fs::exists(web / "empty pack"));
    // Only the first pack and its note remain; no temporary archive is left behind.
    CHECK(filesIn(web) == std::vector<std::string>{"mocap pack", "mocap pack.source.json"});
}

TEST_CASE("reference.fetch_file: every role may call it, it is a network tool, and the art agent is told to prefer "
          "CC0 and never sign in",
          "[reference][fetch][rig][ai]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o = ai::studioSessionOptions();
    o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    const ai::ToolRegistry& tools = (*s)->tools();
    const ai::Tool* tool = tools.find("reference.fetch_file");
    REQUIRE(tool != nullptr);
    CHECK(tool->definition.annotations.permissions == std::vector<std::string>{"write", "network"});
    for (const char* role : {"avgen", "engine", "art"}) {
        INFO(role);
        CHECK(ai::roleMayCall(role, "reference.fetch_file", tools));
    }
    CHECK(ai::claudeRoleText().find("reference.fetch_file") != std::string::npos);
    for (const ai::AgentRole& role : ai::defaultAgentRoles()) {
        if (role.name == ai::kReviewerRole) {
            continue; // ADR-3371: it brings nothing in
        }
        INFO(role.name);
        CHECK(role.prompt.find("reference.fetch_file") != std::string::npos);
        CHECK(role.prompt.find("never a site that needs a sign-in") != std::string::npos);
    }
    // A session without the network permission is refused before anything happens.
    Server server("file-nonet");
    serveModels(server);
    Rig rig("file-nonet", server.policy(), false);
    rig.create("NoNet");
    const json r = rig.fetch(fileArgs(server.url("/walk.bvh")), "reference.fetch_file");
    CHECK(r.at("code") == "PERMISSION_DENIED");
    CHECK(server.requests().empty());
}

// ---- reference.fetch_texture_set -----------------------------------------------------------------------------------------

namespace {

// The policy the texture tests use: the local server only, under the name "localhost" (127.0.0.1 is another host).
assets::WebFetchPolicy texturePolicy(const Server& server) {
    assets::WebFetchPolicy p = server.policy();
    p.allowedHosts = {"localhost"};
    return p;
}

json textureArgs(const std::vector<std::string>& urls, const std::string& name = {}) {
    json a{{"urls", urls},
           {"licence", "CC0"},
           {"pageUrl", "https://ambientcg.com/view?id=Moss001"},
           {"purpose", "forest floor under the oak"}};
    if (!name.empty()) a["name"] = name;
    return a;
}

void servePolyHavenSet(Server& server) {
    const std::string png(server.png.begin(), server.png.end());
    for (const char* f : {"rock_diff_1k.png", "rock_nor_gl_1k.png", "rock_nor_dx_1k.png", "rock_arm_1k.png", "rock_disp_1k.png"}) {
        spit(server.files / f, png);
    }
    spit(server.files / "rock_bad_1k.png", "<svg xmlns=\"http://www.w3.org/2000/svg\"><script>alert(1)</script></svg>");
}

} // namespace

TEST_CASE("texture map names: the usual suffixes of ambientCG and Poly Haven are recognised, and a normal map says its "
          "convention",
          "[reference][fetch][texture]") {
    struct Row {
        const char* file;
        const char* role;
        const char* convention;
    };
    for (const Row& r : std::vector<Row>{
             {"Moss001_2K-PNG_Color.png", "baseColor", ""},
             {"Moss001_2K-PNG_NormalGL.png", "normal", "opengl"},
             {"Moss001_2K-PNG_NormalDX.png", "normal", "directx"},
             {"Moss001_2K-PNG_Roughness.jpg", "roughness", ""},
             {"Moss001_2K-PNG_AmbientOcclusion.png", "ao", ""},
             {"Moss001_2K-PNG_Displacement.png", "height", ""},
             {"Moss001_2K-PNG_Metalness.png", "metalness", ""},
             {"Moss001_2K-PNG_Opacity.png", "opacity", ""},
             {"rock_boulder_diff_8k.png", "baseColor", ""},
             {"rock_boulder_nor_gl_4k.exr", "normal", "opengl"},
             {"rock_boulder_nor_dx_4k.png", "normal", "directx"},
             {"rock_boulder_rough_2k.jpg", "roughness", ""},
             {"rock_boulder_ao_1k.png", "ao", ""},
             {"rock_boulder_disp_1k.png", "height", ""},
             {"rock_boulder_arm_1k.png", "orm", ""},
             {"rock_boulder_metal_1k.png", "metalness", ""},
             {"Bark_albedo.png", "baseColor", ""},
             {"Bark_normal.png", "normal", "unknown"},
             {"Bark_height.png", "height", ""},
             {"Bark_BaseColor.png", "baseColor", ""},
             {"Bark_emission.png", "emissive", ""},
             {"preview.png", "other", ""},
             {"Moss001.png", "other", ""}}) {
        INFO(r.file);
        const api::TextureMapKind k = api::classifyTextureMap(r.file);
        CHECK(k.role == r.role);
        CHECK(k.convention == r.convention);
    }
}

TEST_CASE("reference.fetch_texture_set: a zip's images land in references/textures/<name>/, everything else is dropped and "
          "listed, the source note says where it came from, and the maps are mapped to AV Gen's slots",
          "[reference][fetch][texture]") {
    Server server("tex-zip");
    Rig rig("tex-zip", texturePolicy(server));
    const fs::path project = rig.create("Tex");
    const json r = rig.fetch(textureArgs({server.url("/zip/tex")}, "moss floor"), "reference.fetch_texture_set");
    INFO(r.dump(2));
    REQUIRE(r.at("code") == "none");
    const fs::path set = project / "references" / "textures" / "moss floor";
    CHECK(r.at("result").at("relativePath") == "references/textures/moss floor");
    for (const char* f : {"Color", "NormalGL", "NormalDX", "Roughness", "AmbientOcclusion", "Displacement", "Metalness"}) {
        CHECK(fs::is_regular_file(set / (std::string("Moss001_2K-PNG_") + f + ".png")));
    }
    CHECK(fs::is_regular_file(set / "Moss001_2K-PNG_Extra.exr"));
    // Dropped: anything that is not a PNG, JPEG or EXR by name and by its bytes, each with a reason.
    std::set<std::string> dropped;
    for (const json& d : r.at("result").at("dropped")) {
        dropped.insert(d.at("name").get<std::string>());
        CHECK_FALSE(d.at("why").get<std::string>().empty());
    }
    CHECK(dropped == std::set<std::string>{"Moss001_2K-PNG.usdc", "Moss001_2K-PNG.mtlx", "Moss001.png", "preview.mp4",
                                           "license.txt", "run.sh"});
    for (const std::string& d : dropped) CHECK_FALSE(fs::exists(set / d));
    // The mapping: OpenGL normal over DirectX when both are there, height from the displacement, an occlusion/roughness/
    // metalness trio still to be packed.
    const json& maps = r.at("result").at("maps");
    CHECK(maps.at("baseColor") == "references/textures/moss floor/Moss001_2K-PNG_Color.png");
    CHECK(maps.at("normal") == "references/textures/moss floor/Moss001_2K-PNG_NormalGL.png");
    CHECK(maps.at("height") == "references/textures/moss floor/Moss001_2K-PNG_Displacement.png");
    CHECK(maps.at("orm").is_null());
    CHECK(r.at("result").at("ormFrom").at("ao") == "references/textures/moss floor/Moss001_2K-PNG_AmbientOcclusion.png");
    CHECK(r.at("result").at("ormFrom").at("roughness") == "references/textures/moss floor/Moss001_2K-PNG_Roughness.png");
    CHECK(r.at("result").at("ormFrom").at("metalness") == "references/textures/moss floor/Moss001_2K-PNG_Metalness.png");
    CHECK(r.at("result").at("normal").at("convention") == "opengl");
    CHECK(r.at("result").at("normal").at("flipGreen") == false);
    // The source note: URL, licence as stated, date, what was kept and dropped.
    const json note = json::parse(slurp(project / "references" / "textures" / "moss floor.source.json"));
    CHECK(note.at("textureSet") == true);
    CHECK(note.at("urls") == json::array({server.url("/zip/tex")}));
    CHECK(note.at("licence") == "CC0");
    CHECK(note.at("pageUrl") == "https://ambientcg.com/view?id=Moss001");
    CHECK(note.at("fetchedAt").get<std::string>().size() == 20); // 2026-12-21T15:00:00Z
    CHECK(note.at("cardImage") == "references/textures/moss floor/Moss001_2K-PNG_Color.png");
    CHECK(note.at("dropped").size() == 6);
    CHECK(note.at("maps").at("normal") == maps.at("normal"));
    // A name already taken gets -2: nothing is overwritten.
    const json again = rig.fetch(textureArgs({server.url("/zip/tex")}, "moss floor"), "reference.fetch_texture_set");
    REQUIRE(again.at("code") == "none");
    CHECK(again.at("result").at("relativePath") == "references/textures/moss floor-2");
}

TEST_CASE("reference.fetch_texture_set: a DirectX normal map is flagged, with how to turn it to OpenGL; Poly Haven's separate "
          "files and its packed ARM map are mapped too",
          "[reference][fetch][texture]") {
    Server server("tex-dx");
    servePolyHavenSet(server);
    Rig rig("tex-dx", texturePolicy(server));
    rig.create("Dx");
    const json dx = rig.fetch(textureArgs({server.url("/zip/texdx")}, "brick"), "reference.fetch_texture_set");
    INFO(dx.dump(2));
    REQUIRE(dx.at("code") == "none");
    CHECK(dx.at("result").at("normal").at("convention") == "directx");
    CHECK(dx.at("result").at("normal").at("flipGreen") == true);
    const std::string how = dx.at("result").at("normal").at("how");
    CHECK(how.find("green") != std::string::npos);
    CHECK(how.find("OpenGL") != std::string::npos);
    CHECK(dx.at("result").at("maps").at("normal") == "references/textures/brick/Brick_NormalDX.png");
    bool warned = false;
    for (const json& w : dx.at("result").at("warnings")) warned = warned || w.get<std::string>().find("DirectX") != std::string::npos;
    CHECK(warned);

    const json ph = rig.fetch(textureArgs({server.url("/rock_diff_1k.png"), server.url("/rock_nor_gl_1k.png"),
                                           server.url("/rock_nor_dx_1k.png"), server.url("/rock_arm_1k.png"),
                                           server.url("/rock_disp_1k.png"), server.url("/rock_bad_1k.png")},
                                          "boulder"),
                              "reference.fetch_texture_set");
    INFO(ph.dump(2));
    REQUIRE(ph.at("code") == "none");
    const json& maps = ph.at("result").at("maps");
    CHECK(maps.at("baseColor") == "references/textures/boulder/rock_diff_1k.png");
    CHECK(maps.at("normal") == "references/textures/boulder/rock_nor_gl_1k.png");
    CHECK(maps.at("orm") == "references/textures/boulder/rock_arm_1k.png"); // ARM is AO, roughness, metalness: AV Gen's orm
    CHECK(maps.at("height") == "references/textures/boulder/rock_disp_1k.png");
    CHECK(ph.at("result").at("dropped").size() == 1); // the one that is an SVG, not a picture
    CHECK(ph.at("result").at("dropped")[0].at("name") == "rock_bad_1k.png");
    CHECK_FALSE(fs::exists(rig.root / "work" / "Dx" / "references" / "textures" / "boulder" / "rock_bad_1k.png"));
}

TEST_CASE("reference.fetch_texture_set: only the allowed sites, on every hop; any other host and any redirect off the list is "
          "refused with nothing saved",
          "[reference][fetch][texture][security]") {
    Server server("tex-hosts");
    Rig rig("tex-hosts", texturePolicy(server));
    const fs::path project = rig.create("Hosts");
    const fs::path textures = project / "references" / "textures";
    // The release list is the three sites, exactly.
    CHECK(api::kTextureSetHosts == std::vector<std::string>{"polyhaven.com", "dl.polyhaven.org", "ambientcg.com"});
    // The server's other name (127.0.0.1) is not on this test's list: refused before any connection.
    const json other = rig.fetch(textureArgs({server.url("/zip/tex", "127.0.0.1")}), "reference.fetch_texture_set");
    CHECK(other.at("code") == "PERMISSION_DENIED");
    CHECK(server.requests().empty());
    // A redirect from a listed host to an unlisted one is refused hop by hop; the first request was made, the second never.
    const json hop = rig.fetch(
        textureArgs({server.url("/redirect?to=" + server.url("/zip/tex", "127.0.0.1"))}), "reference.fetch_texture_set");
    INFO(hop.dump(2));
    CHECK(hop.at("code") == "PERMISSION_DENIED");
    CHECK(hop.at("message").get<std::string>().find("redirect") != std::string::npos);
    CHECK(server.requests().size() == 1);
    CHECK_FALSE(fs::exists(textures));
    // Under the release policy nothing but the three sites is reached: no connection to anything else, a look-alike
    // included.
    Rig release("tex-release", std::nullopt);
    const fs::path rp = release.create("Release");
    for (const char* url : {"https://example.com/Moss.zip", "https://polyhaven.com.evil.example/a.png",
                            "https://evilpolyhaven.com/a.png", "https://www.polyhaven.com/a.png"}) {
        INFO(url);
        const json r = release.fetch(textureArgs({url}), "reference.fetch_texture_set");
        CHECK(r.at("code") == "PERMISSION_DENIED");
        CHECK(r.at("message").get<std::string>().find("polyhaven.com") != std::string::npos);
    }
    // The three sites pass the first check (and plain http or an address does not).
    for (const char* url : {"http://ambientcg.com/get?file=a.zip", "https://127.0.0.1/a.zip", "https://user:pw@polyhaven.com/a.png"}) {
        INFO(url);
        CHECK(release.fetch(textureArgs({url}), "reference.fetch_texture_set").at("code") == "PERMISSION_DENIED");
    }
    CHECK_FALSE(fs::exists(rp / "references" / "textures"));
}

TEST_CASE("reference.fetch_texture_set: a set past the size cap is stopped and nothing is saved; the release cap is 200 MB",
          "[reference][fetch][texture][security]") {
    CHECK(assets::WebFetchPolicy{}.maxTextureSetBytes == 200u * 1024u * 1024u);
    Server server("tex-big");
    assets::WebFetchPolicy policy = texturePolicy(server);
    policy.maxTextureSetBytes = 1u * 1024u * 1024u;
    Rig rig("tex-big", policy);
    const fs::path project = rig.create("Big");
    for (const char* path : {"/big", "/big-declared"}) {
        INFO(path);
        const json r = rig.fetch(textureArgs({server.url(path)}), "reference.fetch_texture_set");
        CHECK(r.at("code") == "INVALID_ARGUMENTS");
        CHECK(r.at("message").get<std::string>().find("MB") != std::string::npos);
    }
    CHECK_FALSE(fs::exists(project / "references" / "textures"));
}

TEST_CASE("reference.fetch_texture_set: a zip with no image, a zip that escapes its folder and a page are refused, saving "
          "nothing; the name, the licence and the permission are checked first",
          "[reference][fetch][texture][security]") {
    Server server("tex-bad");
    spit(server.files / "pic.html", "<!doctype html><html><body>hi</body></html>");
    Rig rig("tex-bad", texturePolicy(server));
    const fs::path project = rig.create("Bad");
    const fs::path textures = project / "references" / "textures";
    for (const char* kind : {"texnone", "texslip"}) {
        INFO(kind);
        const json r = rig.fetch(textureArgs({server.url(std::string("/zip/") + kind)}, kind), "reference.fetch_texture_set");
        CHECK(r.at("code") == "UNSUPPORTED");
        CHECK_FALSE(fs::exists(textures / kind));
        CHECK_FALSE(fs::exists(textures / (std::string(kind) + ".source.json")));
    }
    CHECK_FALSE(fs::exists(project / "references" / "evil.png"));
    CHECK_FALSE(fs::exists(textures.parent_path() / "evil.png"));
    CHECK(rig.fetch(textureArgs({server.url("/pic.html")}), "reference.fetch_texture_set").at("code") == "UNSUPPORTED");
    // Before anything is fetched: no urls, too many, a zip mixed with images, a path for a name, no licence.
    const size_t before = server.requests().size();
    CHECK(rig.fetch(textureArgs({}), "reference.fetch_texture_set").at("code") == "INVALID_ARGUMENTS");
    CHECK(rig.fetch(textureArgs(std::vector<std::string>(13, server.url("/ok.png"))), "reference.fetch_texture_set").at("code") ==
          "INVALID_ARGUMENTS");
    CHECK(rig.fetch(textureArgs({server.url("/ok.png")}, "../x"), "reference.fetch_texture_set").at("code") == "INVALID_ARGUMENTS");
    json noLicence = textureArgs({server.url("/ok.png")});
    noLicence.erase("licence");
    CHECK(rig.fetch(noLicence, "reference.fetch_texture_set").at("code") == "INVALID_ARGUMENTS");
    CHECK(server.requests().size() == before); // none of those reached the server
    // A .zip is fetched alone: with other files beside it, nothing is kept.
    const json mixed = rig.fetch(textureArgs({server.url("/zip/tex"), server.url("/ok.png")}, "mixed"), "reference.fetch_texture_set");
    CHECK(mixed.at("code") == "INVALID_ARGUMENTS");
    CHECK_FALSE(fs::exists(textures / "mixed"));
    // A session without the network permission is refused before anything happens.
    Rig nonet("tex-nonet", texturePolicy(server), false);
    nonet.create("NoNet");
    CHECK(nonet.fetch(textureArgs({server.url("/ok.png")}), "reference.fetch_texture_set").at("code") == "PERMISSION_DENIED");
}

TEST_CASE("reference.fetch_texture_set is a network tool for every role, and the art agent is told to use it only after the "
          "library and a graph",
          "[reference][fetch][texture][ai]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o = ai::studioSessionOptions();
    o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    const ai::ToolRegistry& tools = (*s)->tools();
    const ai::Tool* tool = tools.find("reference.fetch_texture_set");
    REQUIRE(tool != nullptr);
    CHECK(tool->definition.annotations.permissions == std::vector<std::string>{"write", "network"});
    for (const char* role : {"avgen", "engine", "art"}) {
        INFO(role);
        CHECK(ai::roleMayCall(role, "reference.fetch_texture_set", tools));
    }
    for (const ai::AgentRole& role : ai::defaultAgentRoles()) {
        if (role.name == ai::kReviewerRole) {
            continue; // ADR-3371: it brings nothing in
        }
        INFO(role.name);
        CHECK(role.prompt.find("reference.fetch_texture_set") != std::string::npos);
        CHECK(role.prompt.find("Poly Haven") != std::string::npos);
    }
}

TEST_CASE("reference.board puts saved reference images on one picture in references/boards/, with a note naming each source",
          "[reference][board]") {
    Server server("board");
    Rig rig("board", server.policy());
    const fs::path project = rig.create("Forest");
    REQUIRE(rig.fetch(json{{"url", server.url("/ok.png")}, {"name", "bark"}}).at("code") == "none");
    REQUIRE(rig.fetch(json{{"url", server.url("/ok.png")}, {"name", "moss"}}).at("code") == "none");
    const auto board = [&](const json& args) {
        const api::CallResult started = rig.s->call("reference.board", args);
        if (!started.success) {
            return json{{"code", code(started)}, {"message", started.error->message}};
        }
        const api::CallResult done = rig.s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 60000}});
        REQUIRE(done.success);
        INFO(done.result.dump(2));
        REQUIRE(done.result.at("state") == "succeeded");
        return json{{"code", "none"}, {"result", done.result.at("result")}};
    };
    const json made = board(json{{"images", json::array({"references/web/bark.png", "references/web/moss.png"})},
                                 {"name", "tree bark"},
                                 {"title", "bark and moss"}});
    INFO(made.dump(2));
    REQUIRE(made.at("code") == "none");
    CHECK(made.at("result").at("relativePath") == "references/boards/tree bark.png");
    CHECK(made.at("result").at("images") == 2);
    const fs::path png = project / "references" / "boards" / "tree bark.png";
    REQUIRE(fs::is_regular_file(png));
    const json note = json::parse(slurp(project / "references" / "boards" / "tree bark.source.json"));
    CHECK(note.at("board") == true);
    CHECK(note.at("title") == "bark and moss");
    REQUIRE(note.at("members").size() == 2);
    CHECK(note.at("members")[0].at("path") == "references/web/bark.png");
    CHECK(note.at("members")[0].at("host") == "localhost");
    CHECK(slurp(project / "references" / "web" / "bark.png") == std::string(server.png.begin(), server.png.end()));

    // The same name again: -2, nothing overwritten.
    const json again = board(json{{"images", json::array({"references/web/bark.png", "references/web/moss.png"})},
                                  {"name", "tree bark"}});
    REQUIRE(again.at("code") == "none");
    CHECK(again.at("result").at("relativePath") == "references/boards/tree bark-2.png");

    // Only references, and 2 to 16 of them.
    CHECK(board(json{{"images", json::array({"references/web/bark.png"})}}).at("code") == "INVALID_ARGUMENTS");
    CHECK(board(json{{"images", json::array({"references/web/bark.png", "art/out/x.png"})}}).at("code") != "none");
    CHECK(board(json{{"images", json::array({"references/web/bark.png", "../escape.png"})}}).at("code") != "none");
    CHECK(filesIn(project / "references" / "boards").size() == 4);
}
