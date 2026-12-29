// ADR-3385: a file only an undo step still names is found, and a step that cannot be read stops the clean-up.
#include "ui/undo_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>

using namespace avgen;

namespace {

bool names(const ui::UndoFiles& f, const std::string& file) {
    return std::any_of(f.texts.begin(), f.texts.end(), [&](const std::string& t) { return t.find(file) != std::string::npos; });
}
std::unique_ptr<scene::CompositionNode> node(scene::NodeKind kind) {
    auto n = std::make_unique<scene::CompositionNode>();
    n->name = "thing";
    n->kind = kind;
    n->asset = "assets/models/gone.glb";
    return n;
}

} // namespace

TEST_CASE("the files undo steps name are found on both sides of an edit", "[cleanup][undo]") {
    ui::EditHistory history;
    CHECK(ui::undoFiles(history).whole);
    CHECK(ui::undoFiles(history).texts.empty());

    ui::EditCommand removed("Delete rock");
    removed.removed.emplace_back("thing", node(scene::NodeKind::Gltf));
    scene::CompositionNode::MaterialTextures t;
    t.normal = "art/materials/moss/moss_normal.png";
    removed.removed.back().held->materialTextures.push_back(t);
    history.push(std::move(removed));

    ui::EditCommand tool("Delete lamp");
    tool.removed.emplace_back("lamp");
    tool.removed.back().document = {{"name", "lamp"}, {"asset", "assets/models/lamp.glb"}};
    history.push(std::move(tool));

    ui::EditCommand song("Move a clip");
    song.timeline = std::make_unique<ui::TimelineChange>();
    song.timeline->clipsBefore.push_back({.file = "audio/first.wav"});
    history.push(std::move(song));

    ui::EditCommand maps("Textures");
    maps.materialTextures = std::make_unique<ui::MaterialTexturesChange>();
    maps.materialTextures->before = {{"rock", {{"baseColor", {{"asset", "art/materials/old.png"}}}}}};
    history.push(std::move(maps));

    ui::EditCommand scene("Sky");
    scene.scene = std::make_unique<ui::SceneChange>();
    scene.scene->before["environment"] = {{"map", "assets/environments/dusk.hdr"}};
    history.push(std::move(scene));

    const ui::UndoFiles f = ui::undoFiles(history);
    CHECK(f.whole);
    for (const char* file : {"assets/models/gone.glb", "art/materials/moss/moss_normal.png", "assets/models/lamp.glb", "audio/first.wav",
                             "art/materials/old.png", "assets/environments/dusk.hdr"}) {
        INFO(file);
        CHECK(names(f, file));
    }
}

TEST_CASE("a deleted object whose files cannot be told stops the clean-up", "[cleanup][undo]") {
    ui::EditHistory history;
    ui::EditCommand c("Delete terrain");
    c.removed.emplace_back("ground", node(scene::NodeKind::Terrain));
    history.push(std::move(c));
    CHECK_FALSE(ui::undoFiles(history).whole);
    history.clear();
    CHECK(ui::undoFiles(history).whole);
}
