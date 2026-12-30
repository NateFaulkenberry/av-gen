// A picture file as a layer over the finished picture (ADR-3410): made by the person or by an agent, saved, reopened, taken
// along by Save As and a bundle, missing, undone.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "comp/layer_stack.hpp"
#include "comp/picture_layer.hpp"
#include "support/picture_files.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;
using testsupport::oneColour;

namespace {

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path project;

    explicit Rig(const std::string& name) : root(fs::weakly_canonical(testsupport::processTempDir()) / ("picture_" + name)) {
        fs::remove_all(root);
        fs::create_directories(root / "mine");
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root / "work"};
        fs::create_directories(root / "work");
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        project = ok("project.create", json{{"path", "show"}, {"scene", "empty"}}).at("file").get<std::string>();
        REQUIRE(assets::writePng(root / "mine" / "logo.png", 8, 2, oneColour(8, 2, 200, 100, 50, 128)).has_value());
        fs::create_directories(folder() / "assets" / "textures");
        fs::copy_file(root / "mine" / "logo.png", folder() / "assets" / "textures" / "badge.png");
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path folder() const { return project.parent_path(); }
    json ok(const char* tool, const json& args) {
        const auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    }
    api::CallResult refused(const char* tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        return r;
    }
    comp::PictureLayer& picture(std::size_t i = 0) { return dynamic_cast<comp::PictureLayer&>(*engine.layers().at(i)); }
};

json saved(const fs::path& project) {
    std::ifstream in(project);
    return json::parse(in);
}

} // namespace

TEST_CASE("a picture keeps the shape of its file in a wide and in a tall picture", "[composition][picture][adr3410]") {
    const fs::path file = testsupport::processTempDir() / "shape.png";
    REQUIRE(assets::writePng(file, 40, 10, oneColour(40, 10, 255, 255, 255)).has_value());
    comp::PictureLayer layer;
    layer.setFile(file);
    layer.load();
    CHECK(layer.problem().empty());
    layer.size = 0.1f;
    for (const comp::Frame frame : {comp::Frame{1920, 1080}, comp::Frame{1080, 1920}, comp::Frame{3840, 2160}}) {
        const auto box = layer.onPicture(frame);
        const float w = (box.right - box.left) * static_cast<float>(frame.width);
        const float h = (box.bottom - box.top) * static_cast<float>(frame.height);
        CHECK(h == Approx(0.1f * static_cast<float>(frame.height)).epsilon(0.001));
        CHECK(w / h == Approx(4.0f).epsilon(0.001));
    }
}

TEST_CASE("the colour under a clear pixel never reaches an edge, at any size", "[composition][picture][adr3410]") {
    // White where it shows, and a loud green nobody sees where it does not; an odd size, so that halving is uneven.
    const fs::path file = testsupport::processTempDir() / "fringe.png";
    testsupport::Bytes rgba;
    for (int y = 0; y < 13; ++y) {
        for (int x = 0; x < 21; ++x) {
            const bool shows = x < 9;
            rgba.insert(rgba.end(), {static_cast<std::uint8_t>(shows ? 255 : 0), 255, static_cast<std::uint8_t>(shows ? 255 : 0), static_cast<std::uint8_t>(shows ? 255 : 0)});
        }
    }
    REQUIRE(assets::writePng(file, 21, 13, rgba).has_value());
    const auto picture = comp::loadPicture(file);
    REQUIRE(picture.has_value());
    REQUIRE((*picture)->levels.size() == 5);
    for (std::size_t i = 0; i < 5; ++i) {
        const auto& level = (*picture)->levels[i];
        REQUIRE(level.size() == std::size_t{(*picture)->levelWidth(i)} * (*picture)->levelHeight(i) * 4);
        double alpha = 0.0;
        for (std::size_t p = 0; p < level.size(); p += 4) {
            CHECK(level[p] == level[p + 1]);
            CHECK(level[p] == level[p + 3]);
            alpha += level[p + 3];
        }
        CHECK(alpha / static_cast<double>(level.size() / 4) == Approx(255.0 * 9.0 / 21.0).margin(1.0)); // it neither grows nor shrinks
    }
    const auto same = comp::loadPicture(file);
    REQUIRE(same.has_value());
    CHECK(same->get() == picture->get()); // one copy for every layer of it
}

