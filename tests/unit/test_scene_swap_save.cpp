// What a person sees is what is saved and rendered. Settings that stay on screen when the scene is replaced (post,
// temporal, camera, macro knobs, signal sources) are the project's from then on; a value the new scene names itself
// stays the scene's.

#include "app/engine.hpp"
#include "app/scene_states.hpp"
#include "scene/composition.hpp"
#include "core/time.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

struct Folder {
    fs::path root;
    explicit Folder(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_swap_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

fs::path writeScene(const fs::path& file, const json& post = {}) {
    json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "other"}, {"nodes", json::array()}};
    if (!post.is_null() && !post.empty()) {
        doc["post"] = post;
    }
    std::ofstream(file) << doc.dump();
    return file;
}

json readJson(const fs::path& file) {
    std::ifstream in(file);
    return json::parse(in);
}

void set(app::Engine& engine, const std::string& path, float value) {
    params::IParameter* p = engine.params().find(path);
    INFO(path);
    REQUIRE(p != nullptr);
    p->setBaseComponent(0, value);
}

// What the settings read now. A replacement keeps post, temporal and camera settings on screen; it puts macro knobs
// and signal sources back to their defaults, and then that is what has to be saved.
std::map<std::string, float> onScreen(app::Engine& engine, const std::map<std::string, float>& values) {
    std::map<std::string, float> out;
    for (const auto& [path, value] : values) {
        const params::IParameter* p = engine.params().find(path);
        INFO(path);
        REQUIRE(p != nullptr);
        out[path] = p->baseComponent(0);
        if (path.starts_with("post/") || path.starts_with("temporal/") || path.starts_with("camera/")) {
            CHECK(out[path] == Approx(value));
        }
    }
    return out;
}

// A frame, as Studio runs them: the settings on screen are what the last frame drew.
void frame(app::Engine& engine) {
    static FixedStepClock clock(30.0);
    engine.update(engine.tick(clock));
}

// One value of each group, none at its default.
std::map<std::string, float> setOneOfEach(app::Engine& engine) {
    app::WorldMacro macro;
    macro.name = "energy";
    macro.label = "Energy";
    engine.setWorldMacro(macro);
    const std::string lfo = engine.addSource("lfo", "wobble").name();
    const std::string noise = engine.addSource("noise", "drift").name();
    std::map<std::string, float> values{{"post/bloom/intensity", 0.83f},
                                        {"temporal/echo/enabled", 1.0f},
                                        {"camera/lens/focalLength", 61.0f},
                                        {"camera/exposure/compensation", 0.75f},
                                        {"camera/focus/speed", 2.5f}};
    int ofSources = 0;
    for (const params::IParameter* p : engine.params().ordered()) {
        const std::string& path = p->path();
        const bool knob = path.ends_with("/energy");
        const bool source = (path.find('/' + lfo + '/') != std::string::npos && path.ends_with("/rate")) ||
                            (path.find('/' + noise + '/') != std::string::npos && path.ends_with("/rate"));
        if (p->flags().serialized && (knob || source)) {
            values[path] = 0.9f;
            ofSources += source ? 1 : 0;
        }
    }
    INFO("sources found " << ofSources);
    REQUIRE(values.size() >= 6);
    for (const auto& [path, value] : values) {
        set(engine, path, value);
    }
    frame(engine);
    return values;
}

void holds(const fs::path& file, const std::map<std::string, float>& values, const char* what) {
    app::Engine read(app::EngineMode::Offline); // what a reopen and a render load with
    read.setLiveControl(false);
    REQUIRE(read.loadProject(file).has_value());
    for (const auto& [path, value] : values) {
        const params::IParameter* p = read.params().find(path);
        INFO(what << ": " << path);
        REQUIRE(p != nullptr);
        CHECK(p->baseComponent(0) == Approx(value));
    }
}

