// ADR-3131: the Sampler lane against a stand-in Sampler (tests/tools/fake_sampler.cpp) run as the real one is: a
// normal launch under a profile that denies only outbound network, with Studio's fixed script and a job file.
//
//   - sampler.image_to_material end to end: the job as data, the shared names (ORM packed, the DirectX normal measured
//     and written OpenGL), handoff, the recipe, nothing left running;
//   - NEGATIVE, against the real sandbox: the job's process cannot connect to a listening localhost port;
//   - a Sampler that lingers after its job is killed; an error, a cancel mid-job: nothing half-written, nothing left;
//   - what it refuses before starting: an image outside references/ and art/, a code key, a bad method or name;
//   - on the art lane: offered while Sampler can run, its role text and skill;
//   - hidden `[.substance-sampler]`: the real Sampler turns a generated image into a material, offline.

#include "ai/agent_roles.hpp"
#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/sampler_lane.hpp"
#include "ai/studio_plugin.hpp"
#include "assets/image.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_sampler_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A generated "photo": warm noise-free bricks, 64 px.
void writePhoto(const fs::path& p) {
    std::vector<std::uint8_t> px(64 * 64 * 4);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const bool mortar = (y % 16) < 2 || ((x + (y / 16) * 8) % 32) < 2;
            const std::size_t i = (static_cast<std::size_t>(y) * 64 + x) * 4;
            px[i] = mortar ? 200 : 150;
            px[i + 1] = mortar ? 200 : 70;
            px[i + 2] = mortar ? 190 : 50;
            px[i + 3] = 255;
        }
    }
    fs::create_directories(p.parent_path());
    REQUIRE(assets::writePng(p, 64, 64, px));
}

#ifdef AVGEN_FAKE_SAMPLER
fs::path fakeSampler(const fs::path& root) {
    const fs::path app = root / "Fake Sampler.app";
    const fs::path bin = app / "Contents" / "MacOS";
    fs::create_directories(bin);
    fs::copy_file(AVGEN_FAKE_SAMPLER, bin / "Adobe Substance 3D Sampler", fs::copy_options::overwrite_existing);
    fs::permissions(bin / "Adobe Substance 3D Sampler", fs::perms::owner_all);
    writeFile(app / "Contents" / "Info.plist",
              "<?xml version=\"1.0\"?>\n<plist><dict>\n<key>CFBundleShortVersionString</key>\n<string>6.1.1</string>\n"
              "</dict></plist>\n");
    return app;
}

struct Listener {
    int fd = -1;
    int port = 0;
    Listener() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        REQUIRE(::listen(fd, 4) == 0);
        socklen_t len = sizeof a;
        REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0);
        port = ntohs(a.sin_port);
    }
    ~Listener() { ::close(fd); }
};