TEST_CASE("a picture in another colour space or with 16 bits is drawn, and the answer says what was not kept", "[api][picture][adr3410]") {
    Rig rig("colour");
    const fs::path textures = rig.folder() / "assets" / "textures";
    testsupport::writePngWithProfile(textures / "wide.png", 4, 4, oneColour(4, 4, 255, 0, 0), "Display P3");
    testsupport::writePngWithProfile(textures / "plain.png", 4, 4, oneColour(4, 4, 255, 0, 0), "sRGB IEC61966-2.1");
    testsupport::writePng16(textures / "deep.png", 4, 4, {0xFFFF, 0x8000, 0x0000, 0xFFFF});
    const json wide = rig.ok("overlay.picture", {{"name", "wide"}, {"file", "assets/textures/wide.png"}});
    REQUIRE(wide.at("warnings").size() >= 1u);
    CHECK(wide.at("warnings").at(0).get<std::string>().find("Display P3") != std::string::npos);
    CHECK(wide.at("layer").at("notes").size() == 1u);
    CHECK_FALSE(rig.ok("overlay.picture", {{"name", "plain"}, {"file", "assets/textures/plain.png"}}).at("layer").contains("notes"));
    const json deep = rig.ok("overlay.picture", {{"name", "deep"}, {"file", "assets/textures/deep.png"}});
    CHECK(deep.at("warnings").at(0).get<std::string>().find("16 bits") != std::string::npos);
    const auto drawn = rig.picture(2).picture();
    REQUIRE(drawn != nullptr);
    CHECK(drawn->levels[0][0] == 255);
    CHECK(drawn->levels[0][1] == 128);
    CHECK(drawn->levels[0][2] == 0);
}

TEST_CASE("overlay.picture makes a logo of a project's file, then changes only the fields it is given", "[overlay-tool][api][picture][adr3410]") {
    Rig rig("tool");
    const json made = rig.ok("overlay.picture", {{"name", "logo"}, {"file", "asset://project/textures/badge.png"}, {"size", 0.2}, {"position", {0.5, 0.8}}});
    CHECK(made.at("created") == true);
    CHECK(made.at("layer").at("pixels") == json::array({8, 2}));
    const std::string base = "layers/" + std::to_string(made.at("id").get<int>()) + "/";
    REQUIRE(rig.engine.params().find(base + "size") != nullptr);
    rig.ok("parameter.set", {{"path", base + "opacity"}, {"value", 0.4}});
    const json changed = rig.ok("overlay.picture", {{"name", "logo"}, {"rotation", 10.0}});
    CHECK(changed.at("created") == false);
    CHECK(changed.at("layer").at("opacity").get<float>() == Approx(0.4f));
    CHECK(changed.at("layer").at("size").get<float>() == Approx(0.2f));
    CHECK(rig.picture().picture() != nullptr);

    // Only the project's own files, however it is asked for one of another place.
    for (const std::string& file : {(rig.root / "mine" / "logo.png").string(), std::string("../../mine/logo.png")}) {
        CHECK(rig.refused("overlay.picture", {{"name", "other"}, {"file", file}}).error->code == ai::ToolErrorCode::PermissionDenied);
    }
    fs::create_symlink(rig.root / "mine" / "logo.png", rig.folder() / "assets" / "textures" / "link.png");
    CHECK(rig.refused("overlay.picture", {{"name", "other"}, {"file", "assets/textures/link.png"}}).error->code == ai::ToolErrorCode::PermissionDenied);
    CHECK(rig.refused("overlay.picture", {{"name", "other"}, {"file", "assets/textures/none.png"}}).error->code == ai::ToolErrorCode::NotFound);
    CHECK(rig.refused("overlay.picture", {{"name", "other"}}).error->code == ai::ToolErrorCode::InvalidArguments);
    std::ofstream(rig.folder() / "assets" / "textures" / "not.png") << "words";
    CHECK(rig.refused("overlay.picture", {{"name", "other"}, {"file", "assets/textures/not.png"}}).error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("overlay.text", {{"name", "logo"}, {"text", "X"}}).error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.engine.layers().size() == 1);
    CHECK(rig.ok("overlay.list", json::object()).at("layers").at(0).at("kind") == "picture");
    rig.ok("overlay.remove", {{"name", "logo"}});
    CHECK(rig.engine.layers().empty());
}

