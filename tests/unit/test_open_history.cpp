// ADR-2271: a failed open keeps the undo history; a successful one clears it after the load.

#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/open_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

struct Scratch {
    fs::path root = fs::temp_directory_path() / "avgen_open_history_test";
    Scratch() {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Scratch() { fs::remove_all(root); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

fs::path helix() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

} // namespace

TEST_CASE("A failed open keeps the undo history; a successful one clears it", "[app][edits][open]") {
    Scratch scratch;
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helix()).has_value());
    engine.markProjectSaved();
    app::EditSystem edits;
    edits.attach(&engine);

    // One real edit, recorded, so there is something to lose.
    const std::string path = "scene/volumeDensity";
    REQUIRE(engine.params().find(path) != nullptr);
    const float origin = engine.params().find(path)->baseComponent(0);
    ui::EditCommand command("Thicken the fog");
    engine.params().find(path)->setBaseComponent(0, origin + 1.0f);
    command.params.push_back(ui::ParamChange{path, {origin}, {origin + 1.0f}});
    edits.history().push(std::move(command));
    REQUIRE(edits.canExecute(app::EditAction::Undo));
    REQUIRE(engine.revisions().dirty());

    int dropped = 0;
    const auto open = [&](const fs::path& file) {
        return app::openThenClearHistory(
            engine, edits, [&] { return engine.loadFile(file); }, [&] { ++dropped; });
    };

    SECTION("a corrupt project file") {
        const fs::path corrupt = scratch.root / "corrupt.json";
        {
            std::ofstream out(corrupt);
            out << "{ \"format\": \"avgen-project\", not json";
        }
        const auto generation = engine.projectGeneration();
        REQUIRE_FALSE(open(corrupt).has_value());
        REQUIRE(engine.projectGeneration() == generation); // the engine changed nothing...
        CHECK(dropped == 0);
        CHECK(edits.canExecute(app::EditAction::Undo)); // ...and the history is still there
        CHECK(engine.revisions().dirty());
        // ...and it still works: the undo puts the value back, and the project is clean again.
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK(engine.params().find(path)->baseComponent(0) == origin);
        CHECK_FALSE(engine.revisions().dirty());
    }

    SECTION("a file that is not there") {
        REQUIRE_FALSE(open(scratch.root / "nowhere.json").has_value());
        CHECK(dropped == 0);
        CHECK(edits.canExecute(app::EditAction::Undo));
    }

    SECTION("a successful open") {
        // A project file (a scene file on its own is added to the session, which is a change to it).
        const fs::path project = scratch.root / "saved" / "saved.json";
        fs::create_directories(project.parent_path());
        const auto saved = engine.saveProject(project);
        INFO((saved ? std::string() : saved.error().message));
        REQUIRE(saved.has_value());
        REQUIRE(open(project).has_value());
        CHECK(dropped == 1);
        CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
        CHECK_FALSE(edits.canExecute(app::EditAction::Redo));
        // Cleared after the load, so the history's base is the document that arrived: it is clean.
        CHECK_FALSE(engine.revisions().dirty());
    }
}

TEST_CASE("An open that fails after replacing the document still clears the history", "[app][edits][open]") {
    // ADR-2164's fallback: the load got far enough to replace the project, then failed, and left an empty one. The
    // history describes a world that is gone, so it goes, exactly as on a success.
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helix()).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    ui::EditCommand command("Move");
    command.params.push_back(ui::ParamChange{"scene/volumeDensity", {0.0f}, {1.0f}});
    edits.history().push(std::move(command));
    REQUIRE(edits.canExecute(app::EditAction::Undo));

    int dropped = 0;
    const auto r = app::openThenClearHistory(
        engine, edits,
        [&]() -> Result<void> {
            engine.newProject(); // what the fallback does
            return fail("the scene did not load");
        },
        [&] { ++dropped; });
    REQUIRE_FALSE(r.has_value());
    CHECK(dropped == 1);
    CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
}
