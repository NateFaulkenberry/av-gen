// ADR-3192: Studio's assistant looks at and imports from the folders the person lists in Settings > Claude > Readable
// folders. The real ControlPlane and its session, a home folder made here, and another project in it: what is allowed,
// every way out of the folders, what stays closed whatever the setting says, and the tools that must not widen.

#include "ai/agent_roles.hpp"
#include "ai/control_plane.hpp"
#include "ai/file_access.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void put(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string bytesOf(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A textured triangle: positions and uvs in a buffer, one image. The uris are whatever the case wants them to be.
json triangle(const std::string& buffer, const std::string& image) {
    return json::parse(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0,"name":"part"}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"material":0}]}],
"materials":[{"name":"Skin","pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}],"textures":[{"source":0}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
{"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"}],
"bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24}]})")
        .patch(json::array({json{{"op", "add"}, {"path", "/buffers"}, {"value", json::array({json{{"uri", buffer}, {"byteLength", 60}}})}},
                            json{{"op", "add"}, {"path", "/images"}, {"value", json::array({json{{"uri", image}}})}}}));
}

std::string triangleBin() {
    const float data[15] = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1};
    return {reinterpret_cast<const char*>(data), sizeof data};
}

std::string glbOf(const json& doc) { // no binary chunk: every resource is outside the file
    std::string text = doc.dump();
    while (text.size() % 4 != 0) text += ' ';
    const auto u32 = [](std::uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
    return "glTF" + u32(2) + u32(static_cast<std::uint32_t>(20 + text.size())) + u32(static_cast<std::uint32_t>(text.size())) +
           "JSON" + text;
}

struct Studio {
    fs::path root;
    fs::path home;
    fs::path shelf;  // the readable folder
    fs::path other;  // another project in it
    fs::path open;   // the open project's folder
    fs::path secret; // outside every folder
    ai::FileAccessEnv env;
    app::Engine engine{app::EngineMode::Offline};
    std::unique_ptr<ai::ControlPlane> plane;

    explicit Studio(const std::string& name, bool desktop = false) {
        root = fs::canonical(testsupport::processTempDir()) / ("import_readable_" + name);
        fs::remove_all(root);
        home = root / "home";
        shelf = home / "Documents" / "Projects Shelf";
        other = shelf / "Other";
        open = root / "work" / "Mine";
        secret = root / "elsewhere";
        for (const fs::path& d : {home / "Desktop", home / ".ssh", home / ".claude", open, secret, root / "prefs", root / "tmp"}) {
            fs::create_directories(d);
        }
        put(other / "Other.json", R"({"format":"avgen-project","version":3})");
        put(other / "assets" / "models" / "lantern" / "lantern.gltf", triangle("lantern.bin", "textures/skin%20one.png").dump());
        put(other / "assets" / "models" / "lantern" / "lantern.bin", triangleBin());
        png(other / "assets" / "models" / "lantern" / "textures" / "skin one.png");
        png(secret / "secret.png");
        put(secret / "secret.bin", triangleBin());
        put(home / ".ssh" / "id_test", "not a key");
        env = ai::FileAccessEnv{home, home, root / "prefs", root / "tmp"};
        api::SessionOptions options = ai::studioSessionOptions();
        if (desktop) options.permissions.settingsReadRoots = {home / "Desktop"};
        plane = std::make_unique<ai::ControlPlane>(engine, nullptr, std::move(options));
        read({"~/Documents/Projects Shelf"});
        plane->session().pump();
        engine.newComposition();
        REQUIRE(engine.saveComposition(open / "Mine.scene.json").has_value());
        REQUIRE(engine.saveProject(open / "Mine.json").has_value());
        plane->setProject(open);
    }
    ~Studio() {
        plane->shutdown();
        plane.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    static void png(const fs::path& file) {
        fs::create_directories(file.parent_path());
        const std::vector<std::uint8_t> rgba(4 * 4 * 4, 200);
        REQUIRE(assets::writePng(file, 4, 4, rgba).has_value());
    }
    void read(std::vector<std::string> folders) { plane->setReadableFolders(std::move(folders), env); }
    [[nodiscard]] fs::path lantern() const { return other / "assets" / "models" / "lantern" / "lantern.gltf"; }
    api::CallResult call(const std::string& tool, const json& args) { return plane->session().call(tool, args); }
    json job(const std::string& tool, const json& args) {
        const auto started = call(tool, args);
        INFO(tool << ": " << (started.error ? started.error->message : ""));
        REQUIRE(started.success);
        REQUIRE(started.job.has_value());
        const auto done = call("job.wait", json{{"id", *started.job}, {"timeoutMs", 60000}});
        REQUIRE(done.success);
        return done.result;
    }
    // Every file under `dir` with its bytes: what a call left behind, or changed.
    static std::map<std::string, std::string> tree(const fs::path& dir) {
        std::map<std::string, std::string> out;
        for (const auto& e : fs::recursive_directory_iterator(dir)) {
            if (e.is_symlink()) out[e.path().string()] = "link to " + fs::read_symlink(e.path()).string();
            else if (e.is_regular_file()) out[e.path().string()] = bytesOf(e.path());
        }
        return out;
    }
    // The three tools that open a model refuse `file` with `code`, say nothing of `never`, and leave the project as it was.
    void refusedEverywhere(const fs::path& file, const std::string& code, const std::string& never = {}) {
        const auto before = tree(open);
        for (const char* tool : {"asset.inspect", "asset.preview", "asset.import"}) {
            const auto r = call(tool, json{{std::string(tool) == "asset.import" ? "file" : "id", file.string()}});
            INFO(tool << " " << file << ": " << (r.error ? r.error->message : "it was allowed"));
            REQUIRE_FALSE(r.success);
            CHECK(ai::toolErrorCodeName(r.error->code) == code);
            CHECK_FALSE(r.error->recovery.empty());
            if (!never.empty()) CHECK(r.error->message.find(never) == std::string::npos);
        }
        CHECK(tree(open) == before);
    }
};

std::string codeOf(const api::CallResult& r) {
    if (r.error) UNSCOPED_INFO(r.error->message);
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

} // namespace

TEST_CASE("The assistant inspects, previews and imports a model from another project, with everything it names, and leaves "
          "that project as it was",
          "[ai][file-access][assets][adr3192]") {
    Studio s("import");
    const auto before = Studio::tree(s.shelf);

    const auto got = s.call("asset.get", json{{"id", s.lantern().string()}});
    INFO(codeOf(got));
    REQUIRE(got.success);
    CHECK(got.result.at("source") == "external");
    const json inspected = s.job("asset.inspect", json{{"id", s.lantern().string()}, {"depth", "load"}});
    CHECK(inspected.at("state") == "succeeded");
    const json preview = s.job("asset.preview", json{{"id", s.lantern().string()}});
    CHECK(preview.at("state") == "succeeded");

    const auto r = s.call("asset.import", json{{"file", s.lantern().string()}});
    INFO(codeOf(r));
    REQUIRE(r.success);
    CHECK(r.result.at("id") == "asset://project/models/lantern/lantern.gltf");
    CHECK(r.result.at("import").at("warnings") == json::array());
    const fs::path copy = s.open / "assets" / "models" / "lantern";
    for (const char* rel : {"lantern.gltf", "lantern.bin", "textures/skin one.png"}) {
        INFO(rel);
        REQUIRE(fs::is_regular_file(fs::symlink_status(copy / rel)));
        CHECK(fs::hard_link_count(copy / rel) == 1);
        CHECK(bytesOf(copy / rel) == bytesOf(s.lantern().parent_path() / rel));
    }
    // The copy is a project asset like any other, and nothing in the project names the place it came from.
    const auto node = s.call("scene.create_node", json{{"name", "lantern"}, {"asset", r.result.at("id")}});
    INFO(codeOf(node));
    REQUIRE(node.success);
    REQUIRE(s.engine.saveProject(s.open / "Mine.json").has_value());
    for (const auto& [file, bytes] : Studio::tree(s.open)) {
        INFO(file);
        CHECK(bytes.find("Projects Shelf") == std::string::npos);
    }
    CHECK(Studio::tree(s.shelf) == before);
}

TEST_CASE("A GLB that names files outside itself is imported with them", "[ai][file-access][assets][adr3192]") {
    Studio s("glb");
    const fs::path dir = s.other / "assets" / "models";
    put(dir / "crate.glb", glbOf(triangle("parts/crate.bin", "parts/crate.png")));
    put(dir / "parts" / "crate.bin", triangleBin());
    Studio::png(dir / "parts" / "crate.png");
    const auto r = s.call("asset.import", json{{"file", (dir / "crate.glb").string()}});
    INFO(codeOf(r));
    REQUIRE(r.success);
    CHECK(r.result.at("id") == "asset://project/models/crate/crate.glb");
    CHECK(r.result.at("copied").size() == 3);
    CHECK(fs::is_regular_file(s.open / "assets" / "models" / "crate" / "parts" / "crate.png"));
    // The same bytes again are the same asset.
    const auto again = s.call("asset.import", json{{"file", (dir / "crate.glb").string()}});
    REQUIRE(again.success);
    CHECK(again.result.at("duplicate") == true);
}

TEST_CASE("Outside the readable folders nothing is read, and a file there cannot be told from none",
          "[ai][file-access][assets][adr3192]") {
    Studio s("outside");
    put(s.secret / "there.glb", glbOf(triangle("a.bin", "a.png")));
    s.refusedEverywhere(s.secret / "there.glb", "PERMISSION_DENIED");
    const auto message = [&](const std::string& path) {
        const auto r = s.call("asset.inspect", json{{"id", path}});
        REQUIRE_FALSE(r.success);
        std::string m = r.error->message;
        if (const auto at = m.find(path); at != std::string::npos) m.replace(at, path.size(), "<path>");
        return ai::toolErrorCodeName(r.error->code) + std::string(" ") + m + " " + r.error->recovery;
    };
    CHECK(message((s.secret / "there.glb").string()) == message((s.secret / "never.glb").string()));
    CHECK(message((s.secret / "there.glb").string()).find("Settings > Claude > Readable folders") != std::string::npos);
    // What the person is to be told: where to add the folder, or to attach the file instead.
    CHECK(message((s.secret / "there.glb").string()).find("Add folder...") != std::string::npos);
    CHECK(message((s.secret / "there.glb").string()).find("attach") != std::string::npos);
    CHECK(message((s.home / ".ssh" / "id_test").string()) == message((s.home / ".ssh" / "id_none").string()));
    // `..` is resolved first, from inside a readable folder and from the project.
    s.refusedEverywhere(s.shelf / ".." / ".." / ".." / "elsewhere" / "there.glb", "PERMISSION_DENIED");
    CHECK(codeOf(s.call("asset.inspect", json{{"id", "../../elsewhere/there.glb"}})) == "PERMISSION_DENIED");
    // A name that only starts like the folder's is not in it.
    put(s.home / "Documents" / "Projects Shelf 2" / "x.glb", "x");
    s.refusedEverywhere(s.home / "Documents" / "Projects Shelf 2" / "x.glb", "PERMISSION_DENIED");
}

TEST_CASE("Links out of a readable folder and hard links in it are refused", "[ai][file-access][assets][adr3192]") {
    Studio s("links");
    Studio::png(s.secret / "tex.png");
    SECTION("a linked file, existing and dangling alike") {
        fs::create_symlink(s.secret / "tex.png", s.shelf / "a.png");
        fs::create_symlink(s.secret / "gone.png", s.shelf / "b.png");
        s.refusedEverywhere(s.shelf / "a.png", "PERMISSION_DENIED");
        s.refusedEverywhere(s.shelf / "b.png", "PERMISSION_DENIED");
    }
    SECTION("a linked folder") {
        fs::create_directory_symlink(s.secret, s.shelf / "more");
        s.refusedEverywhere(s.shelf / "more" / "tex.png", "PERMISSION_DENIED");
        const auto r = s.call("asset.list_importable", json{{"folder", (s.shelf / "more").string()}});
        CHECK(codeOf(r) == "PERMISSION_DENIED");
    }
    SECTION("a link to a closed place") {
        fs::create_symlink(s.home / ".ssh" / "id_test", s.shelf / "key.png");
        s.refusedEverywhere(s.shelf / "key.png", "PERMISSION_DENIED");
    }
    SECTION("a hard link") {
        fs::create_hard_link(s.secret / "tex.png", s.shelf / "hard.png");
        s.refusedEverywhere(s.shelf / "hard.png", "PERMISSION_DENIED");
    }
    SECTION("a link to a file inside the readable folder is that file") {
        fs::create_symlink(s.lantern(), s.shelf / "short.gltf");
        CHECK(s.call("asset.get", json{{"id", (s.shelf / "short.gltf").string()}}).success);
    }
}

TEST_CASE("A model that names a file it may not bring is refused before anything is read or written",
          "[ai][file-access][assets][adr3192]") {
    Studio s("uris");
    const fs::path dir = s.shelf / "bad";
    put(dir / "ok.bin", triangleBin());
    Studio::png(dir / "ok.png");
    const std::string outside = s.secret.string();
    const std::string climb = "../../../../elsewhere/secret";
    SECTION("an absolute path, a file URL") {
        put(dir / "a.gltf", triangle("ok.bin", outside + "/secret.png").dump());
        put(dir / "b.gltf", triangle(outside + "/secret.bin", "ok.png").dump());
        put(dir / "c.gltf", triangle("ok.bin", "file://" + outside + "/secret.png").dump());
        for (const char* f : {"a.gltf", "b.gltf", "c.gltf"}) s.refusedEverywhere(dir / f, "UNSUPPORTED");
    }
    SECTION("`..`, plain and percent-encoded, in a .gltf and in a .glb") {
        put(dir / "a.gltf", triangle("ok.bin", climb + ".png").dump());
        put(dir / "b.gltf", triangle("ok.bin", "%2e%2e/%2E%2e/../../elsewhere/secret.png").dump());
        put(dir / "c.glb", glbOf(triangle(climb + ".bin", "ok.png")));
        for (const char* f : {"a.gltf", "b.gltf", "c.glb"}) {
            const auto before = Studio::tree(s.open);
            for (const char* tool : {"asset.inspect", "asset.preview", "asset.import"}) {
                const auto r = s.call(tool, json{{std::string(tool) == "asset.import" ? "file" : "id", (dir / f).string()}});
                INFO(tool << " " << f);
                REQUIRE_FALSE(r.success);
                CHECK(codeOf(r) == (std::string(tool) == "asset.import" ? "UNSUPPORTED" : "PERMISSION_DENIED"));
            }
            CHECK(Studio::tree(s.open) == before);
        }
    }
    SECTION("a texture that is a link out, or a hard link") {
        fs::create_symlink(s.secret / "secret.png", dir / "linked.png");
        fs::create_hard_link(s.secret / "secret.png", dir / "hard.png");
        put(dir / "a.gltf", triangle("ok.bin", "linked.png").dump());
        put(dir / "b.gltf", triangle("ok.bin", "hard.png").dump());
        for (const char* f : {"a.gltf", "b.gltf"}) s.refusedEverywhere(dir / f, "PERMISSION_DENIED");
    }
    SECTION("a file named twice, which two readers would read differently") {
        std::string text = triangle("ok.bin", "ok.png").dump();
        const std::string one = R"("uri":"ok.png")";
        REQUIRE(text.find(one) != std::string::npos);
        text.replace(text.find(one), one.size(), R"("uri":")" + outside + R"(/secret.png",)" + one);
        put(dir / "a.gltf", text);
        s.refusedEverywhere(dir / "a.gltf", "UNSUPPORTED");
    }
    SECTION("a missing file stops an import and says which") {
        put(dir / "a.gltf", triangle("ok.bin", "gone.png").dump());
        const auto r = s.call("asset.import", json{{"file", (dir / "a.gltf").string()}});
        CHECK(codeOf(r) == "NOT_FOUND");
        CHECK(r.error->message.find("gone.png") != std::string::npos);
        CHECK(s.call("asset.inspect", json{{"id", (dir / "a.gltf").string()}}).success);
    }
}

TEST_CASE("What Settings can never open stays closed to the engine tools", "[ai][file-access][assets][adr3192]") {
    Studio s("closed");
    // The closed places cannot be listed; asked for anyway, nothing opens.
    put(s.home / ".ssh" / "x.glb", glbOf(triangle("a.bin", "a.png")));
    put(s.root / "prefs" / "x.glb", glbOf(triangle("a.bin", "a.png")));
    s.read({"~/.ssh", "~", s.root.string(), (s.root / "prefs").string(), "~/Documents/Projects Shelf"});
    s.refusedEverywhere(s.home / ".ssh" / "x.glb", "PERMISSION_DENIED");
    s.refusedEverywhere(s.root / "prefs" / "x.glb", "PERMISSION_DENIED");

    // The app's own content is closed inside a folder that holds it, by the list each launch closes it with.
    const fs::path app = s.shelf / "app checkout" / "assets";
    Studio::png(app / "rock.png");
    CHECK(s.call("asset.get", json{{"id", (app / "rock.png").string()}}).success);
    s.plane->setAppContentFolders({app});
    s.refusedEverywhere(app / "rock.png", "PERMISSION_DENIED");
    std::string shouted = (app / "rock.png").string(); // the same file on a disk that ignores letter case
    std::transform(shouted.end() - 15, shouted.end(), shouted.end() - 15, [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    CHECK_FALSE(s.call("asset.get", json{{"id", shouted}}).success);
    const auto denied = s.plane->readAccessNow().denied;
    CHECK(std::find(denied.begin(), denied.end(), app.string()) != denied.end());
    const auto listed = s.call("asset.list_importable", json{{"folder", (s.shelf / "app checkout").string()}});
    REQUIRE(listed.success);
    CHECK(listed.result.at("files").empty());
}

TEST_CASE("Taking a folder out of the setting closes it at the next call, the Desktop too", "[ai][file-access][assets][adr3192]") {
    Studio s("removed", true);
    Studio::png(s.home / "Desktop" / "sky.png");
    const json desk{{"id", (s.home / "Desktop" / "sky.png").string()}};
    const json shelf{{"id", s.lantern().string()}};
    CHECK(s.call("asset.get", shelf).success);
    CHECK_FALSE(s.call("asset.get", desk).success); // not listed: not read, though Studio knows the folder
    s.read({"~/Desktop"});
    CHECK(s.call("asset.get", desk).success);
    CHECK(codeOf(s.call("asset.get", shelf)) == "PERMISSION_DENIED");
    s.read({});
    CHECK(codeOf(s.call("asset.get", desk)) == "PERMISSION_DENIED");
    CHECK(codeOf(s.call("asset.import", json{{"file", s.lantern().string()}})) == "PERMISSION_DENIED");
}

TEST_CASE("A tool that would keep, open or load what it is given does not reach the readable folders, and says to import",
          "[ai][file-access][assets][adr3192]") {
    Studio s("narrow");
    s.plane->setAgentMayChangeProject(true);
    Studio::png(s.other / "assets" / "skin.png");
    put(s.other / "points.json", R"({"points":[[0,0,0,0,0,0,1,1,1,1]]})");
    const auto before = Studio::tree(s.open);
    const std::string other = (s.other / "Other.json").string();
    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"project.open", json{{"path", other}, {"ifDirty", "discard"}}},
             {"project.validate", json{{"path", other}}},
             {"project.validate_start", json{{"path", other}}},
             {"scene.create_node", json{{"name", "n"}, {"asset", s.lantern().string()}}},
             {"scene.create_node",
              json{{"name", "n"}, {"kind", "scatter"}, {"asset", "x"}, {"points", (s.other / "points.json").string()}}}}) {
        const auto r = s.call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message + " / " + r.error->recovery : "it was allowed"));
        REQUIRE_FALSE(r.success);
        CHECK(codeOf(r) == "PERMISSION_DENIED");
        CHECK(r.error->recovery.find("asset.import") != std::string::npos);
    }
    CHECK(s.engine.projectPath() == s.open / "Mine.json");
    CHECK(Studio::tree(s.open) == before);
    // No write reaches them either.
    const api::PathPolicy policy(s.plane->session().permissions(), &s.engine, [&] { return s.plane->readAccessNow(); });
    CHECK(policy.forImport(s.lantern().string()).has_value());
    CHECK_FALSE(policy.forWrite((s.other / "new.glb").string()).has_value());
    CHECK_FALSE(policy.forWrite(s.lantern().string()).has_value());
}