TEST_CASE("a picture the person adds is copied into the project, saved by a relative name and there again when it opens", "[composition][picture][adr3410]") {
    Rig rig("save");
    const auto made = rig.engine.addPictureLayer(rig.root / "mine" / "logo.png");
    REQUIRE(made.has_value());
    CHECK((*made)->file() == rig.folder() / "assets" / "textures" / "logo.png");
    CHECK((*made)->name == "logo");
    REQUIRE(rig.engine.addPictureLayer(rig.root / "mine" / "logo.png").has_value());
    CHECK(rig.picture(1).file() == rig.picture(0).file()); // not a second copy
    CHECK(rig.picture(1).picture() == rig.picture(0).picture());
    CHECK_FALSE(rig.engine.addPictureLayer(rig.root / "mine" / "none.png").has_value());
    CHECK(rig.engine.layers().size() == 2);
    rig.engine.params().find(rig.picture().parameterPath("size"))->setBaseComponent(0, 0.44f);
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    const json file = saved(rig.project).at("composition").at("layers").at(0).at("file");
    CHECK(file.at("path") == "assets/textures/logo.png");

    app::Engine again(app::EngineMode::Offline);
    REQUIRE(again.loadProject(rig.project).has_value());
    REQUIRE(again.layers().size() == 2);
    auto& back = dynamic_cast<comp::PictureLayer&>(*again.layers().at(0));
    CHECK(back.problem().empty());
    CHECK(back.picture() != nullptr);
    CHECK(again.params().find(back.parameterPath("size"))->baseComponent(0) == Approx(0.44f));
    CHECK(again.fileReferences().at(0).kind == "picture");
}

TEST_CASE("Save As and a bundle take a picture along, one from outside the project too", "[composition][picture][adr3410]") {
    Rig rig("along");
    rig.ok("overlay.picture", {{"name", "badge"}, {"file", "assets/textures/badge.png"}});
    auto outside = std::make_unique<comp::PictureLayer>(); // as a project from before the copy would have it
    outside->setFile(rig.root / "mine" / "logo.png");
    outside->load();
    rig.engine.layers().add(std::move(outside));
    rig.engine.refreshLayerParameters();
    REQUIRE(rig.engine.exportBundle(rig.root / "bundle").has_value());
    const auto report = rig.engine.saveProjectAs(rig.root / "new" / "new.json", app::Engine::SaveAsOptions{});
    INFO((report ? std::string() : report.error().message));
    REQUIRE(report.has_value());
    fs::remove_all(rig.folder());
    fs::remove_all(rig.root / "mine");
    fs::path bundled;
    for (const auto& e : fs::directory_iterator(rig.root / "bundle")) {
        if (e.path().extension() == ".json" && saved(e.path()).contains("composition")) {
            bundled = e.path();
        }
    }
    for (const fs::path& project : {rig.root / "new" / "new.json", bundled}) {
        INFO(project.string());
        app::Engine moved(app::EngineMode::Offline);
        REQUIRE(moved.loadProject(project).has_value());
        REQUIRE(moved.layers().size() == 2);
        for (const auto& layer : moved.layers().layers()) {
            const auto& picture = dynamic_cast<const comp::PictureLayer&>(*layer);
            INFO(picture.file().string());
            CHECK(picture.picture() != nullptr);
        }
    }
    CHECK(rig.picture().file().string().starts_with((rig.root / "new").string())); // and the open project uses its own
}

TEST_CASE("a picture whose file is gone is named, draws nothing, and is saved as it was", "[composition][picture][adr3410]") {
    Rig rig("gone");
    rig.ok("overlay.picture", {{"name", "badge"}, {"file", "assets/textures/badge.png"}, {"size", 0.37}});
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    const json before = saved(rig.project).at("composition");
    fs::rename(rig.folder() / "assets" / "textures" / "badge.png", rig.root / "mine" / "badge.png");
    rig.ok("project.open", {{"path", rig.project.string()}});
    REQUIRE(rig.engine.layers().size() == 1);
    CHECK(rig.picture().problem() == "the file is missing");
    CHECK(rig.engine.layers().build({1920, 1080}, 0.0).draws.empty());
    const auto missing = rig.engine.unresolvedReferences();
    REQUIRE(missing.size() == 1);
    CHECK(missing[0].kind == "picture");
    CHECK(missing[0].path == "assets/textures/badge.png");
    CHECK(rig.ok("overlay.list", json::object()).at("layers").at(0).at("problem") == "the file is missing");
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    CHECK(saved(rig.project).at("composition") == before);
    // Another file in its place: the rest of the layer stays.
    REQUIRE(rig.engine.setLayerPicture(rig.picture().id, rig.root / "mine" / "logo.png").has_value());
    CHECK(rig.picture().problem().empty());
    CHECK(rig.engine.unresolvedReferences().empty());
    CHECK(rig.engine.params().find(rig.picture().parameterPath("size"))->baseComponent(0) == Approx(0.37f));
}
