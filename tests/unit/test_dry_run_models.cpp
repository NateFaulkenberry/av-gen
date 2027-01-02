// ADR-3358: a dry run of a scene edit builds the scene on a private engine that shares the open project's loaded models.

#include "ai/tool_api.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path writeModel(const fs::path& to, const std::vector<std::string>& materials) {
    std::vector<testsupport::GlbMesh> meshes(materials.size());
    for (std::size_t i = 0; i < materials.size(); ++i) {
        const float x = static_cast<float>(i) * 2.0f;
        meshes[i].node = "Part" + std::to_string(i);
        meshes[i].material = materials[i];
        testsupport::appendBox(meshes[i], {x, 0.0f, 0.0f}, {x + 1.0f, 1.0f, 1.0f});
    }
    const fs::path made = testsupport::writeMeshesGlb("dryrun_" + std::to_string(getpid()), meshes);
    fs::copy_file(made, to, fs::copy_options::overwrite_existing);
    fs::remove(made);
    return to;
}

struct Folder {
    fs::path root;
    explicit Folder(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_dryrun_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

json sceneWith(const std::string& asset) {
    return json{{"format", "avgen-scene"}, {"version", 1}, {"name", "s"},
                {"nodes", json::array({{{"name", "column"}, {"kind", "gltf"}, {"asset", asset}}})}};
}

struct Session {
    api::LocalHost host;
    std::unique_ptr<api::Session> s;
    explicit Session(app::Engine& engine) : host(engine) {
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.policy = api::HostPolicy::Authoring;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    json patch(const json& ops, bool dryRun) {
        const auto r = s->call("document.patch", json{{"document", "scene"}, {"patch", ops}, {"dryRun", dryRun}, {"detail", true}}, {});
        INFO((r.error ? r.error->message : std::string{}));
        REQUIRE(r.success);
        return r.result;
    }
};

std::vector<std::string> ofColumn(const json& paths) {
    std::vector<std::string> out;
    for (const json& p : paths) {
        if (p.get<std::string>().find("column") != std::string::npos) {
            out.push_back(p.get<std::string>());
        }
    }
    return out;
}

std::vector<std::string> pathsOf(app::Engine& engine) {
    std::vector<std::string> out;
    for (const params::IParameter* p : engine.params().ordered()) {
        out.push_back(p->path());
    }
    return out;
}

const json kRename = json::array({{{"op", "add"}, {"path", "/name"}, {"value", "renamed"}}});

} // namespace

TEST_CASE("A dry run answers the same with the project's loaded models as with none", "[dry-run-models][documents]") {
    const fs::path examples = fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures";
    for (const char* name : {"pin-field/rd-pins.json", "labs/contact/contact-moss.json", "landscape/glowmere-valley-2-song.json"}) {
        DYNAMIC_SECTION(name) {
            const fs::path file = examples / name;
            app::Engine engine(app::EngineMode::Offline);
            engine.setLiveControl(false);
            if (!fs::exists(file) || !engine.loadProject(file) || engine.composition() == nullptr) {
                SKIP("this example does not load in this checkout");
            }
            Session session(engine);
            const std::size_t nodes = engine.composition()->toJson().at("nodes").size();
            REQUIRE(nodes > 0);
            const json ops =
                json::array({kRename.at(0), {{"op", "remove"}, {"path", "/nodes/" + std::to_string(nodes - 1)}}});
            const std::size_t held = engine.assets().sceneCount();
            const json shared = session.patch(ops, true);
            CHECK(engine.assets().sceneCount() == held); // it takes, and leaves nothing behind
            engine.assets().clear();
            const json alone = session.patch(ops, true);
            CHECK(shared == alone);
            CHECK(engine.assets().sceneCount() == 0);
        }
    }
}

TEST_CASE("A dry run finds a model as the edit does when its file is gone", "[dry-run-models][documents]") {
    const Folder folder("gone");
    const fs::path model = writeModel(folder.root / "column.glb", {"Stone", "Moss"});
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    engine.assets().setBaseDirectory(folder.root);
    REQUIRE(engine.setCompositionJson(sceneWith("column.glb")).has_value());
    fs::remove(model);
    Session session(engine);
    const json dry = session.patch(kRename, true);
    INFO(dry.dump(1));
    CHECK(ofColumn(dry.at("parametersRemoved")).empty());
    CHECK(dry.at("findings").dump().find("column.glb") != std::string::npos); // the missing file is still said
    const json real = session.patch(kRename, false);
    CHECK(ofColumn(dry.at("parametersRemoved")) == ofColumn(real.at("parametersRemoved")));
    CHECK(ofColumn(dry.at("parametersAdded")) == ofColumn(real.at("parametersAdded")));
}

TEST_CASE("A model reloaded or let go while a private engine reads it stays whole for that engine", "[dry-run-models][assets]") {
    const Folder folder("reload");
    writeModel(folder.root / "column.glb", {"Stone", "Moss"});
    const json scene = sceneWith("column.glb");
    app::Engine open(app::EngineMode::Offline);
    open.setLiveControl(false);
    open.assets().setBaseDirectory(folder.root);
    REQUIRE(open.setCompositionJson(scene).has_value());
    const std::vector<std::string> expected = pathsOf(open);

    // What a dry run does: the private engine takes the models here, and reads them on another thread.
    constexpr int kReads = 12;
    std::vector<std::unique_ptr<app::Engine>> readers;
    for (int i = 0; i < kReads; ++i) {
        readers.push_back(std::make_unique<app::Engine>(app::EngineMode::Offline));
        readers.back()->setLiveControl(false);
        readers.back()->assets().setBaseDirectory(folder.root);
        REQUIRE(readers.back()->assets().adopt(open.assets()) == 1);
    }
    const std::weak_ptr<const assets::SceneAsset> first = *open.assets().loadScene("column.glb");
    writeModel(folder.root / "column.glb", {"Glass"}); // another model, that a reload picks up

    std::atomic<int> same{0};
    std::atomic<bool> done{false};
    std::thread reader([&] {
        for (auto& engine : readers) {
            if (engine->setCompositionJson(scene) && pathsOf(*engine) == expected) {
                ++same;
            }
        }
        done = true;
    });
    int reloads = 0;
    do {
        if (open.assets().reload("column.glb")) {
            ++reloads;
        }
        if (reloads % 5 == 0) {
            open.assets().clear(); // the project is closed
            (void)open.assets().loadScene("column.glb");
        }
    } while (!done);
    reader.join();
    CHECK(reloads > 0);
    CHECK(same == kReads);
    const auto now = open.assets().loadScene("column.glb");
    REQUIRE(now.has_value());
    CHECK((*now)->summary.materials == 1);
    CHECK_FALSE(first.expired());
    readers.clear();
    open.newComposition();
    CHECK(first.expired()); // nothing holds the old one any longer
}