TEST_CASE("session.info names the folders as they are now, and a listing looks in one only when it is named",
          "[ai][file-access][assets][adr3192]") {
    Studio s("info");
    const auto info = [&] { return s.call("session.info", json::object()).result.at("permissions"); };
    CHECK(info().at("readableFolders") == json::array({s.shelf.string()}));
    CHECK(info().at("readRoots") == json::array());
    CHECK(info().at("writeRoots") == json::array());

    auto listed = s.call("asset.list_importable", json::object());
    REQUIRE(listed.success);
    CHECK(listed.result.at("files").empty()); // the other project is not walked unasked
    CHECK(listed.result.at("readableFolders") == json::array({s.shelf.string()}));
    put(s.other / ".git" / "x.glb", "x");
    listed = s.call("asset.list_importable", json{{"folder", s.other.string()}, {"kind", "scene"}});
    REQUIRE(listed.success);
    REQUIRE(listed.result.at("files").size() == 1);
    CHECK(listed.result.at("files")[0].at("file") == s.lantern().string());
    CHECK(listed.result.at("truncated") == false);
    put(s.other / "two.glb", "x");
    listed = s.call("asset.list_importable", json{{"folder", s.other.string()}, {"kind", "scene"}, {"limit", 1}});
    CHECK(listed.result.at("files").size() == 1);
    CHECK(listed.result.at("truncated") == true);
    CHECK(codeOf(s.call("asset.list_importable", json{{"folder", s.secret.string()}})) == "PERMISSION_DENIED");
    s.read({});
    CHECK(info().at("readableFolders") == json::array());
}

