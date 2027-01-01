#pragma once

// The World Builder panel (ADR-066): a recipe, a button, and an honest job monitor.
//
// This is the smallest UI that makes the whole world pipeline reachable. It deliberately does not
// own any state the project does not: the recipe it edits is a `world::WorldRecipe` that can be
// saved and loaded as a file, and Generate goes through `app::WorldBuilder` and `installWorld` --
// the same two calls the `--generate` flag makes and the same two a future agent would make. There
// is one path, and this panel is a caller of it rather than a second implementation.
//
// The job monitor half is general: it lists every job in the system, not only world generation,
// because "what is the application doing" is one question and it deserves one answer.

#include "app/job_system.hpp"
#include "app/placement.hpp"
#include "app/world_builder.hpp"
#include "assets/asset_library.hpp"
#include "world/world_recipe.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace avgen::app {
class Engine;
}

namespace avgen::ui {

class EditHistory;

class WorldBuilderPanel {
public:
    // The recipe being edited. Public so the host can load one from disk into it.
    world::WorldRecipe recipe;

    void draw(app::Engine& engine, app::JobSystem& jobs, app::WorldBuilder& builder);
    // Installs anything that finished since the last frame. Called from the main thread every
    // frame, because installing is a scene mutation and a worker must never do it. Each is one step of `history`.
    void applyFinished(app::Engine& engine, app::WorldBuilder& builder, EditHistory& history);

    [[nodiscard]] const std::string& status() const { return status_; }
    // The loaded library, or nullptr before one is found. Cached rather than re-read: the panel
    // already resolves it once, and placement needs the same one the Generate button would use --
    // two independently loaded copies would be two libraries the moment somebody edited the
    // manifest between them.
    [[nodiscard]] const assets::AssetLibrary* library() const {
        return library_ ? &*library_ : nullptr;
    }
    // What the viewport is armed to place and how used to live here. It lives in `ui::WorldEditor`
    // now (ADR-092), with the ghost that shows where it will land and the history that takes it
    // back; the Edit panel is where it is chosen. Nothing here holds a second copy of it, because a
    // second copy is a second thing to keep in step.

    // What the last generation produced, kept so the world can be inspected and adjusted after the
    // fact. A world you can generate and not then look at is a world you have to regenerate to
    // change, which makes every adjustment destroy every previous one.
    std::optional<app::GeneratedWorld> lastWorld;
    // Set when the user asks the viewport to frame a hero. The application clears it once it has.
    std::optional<world::HeroPoint> focusRequest;

private:
    void drawRecipe();
    void drawWorldContents(app::Engine& engine);
    void drawJobs(app::JobSystem& jobs);
    [[nodiscard]] Result<assets::AssetLibrary> resolveLibrary() const;

    std::filesystem::path libraryPath_;
    std::string status_;
    bool failed_ = false; // `status_` is why it did not work
    std::optional<app::JobId> lastJob_;
    bool librarySearched_ = false;
    std::size_t libraryCount_ = 0;
    std::string libraryLabel_;
    std::optional<assets::AssetLibrary> library_;
};

} // namespace avgen::ui