void checkKept(app::Engine& engine, const Folder& folder, const std::map<std::string, float>& values) {
    const fs::path copy = folder.root / "copy.json";
    REQUIRE(engine.writeProjectCopy(copy).has_value());
    holds(copy, values, "the render's copy");
    const fs::path project = folder.root / "project.json";
    REQUIRE(engine.saveProject(project).has_value());
    holds(project, values, "the saved project");

    // Saving what was just opened writes the same file.
    app::Engine again(app::EngineMode::Offline);
    again.setLiveControl(false);
    REQUIRE(again.loadProject(project).has_value());
    REQUIRE(again.saveProject(project).has_value());
    const json first = readJson(project);
    REQUIRE(again.loadProject(project).has_value());
    REQUIRE(again.saveProject(project).has_value());
    CHECK(json::diff(first, readJson(project)) == json::array());
}

} // namespace

TEST_CASE("settings that carry over a new composition are saved and rendered", "[scene-swap][save]") {
    Folder folder("new");
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    engine.newComposition();
    const auto values = setOneOfEach(engine);
    engine.newComposition();
    frame(engine);
    checkKept(engine, folder, onScreen(engine, values));
}

TEST_CASE("settings that carry over a scene load are saved and rendered", "[scene-swap][save]") {
    Folder folder("load");
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    engine.newComposition();
    const auto values = setOneOfEach(engine);
    REQUIRE(engine.loadComposition(writeScene(folder.root / "other.scene.json")).has_value());
    frame(engine);
    checkKept(engine, folder, onScreen(engine, values));
}

TEST_CASE("settings a scene document patch stops naming are saved and rendered", "[scene-swap][save]") {
    Folder folder("patch");
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    REQUIRE(engine.loadComposition(writeScene(folder.root / "other.scene.json", json{{"bloomThreshold", 1.7}}))
                .has_value());
    frame(engine);
    const json before = engine.composition()->toJson();
    json document = before;
    REQUIRE(document.erase("post") == 1);
    REQUIRE(engine.setCompositionJson(document).has_value());
    engine.noteSceneDocumentEdited(before); // as document.patch does
    frame(engine);
    REQUIRE(engine.params().find("post/bloom/threshold")->baseComponent(0) == Approx(1.7f));
    const fs::path copy = folder.root / "copy.json";
    REQUIRE(engine.writeProjectCopy(copy).has_value());
    holds(copy, {{"post/bloom/threshold", 1.7f}}, "the render's copy");
}

TEST_CASE("a value the new scene names stays the scene's own", "[scene-swap][save]") {
    Folder folder("named");
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    engine.newComposition();
    set(engine, "post/bloom/threshold", 3.0f);
    set(engine, "post/bloom/intensity", 0.83f);
    frame(engine);
    const fs::path scene = writeScene(folder.root / "other.scene.json", json{{"bloomThreshold", 1.7}});
    REQUIRE(engine.loadComposition(scene).has_value());
    const fs::path project = folder.root / "project.json";
    REQUIRE(engine.saveProject(project).has_value());
    const json parameters = readJson(project).at("parameters");
    INFO(parameters.dump());
    CHECK_FALSE(parameters.contains("post/bloom/threshold"));
    CHECK(parameters.contains("post/bloom/intensity"));
    // So an edit of the scene file still reaches the project.
    writeScene(scene, json{{"bloomThreshold", 2.5}});
    app::Engine read(app::EngineMode::Offline);
    REQUIRE(read.loadProject(project).has_value());
    CHECK(read.params().find("post/bloom/threshold")->baseComponent(0) == Approx(2.5f));
}

TEST_CASE("a project whose scene was never replaced saves no settings it did not set", "[scene-swap][save]") {
    Folder folder("never");
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    engine.newComposition();
    const fs::path project = folder.root / "project.json";
    REQUIRE(engine.saveProject(project).has_value());
    const json parameters = readJson(project).at("parameters");
    INFO(parameters.dump());
    CHECK(parameters.empty());
}