struct Rig {
    fs::path root;
    fs::path project;
    fs::path log;
    ai::SamplerConfig config;
    explicit Rig(const std::string& name, const std::string& mode = "ok") {
        root = freshDir(name);
        project = root / "proj";
        log = root / "fake-sampler.json";
        ::setenv("AVGEN_FAKE_SAMPLER_LOG", log.c_str(), 1);
        ::setenv("AVGEN_FAKE_SAMPLER_MODE", mode.c_str(), 1);
        ::unsetenv("AVGEN_FAKE_SAMPLER_PROBE");
        config.app = fakeSampler(root);
        config.tempParent = root;
        config.jobTimeout = std::chrono::seconds{10};
        config.exitGrace = std::chrono::seconds{1};
        writePhoto(project / "references" / "web" / "bricks.png");
    }
    ~Rig() {
        ::unsetenv("AVGEN_FAKE_SAMPLER_MODE");
        ::unsetenv("AVGEN_FAKE_SAMPLER_PROBE");
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    [[nodiscard]] json record() const {
        const json j = json::parse(readFile(log), nullptr, false);
        return j.is_object() ? j : json::object();
    }
    [[nodiscard]] bool nothingLeft() const {
        for (const json& p : record().value("pids", json::array())) {
            const pid_t pid = p.get<int>();
            for (int i = 0; i < 50 && ::killpg(pid, 0) == 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (::killpg(pid, 0) == 0) {
                return false;
            }
        }
        return true;
    }
};

std::vector<std::string> artFiles(const fs::path& project) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(project / "art", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            out.push_back(fs::relative(it->path(), project).generic_string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

const auto kNever = [] { return false; };
#endif

} // namespace

TEST_CASE("Sampler's profile denies outbound network and the person's files; its script is fixed and reads the job as data",
          "[ai][art][sampler][security]") {
    const fs::path dir = freshDir("profile");
    const auto wall = ai::personalWallProfile({.home = dir / "home", .job = dir / "job", .denyNetwork = true});
    REQUIRE(wall);
    const std::string& p = *wall;
    CHECK(p.find("(allow default)") != std::string::npos);
    CHECK(p.find("(deny network-outbound (remote ip))") != std::string::npos);
    CHECK(std::count(p.begin(), p.end(), '(') - std::count(p.begin(), p.end(), ')') == 0);
    const std::string s = ai::samplerScript();
    CHECK(s.find("os.environ['AVGEN_SAMPLER_JOB']") != std::string::npos);
    CHECK(s.find("exec(") == std::string::npos);
    CHECK(s.find("eval(") == std::string::npos);
    CHECK(ai::samplerMapForFile("bricks_BaseColor.png") == "baseColor");
    CHECK(ai::samplerMapForFile("bricks_AmbientOcclusion.png") == "ambientOcclusion");
    CHECK(ai::samplerMapForFile("bricks_Height.png") == "height");
    CHECK(ai::samplerMapForFile("bricks_Sheen.png").empty());
    const auto tools = ai::samplerToolDefinitions();
    REQUIRE(tools.size() == 1);
    const json& schema = tools[0].definition.inputSchema;
    CHECK(schema.at("additionalProperties") == false);
    for (const auto& [key, prop] : schema.at("properties").items()) {
        CHECK_FALSE(std::regex_search(key, std::regex("code|script|python|command", std::regex::icase)));
    }
    CHECK_FALSE(std::regex_search(tools[0].definition.description + schema.dump(), std::regex("ADR|/Users/|TODO", std::regex::icase)));
    CHECK(*tools[0].definition.annotations.liveShow == ai::LiveShow::Never);
}

#ifdef AVGEN_FAKE_SAMPLER

TEST_CASE("sampler.image_to_material end to end: the job as data, the shared names, the normal written OpenGL, the "
          "recipe, nothing left",
          "[ai][art][sampler]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("e2e");
    ai::SamplerLane lane;
    lane.configure(r.config);
    REQUIRE(lane.status().available);
    CHECK(lane.status().version == "6.1.1");
    const api::CallResult res = lane.call("sampler.image_to_material",
                                          json{{"image", "references/web/bricks.png"}, {"name", "bricks"}, {"size", 512}},
                                          r.project, kNever);
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    const json rec = r.record();
    INFO(rec.dump());
    const auto argv = rec.at("argv").get<std::vector<std::string>>();
    REQUIRE(argv.size() == 3);
    CHECK(argv[1] == "--run-script-silent");
    CHECK(fs::path(argv[2]).filename() == "job.py");
    CHECK(rec.at("job").at("method") == "ai"); // the default
    CHECK(rec.at("job").at("size") == 512);
    // Sampler opens Studio's own copy, with the same bytes (ADR-3457).
    CHECK(rec.at("job").at("image").get<std::string>().find(r.project.string()) == std::string::npos);
    CHECK(rec.at("imageBytes") == fs::file_size(r.project / "references/web/bricks.png"));

    for (const char* map : {"baseColor", "orm", "normal", "height"}) {
        INFO(map);
        CHECK(res.result.at("maps").at(map) == fmt::format("art/materials/bricks/bricks_{}.png", map));
    }
    // The stand-in writes a DirectX normal (green below 128 for a surface rising down the image): written OpenGL.
    CHECK(res.result.at("normal").get<std::string>().find("DirectX") != std::string::npos);
    auto normal = assets::loadImage(r.project / "art/materials/bricks/bricks_normal.png", false);
    REQUIRE(normal);
    CHECK(normal->data[1] == 255 - 90);
    // ORM: R occlusion 230, G roughness 200, B metallic 0.
    auto orm = assets::loadImage(r.project / "art/materials/bricks/bricks_orm.png", false);
    REQUIRE(orm);
    CHECK(orm->data[0] == 230);
    CHECK(orm->data[1] == 200);
    CHECK(orm->data[2] == 0);
    const json recipe = json::parse(readFile(r.project / "art/src/sampler/bricks.recipe.json"));
    CHECK(recipe.at("tool") == "sampler.image_to_material");
    CHECK(recipe.at("arguments") == json{{"image", "references/web/bricks.png"}, {"name", "bricks"}, {"method", "ai"}, {"size", 512}});
    CHECK(res.result.at("source") == "art/src/sampler/bricks.recipe.json");
    CHECK(artFiles(r.project) == std::vector<std::string>{"art/materials/bricks/bricks_baseColor.png",
                                                          "art/materials/bricks/bricks_height.png",
                                                          "art/materials/bricks/bricks_normal.png",
                                                          "art/materials/bricks/bricks_orm.png",
                                                          "art/materials/bricks/handoff.json",
                                                          "art/src/sampler/bricks.recipe.json"});
    CHECK(r.nothingLeft());
    lane.stop();
}

TEST_CASE("Negative: Sampler's job cannot connect to a listening localhost port (its network is denied)",
          "[ai][art][sampler][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("net");
    Listener listening;
    ::setenv("AVGEN_FAKE_SAMPLER_PROBE", std::to_string(listening.port).c_str(), 1);
    ai::SamplerLane lane;
    lane.configure(r.config);
    const api::CallResult res =
        lane.call("sampler.image_to_material", json{{"image", "references/web/bricks.png"}, {"name", "bricks"}, {"method", "b2m"}},
                  r.project, kNever);
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    const json rec = r.record();
    INFO(rec.dump());
    REQUIRE(rec.contains("network"));
    CHECK(rec.at("network").get<std::string>().rfind("refused", 0) == 0);
    CHECK(rec.at("job").at("method") == "b2m");
    lane.stop();
}

TEST_CASE("A Sampler that lingers after its job is killed; an error or a cancel leaves nothing half-written",
          "[ai][art][sampler]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    {
        Rig r("linger", "linger");
        ai::SamplerLane lane;
        lane.configure(r.config);
        const api::CallResult res =
            lane.call("sampler.image_to_material", json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, r.project, kNever);
        INFO(res.toWire().dump());
        CHECK(res.success);
        CHECK(r.nothingLeft());
    }
    {
        Rig r("error", "error");
        ai::SamplerLane lane;
        lane.configure(r.config);
        const api::CallResult res =
            lane.call("sampler.image_to_material", json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, r.project, kNever);
        REQUIRE_FALSE(res.success);
        CHECK(res.error->message.find("could not be read") != std::string::npos);
        CHECK(r.nothingLeft());
        CHECK(artFiles(r.project).empty());
    }
    {
        Rig r("cancel", "hang");
        ai::SamplerLane lane;
        lane.configure(r.config);
        std::atomic<bool> stop{false};
        std::thread cutter([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            stop.store(true);
        });
        const api::CallResult res = lane.call("sampler.image_to_material",
                                              json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, r.project,
                                              [&] { return stop.load(); });
        cutter.join();
        REQUIRE_FALSE(res.success);
        CHECK(res.error->code == ai::ToolErrorCode::Cancelled);
        CHECK(r.nothingLeft());
        CHECK(artFiles(r.project).empty());
    }
}

TEST_CASE("Sampler stopped by cancelRunning ends Cancelled, not as a failure of Sampler's", "[ai][art][sampler][adr3382]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("stopped", "hang");
    ai::SamplerLane lane;
    lane.configure(r.config);
    std::thread cutter([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        CHECK(lane.cancelRunning());
    });
    const api::CallResult res = lane.call("sampler.image_to_material",
                                          json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, r.project, kNever);
    cutter.join();
    INFO(res.toWire().dump());
    REQUIRE_FALSE(res.success);
    CHECK(res.error->code == ai::ToolErrorCode::Cancelled);
    CHECK(r.nothingLeft());
    CHECK(artFiles(r.project).empty());
}

TEST_CASE("A helper of Sampler's that left its process group ends with the job; the same program the person started does not",
          "[ai][art][sampler][adr3193]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("escape");
    const fs::path mine = r.root / "escaped.pid";
    const fs::path program = r.config.app / "Contents" / "MacOS" / "Adobe Substance 3D Sampler";
    ::setenv("AVGEN_FAKE_SAMPLER_DETACH", mine.c_str(), 1);
    // The person's own: the same program, outside the job, and one of another job's (its mark is another).
    const fs::path theirs = r.root / "theirs.pid";
    REQUIRE(std::system(fmt::format("AVGEN_RUN=avgen.run.other AVGEN_FAKE_SAMPLER_LOG= AVGEN_FAKE_SAMPLER_DETACH='{}' '{}' >/dev/null 2>&1",
                                    theirs.string(), program.string())
                            .c_str()) != -1);
    ai::SamplerLane lane;
    lane.configure(r.config);
    const api::CallResult res =
        lane.call("sampler.image_to_material", json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, r.project, kNever);
    ::unsetenv("AVGEN_FAKE_SAMPLER_DETACH");
    INFO(res.toWire().dump());
    CHECK(res.success);
    pid_t escaped = -1;
    pid_t person = -1;
    std::ifstream(mine) >> escaped;
    std::ifstream(theirs) >> person;
    REQUIRE(escaped > 0);
    REQUIRE(person > 0);
    for (int i = 0; i < 100 && ::kill(escaped, 0) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(::kill(escaped, 0) != 0);
    CHECK(::kill(person, 0) == 0);
    ::kill(escaped, SIGKILL);
    ::kill(person, SIGKILL);
    CHECK(r.nothingLeft());
}

TEST_CASE("sampler.image_to_material refuses before Sampler starts: an image outside references/ and art/, a code key, "
          "a bad method, name or size",
          "[ai][art][sampler][security]") {
    Rig r("refuse");
    writePhoto(r.root / "outside.png");
    writePhoto(r.project / "notes" / "photo.png");
    ai::SamplerLane lane;
    lane.configure(r.config);
    for (const json& args : {json{{"image", (r.root / "outside.png").string()}, {"name", "b"}},
                             json{{"image", "../outside.png"}, {"name", "b"}},
                             json{{"image", "notes/photo.png"}, {"name", "b"}},
                             json{{"image", "references/web/bricks.png"}, {"name", "b"}, {"code", "print(1)"}},
                             json{{"image", "references/web/bricks.png"}, {"name", "b"}, {"method", "cloud"}},
                             json{{"image", "references/web/bricks.png"}, {"name", "../b"}},
                             json{{"image", "references/web/bricks.png"}, {"name", "b"}, {"size", 300}}}) {
        INFO(args.dump());
        const api::CallResult res = lane.call("sampler.image_to_material", args, r.project, kNever);
        CHECK_FALSE(res.success);
        CHECK_FALSE(fs::exists(r.log));
    }
    lane.stop();
}

TEST_CASE("Sampler on the art lane: offered while it can run, in the role text with its skill; off with a reason",
          "[ai][art][sampler]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("artlane");
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.home = r.root / "home";
    c.tempParent = r.root;
    c.sampler = r.config;
    fs::create_directories(c.home);
    lane.configure(c);
    lane.setProject(r.project);
    const ai::ArtLaneStatus s = lane.status();
    REQUIRE(s.apps.available("sampler"));
    CHECK(lane.offers("sampler.image_to_material"));
    const auto artPrompt = [](const ai::ArtApps& apps) {
        for (const ai::AgentRole& role : ai::agentRoles(apps, {}, true)) {
            if (role.name == "art") {
                return role.prompt;
            }
        }
        return std::string{};
    };
    CHECK(artPrompt(s.apps).find("sampler_image_to_material") != std::string::npos);
    const auto skills = ai::studioSkillsFor("art", s.apps);
    CHECK(std::find(skills.begin(), skills.end(), std::string(ai::kStudioPluginName) + ":sampler-authoring") != skills.end());
    const api::CallResult res = lane.call("sampler.image_to_material",
                                          json{{"image", "references/web/bricks.png"}, {"name", "bricks"}}, kNever, "art");
    INFO(res.toWire().dump());
    CHECK(res.success);
    c.sampler.app.clear();
    lane.configure(c);
    CHECK_FALSE(lane.status().apps.available("sampler"));
    CHECK_FALSE(lane.offers("sampler.image_to_material"));
    CHECK(artPrompt(lane.status().apps).find("sampler_image_to_material") == std::string::npos);
    lane.stop();
}

#endif

#ifdef AVGEN_FAKE_SAMPLER

TEST_CASE("Sampler cannot open, change or add to the person's files, and its job still finishes", "[ai][art][sampler][security][adr3457]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("wall");
    const fs::path home = r.root / "home";
    r.config.home = home;
    const auto tried = [&](const fs::path& file) {
        writeFile(file, "private made-up text");
        ::setenv("AVGEN_FAKE_WALL_FILE", file.c_str(), 1);
        fs::remove(r.log);
        ai::SamplerLane lane;
        lane.configure(r.config);
        const api::CallResult res = lane.call("sampler.image_to_material",
                                              json{{"image", "references/web/bricks.png"}, {"name", "bricks"}, {"method", "b2m"}}, r.project, kNever);
        ::unsetenv("AVGEN_FAKE_WALL_FILE");
        INFO(res.toWire().dump());
        CHECK(res.success);
        lane.stop();
        return r.record().value("wall", json());
    };
    const json closed{{"read", false}, {"write", false}, {"beside", false}};
    const json open{{"read", true}, {"write", true}, {"beside", true}};
    for (const char* file : {"Desktop/x.txt", "Documents/Taxes/x.txt", "x.txt", "Library/Mail/x.txt", "Library/Application Support/Other/x.txt"}) {
        INFO(file);
        CHECK(tried(home / file) == closed);
        CHECK(readFile(home / file) == "private made-up text");
    }
    // What the application needs of the home stays open.
    for (const char* file : {"Library/Application Support/Adobe/x.txt", "Documents/Adobe/x.txt", "Library/Preferences/x.plist"}) {
        INFO(file);
        CHECK(tried(home / file) == open);
    }
}

#endif

TEST_CASE("Real Substance 3D Sampler: a generated photo becomes a material offline, AI-powered", "[.substance-sampler][ai][art][sampler]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_SAMPLER");
    if (named == nullptr) {
        SKIP("AVGEN_TEST_SUBSTANCE_SAMPLER is not set (the .app, or 1 for the default install)");
    }
    const fs::path app = ai::locateSampler(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    writePhoto(project / "references" / "web" / "bricks.png");
    ai::SamplerLane lane;
    ai::SamplerConfig c;
    c.app = app;
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);
    const api::CallResult res = lane.call("sampler.image_to_material",
                                          json{{"image", "references/web/bricks.png"}, {"name", "bricks"}, {"size", 512}}, project,
                                          [] { return false; });
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    for (const char* map : {"baseColor", "normal", "orm"}) {
        INFO(map);
        auto img = assets::loadImage(project / fmt::format("art/materials/bricks/bricks_{}.png", map), false);
        REQUIRE(img);
        CHECK(img->width == 512);
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    CHECK(std::system("pgrep -x 'Adobe Substance 3D Sampler' >/dev/null") != 0);
    lane.stop();
    fs::remove_all(root);
}