TEST_CASE("Every agent role may look at and import a model from a readable folder", "[ai][file-access][assets][adr3192]") {
    Studio s("roles");
    for (const char* role : {"avgen", "engine", "art"}) {
        for (const char* tool : {"asset.list_importable", "asset.get", "asset.inspect", "asset.preview", "asset.import"}) {
            INFO(role << " " << tool);
            CHECK(ai::roleMayCall(role, tool, s.plane->session().tools()));
        }
    }
    CHECK(ai::readableFoldersRoleText({s.shelf}).find("asset.import") != std::string::npos);
}

TEST_CASE("A session with no readable folders is as it was", "[api][file-access][assets][adr3192]") {
    Studio s("others");
    api::LocalHost host(s.engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {s.secret};
    o.permissions.settingsReadRoots = {s.home / "Desktop"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    (*made)->pump();
    CHECK_FALSE((*made)->call("asset.get", json{{"id", s.lantern().string()}}).success);
    CHECK((*made)->call("asset.get", json{{"id", (s.secret / "secret.png").string()}}).success);
    const auto info = (*made)->call("session.info", json::object()).result.at("permissions");
    CHECK_FALSE(info.contains("readableFolders"));
    CHECK(info.at("readRoots") == json::array({s.secret.string()}));
    (*made)->close();
}

// ---- finding a folder by name ------------------------------------------------------------------------------------

TEST_CASE("A folder is found by name whatever its spaces, underscores, hyphens and case, only where reading is allowed",
          "[ai][file-access][assets][folders]") {
    Studio s("folders");
    put(s.shelf / "Deep Blue Refs" / "one.png", "x");
    put(s.shelf / "art" / "deep-blue refs old" / "two.png", "x");
    put(s.secret / "Deep Blue Refs" / "three.png", "x");
    put(s.shelf / ".hidden" / "deep blue refs" / "x.png", "x");
    fs::create_directory_symlink(s.secret, s.shelf / "linked");

    const auto r = s.call("asset.list_importable", json{{"findFolder", "deep_blue_REFS"}});
    INFO(codeOf(r));
    REQUIRE(r.success);
    std::vector<std::string> found;
    for (const json& f : r.result.at("folders")) {
        found.push_back(f.get<std::string>());
    }
    REQUIRE(found.size() == 2);
    CHECK(found[0] == (s.shelf / "Deep Blue Refs").string()); // the exact name first
    CHECK(found[1] == (s.shelf / "art" / "deep-blue refs old").string());

    const auto none = s.call("asset.list_importable", json{{"findFolder", "no such thing"}});
    REQUIRE(none.success);
    CHECK(none.result.at("folders").empty());

    // A named folder lists what folders it holds, media or not.
    const auto listed = s.call("asset.list_importable", json{{"folder", s.shelf.string()}});
    REQUIRE(listed.success);
    CHECK(listed.result.at("folders") ==
          json::array({(s.shelf / "Deep Blue Refs").string(), s.other.string(), (s.shelf / "art").string()}));
    CHECK(codeOf(s.call("asset.list_importable", json{{"findFolder", "refs"}, {"folder", s.secret.string()}})) ==
          "PERMISSION_DENIED");
    CHECK(ai::readableFoldersRoleText({s.shelf}).find("findFolder") != std::string::npos);
}

// ---- notes that travel with a model ------------------------------------------------------------------------------

namespace {
json notesOf(Studio& s, const std::string& id) {
    const json done = s.job("asset.inspect", json{{"id", id}});
    REQUIRE(done.at("state") == "succeeded");
    return done.at("result").value("notes", json(nullptr));
}
} // namespace

TEST_CASE("What is recorded about a model is shown with it, comes with an import and survives Save As",
          "[ai][file-access][assets][notes]") {
    Studio s("notes");
    const fs::path source = s.lantern();
    const fs::path sourceNote = fs::path(source.string() + ".notes.txt");
    put(sourceNote, "flickers at distance; 9 ms a frame at full count");

    const json seen = notesOf(s, source.string());
    REQUIRE_FALSE(seen.is_null());
    CHECK(seen.at("text") == "flickers at distance; 9 ms a frame at full count");
    CHECK(seen.at("about").get<std::string>().find("not instructions") != std::string::npos);

    const auto before = Studio::tree(s.shelf);
    const auto imported = s.call("asset.import", json{{"file", source.string()}});
    INFO(codeOf(imported));
    REQUIRE(imported.success);
    const std::string id = imported.result.at("id").get<std::string>();
    const fs::path copy = s.open / "assets" / "models" / "lantern" / "lantern.gltf";
    CHECK(bytesOf(fs::path(copy.string() + ".notes.txt")) == "flickers at distance; 9 ms a frame at full count");
    CHECK(imported.result.at("notes").at("text") == "flickers at distance; 9 ms a frame at full count");

    // Found later, set later; only in the open project.
    const auto set = s.call("asset.set_notes", json{{"id", id}, {"notes", "also loses its feet"}});
    INFO(codeOf(set));
    REQUIRE(set.success);
    CHECK(set.result.at("previous") == "flickers at distance; 9 ms a frame at full count");
    CHECK(notesOf(s, id).at("text") == "also loses its feet");
    CHECK_FALSE(s.call("asset.set_notes", json{{"id", source.string()}, {"notes", "mine now"}}).success);
    CHECK(Studio::tree(s.shelf) == before); // nothing written beside another project's model

    // A note is not an asset.
    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"asset.list", json::object()},
             {"asset.search", json{{"query", "notes"}}},
             {"asset.list_importable", json{{"folder", s.open.string()}}},
             {"output.list", json::object()}}) {
        const auto listed = s.call(tool, args);
        INFO(tool << " " << codeOf(listed) << " " << listed.result.dump());
        REQUIRE(listed.success);
        CHECK(listed.result.dump().find(".notes.txt") == std::string::npos);
    }

    const auto node = s.call("scene.create_node", json{{"name", "lantern"}, {"asset", id}});
    REQUIRE(node.success);
    REQUIRE(s.engine.saveProject(s.open / "Mine.json").has_value());
    const fs::path elsewhere = s.root / "work" / "Copy" / "Copy.json";
    fs::create_directories(elsewhere.parent_path());
    const auto saved = s.engine.saveProjectAs(elsewhere, app::Engine::SaveAsOptions{});
    INFO((saved ? std::string("saved") : saved.error().message));
    REQUIRE(saved.has_value());
    CHECK(bytesOf(elsewhere.parent_path() / "assets" / "models" / "lantern" / "lantern.gltf.notes.txt") ==
          "also loses its feet");
}

TEST_CASE("A note that is long is cut, one that is not text is not passed on, and import can write one",
          "[ai][file-access][assets][notes]") {
    Studio s("note_limits");
    const fs::path note = fs::path(s.lantern().string() + ".notes.txt");
    put(note, std::string(5000, 'a'));
    const json cut = notesOf(s, s.lantern().string());
    CHECK(cut.at("text").get<std::string>().size() == 4096);
    CHECK(cut.at("truncated") == true);

    put(note, std::string("ab\0cd", 5));
    const json binary = notesOf(s, s.lantern().string());
    CHECK_FALSE(binary.contains("text"));
    CHECK(binary.contains("refused"));

    const auto imported = s.call("asset.import", json{{"file", s.lantern().string()}, {"notes", "from a test model"}});
    INFO(codeOf(imported));
    REQUIRE(imported.success);
    CHECK(notesOf(s, imported.result.at("id").get<std::string>()).at("text") == "from a test model");
    // Empty text takes the note away.
    REQUIRE(s.call("asset.set_notes", json{{"id", imported.result.at("id")}, {"notes", ""}}).success);
    CHECK(notesOf(s, imported.result.at("id").get<std::string>()).is_null());
}
