// The world editor (ADR-092, world-authoring-spec §17-§28, §45): selection, groups, transforms,
// duplication, the brush's placement validity, the gizmo's drag arithmetic, undo/redo, and the
// round trip through a saved file.
//
// The point of this file is that none of it needs a window. Every decision the editor makes is in
// an ImGui-free translation unit for exactly that reason -- this repository cannot screenshot an
// ImGui frame, so an editor whose behaviour could only be checked by looking at it would be an
// editor nobody checked.

#include <set>
#include "api/session.hpp"
#include "app/engine.hpp"
#include "entity/nav_grid.hpp"
#include "entity/navigation.hpp"
#include "support/gltf_fixture.hpp"
#include "world/world_map.hpp"
#include "ui/brush.hpp"
#include "app/edit_system.hpp"
#include "ui/edit_history.hpp"
#include "ui/edit/gizmo_session.hpp"
#include "ui/gizmo.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/world_edit.hpp"
#include "ui/world_editor.hpp"
#include "ui/world_probe.hpp"

#include <glm/gtx/quaternion.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

// A scene with three glTF nodes on flat ground, and nothing else. The glb is the shared triangle
// fixture, which has real bounds so the selection boxes and the collision tests are measuring
// something rather than agreeing about zero.
struct Fixture {
    fs::path dir;
    fs::path glb;
    app::Engine engine{app::EngineMode::Offline};

    Fixture() {
        dir = fs::temp_directory_path() /
              ("avgen_world_editor_" + std::to_string(static_cast<long long>(::getpid())));
        fs::remove_all(dir);
        fs::create_directories(dir);
        const auto tmp = testsupport::writeTriangleGlb("world_editor");
        glb = dir / "tri.glb";
        fs::copy_file(tmp, glb, fs::copy_options::overwrite_existing);
        fs::remove(tmp);
        engine.newComposition();
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    std::string add(const std::string& name, glm::vec3 at) {
        scene::CompositionNode node;
        node.name = name;
        node.kind = scene::NodeKind::Gltf;
        node.asset = glb.generic_string();
        node.transform.position = at;
        auto added = engine.composition()->addNode(std::move(node));
        REQUIRE(added.has_value());
        engine.rebind();
        return (*added)->name;
    }

    [[nodiscard]] glm::vec3 positionOf(const std::string& name) const {
        const auto* p = const_cast<app::Engine&>(engine).params().find("nodes/" + name + "/position");
        REQUIRE(p != nullptr);
        return glm::vec3(p->baseComponent(0), p->baseComponent(1), p->baseComponent(2));
    }
};

// ADR-2423: a gizmo drag writes through the Session, so the editor under test gets the person's own: an operator session
// on a LocalHost (this thread is the host thread, as Studio's UI thread is), its client, the availability cache the
// press is gated by, and the one GizmoSession. `frame()` is the client's beginFrame, which sends the drag's values.
struct GizmoRig {
    api::LocalHost host;
    std::unique_ptr<ui::session::OperatorSession> op;
    std::unique_ptr<ui::session::SessionClient> client;
    ui::session::AvailabilityCache availability;
    std::unique_ptr<ui::edit::GizmoSession> gizmo;

    GizmoRig(Fixture& f, app::EditSystem& edits, ui::WorldEditor& editor) : host(f.engine) {
        edits.attach(&f.engine);
        auto made = ui::session::OperatorSession::create(host, f.engine, edits, ui::session::operatorSessionOptions({}));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        client = std::make_unique<ui::session::SessionClient>(op->session());
        availability = ui::session::AvailabilityCache(op->session());
        gizmo = std::make_unique<ui::edit::GizmoSession>(*client, availability);
        editor.attachGizmoSession(*gizmo);
    }
    void frame() {
        op->session().pump();
        client->beginFrame();
    }
};

scene::Camera lookingDown() {
    scene::Camera camera;
    camera.position = glm::vec3(0.0f, 40.0f, 40.0f);
    camera.target = glm::vec3(0.0f, 0.0f, 0.0f);
    camera.nearPlane = 0.1f;
    camera.farPlane = 1000.0f;
    camera.lens.useExplicitFov = true;
    camera.fovYRadians = 0.87f;
    return camera;
}

} // namespace

// ---- selection ------------------------------------------------------------------------------------

TEST_CASE("selection keeps its order and its active object") {
    ui::Selection selection;
    CHECK(selection.empty());
    selection.add("a");
    selection.add("b");
    selection.add("a"); // already there
    CHECK(selection.size() == 2);
    CHECK(selection.primary() == "b");
    selection.toggle("b");
    CHECK(selection.size() == 1);
    CHECK(selection.primary() == "a");
    selection.toggle("c");
    CHECK(selection.primary() == "c");
    selection.set("only");
    CHECK(selection.size() == 1);
}

TEST_CASE("a selection drops names the scene no longer has") {
    Fixture f;
    f.add("keep", glm::vec3(0.0f));
    ui::Selection selection;
    selection.add("keep");
    selection.add("gone");
    CHECK(selection.retainOnly(*f.engine.composition()));
    CHECK(selection.nodes() == std::vector<std::string>{"keep"});
}

// ---- groups ---------------------------------------------------------------------------------------

TEST_CASE("grouping moves nothing, and the group then moves everything") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-4.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(4.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    const glm::vec3 worldABefore = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 worldBBefore = composition->nodeWorldTransform(*composition->findNode(b)).position;

    std::string group;
    const std::vector<std::string> members{a, b};
    ui::EditCommand command = ui::groupNodes(f.engine, members, "rocks", &group);
    REQUIRE_FALSE(group.empty());
    REQUIRE(composition->findNode(group) != nullptr);
    CHECK(composition->findNode(group)->kind == scene::NodeKind::Group);

    // Nothing moved. This is the property that makes grouping usable at all.
    const glm::vec3 worldAAfter = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 worldBAfter = composition->nodeWorldTransform(*composition->findNode(b)).position;
    CHECK_THAT(worldAAfter.x, Catch::Matchers::WithinAbs(worldABefore.x, 1e-4));
    CHECK_THAT(worldAAfter.z, Catch::Matchers::WithinAbs(worldABefore.z, 1e-4));
    CHECK_THAT(worldBAfter.x, Catch::Matchers::WithinAbs(worldBBefore.x, 1e-4));

    // The group is the parent, and both are still their own editable nodes.
    CHECK(composition->findNode(a)->parent == group);
    CHECK(composition->findNode(b)->parent == group);

    // Moving the group moves both, as a unit.
    const std::vector<std::string> justTheGroup{group};
    ui::EditCommand moved = ui::moveNodes(f.engine, justTheGroup, glm::vec3(10.0f, 0.0f, 0.0f));
    CHECK_FALSE(moved.empty());
    CHECK_THAT(composition->nodeWorldTransform(*composition->findNode(a)).position.x,
               Catch::Matchers::WithinAbs(worldABefore.x + 10.0, 1e-3));
    CHECK_THAT(composition->nodeWorldTransform(*composition->findNode(b)).position.x,
               Catch::Matchers::WithinAbs(worldBBefore.x + 10.0, 1e-3));

    // Clicking a member selects the group, not the member.
    CHECK(ui::groupRootOf(*composition, a) == group);
    // ... and moving the pair does not move each of them twice.
    CHECK(ui::topmostOf(*composition, std::vector<std::string>{group, a, b}).size() == 1);
}

TEST_CASE("ungrouping leaves the members exactly where they were") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-4.0f, 1.0f, 2.0f));
    const std::string b = f.add("b", glm::vec3(4.0f, 0.0f, -2.0f));
    auto* composition = f.engine.composition();
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "g", &group));
    static_cast<void>(ui::moveNodes(f.engine, std::vector<std::string>{group}, glm::vec3(7.0f, 3.0f, -1.0f)));

    const glm::vec3 worldA = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 worldB = composition->nodeWorldTransform(*composition->findNode(b)).position;

    std::vector<std::string> freed;
    ui::EditCommand command = ui::ungroupNode(f.engine, group, &freed);
    CHECK(composition->findNode(group) == nullptr);
    CHECK(freed.size() == 2);
    CHECK(composition->findNode(a)->parent.empty());
    const glm::vec3 afterA = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 afterB = composition->nodeWorldTransform(*composition->findNode(b)).position;
    CHECK_THAT(afterA.x, Catch::Matchers::WithinAbs(worldA.x, 1e-3));
    CHECK_THAT(afterA.y, Catch::Matchers::WithinAbs(worldA.y, 1e-3));
    CHECK_THAT(afterA.z, Catch::Matchers::WithinAbs(worldA.z, 1e-3));
    CHECK_THAT(afterB.x, Catch::Matchers::WithinAbs(worldB.x, 1e-3));
}

TEST_CASE("deleting a group takes its contents with it, and undo brings them all back") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-4.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(4.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "g", &group));

    ui::EditHistory history;
    history.push(ui::deleteNodes(f.engine, std::vector<std::string>{group}));
    CHECK(composition->findNode(group) == nullptr);
    CHECK(composition->findNode(a) == nullptr);
    CHECK(composition->findNode(b) == nullptr);

    const ui::EditApply undone = history.undo(f.engine);
    CHECK(undone.ok());
    REQUIRE(composition->findNode(group) != nullptr);
    REQUIRE(composition->findNode(a) != nullptr);
    CHECK(composition->findNode(a)->parent == group);
    CHECK(composition->findNode(b)->parent == group);
}

// ---- undo / redo ----------------------------------------------------------------------------------

TEST_CASE("undo and redo cover placement, movement and deletion") {
    Fixture f;
    ui::EditHistory history;
    auto* composition = f.engine.composition();

    // Place.
    std::vector<scene::CompositionNode> nodes;
    for (int i = 0; i < 3; ++i) {
        scene::CompositionNode node;
        node.name = "fern";
        node.kind = scene::NodeKind::Gltf;
        node.asset = f.glb.generic_string();
        node.transform.position = glm::vec3(static_cast<float>(i) * 3.0f, 0.0f, 0.0f);
        nodes.push_back(std::move(node));
    }
    std::vector<std::string> created;
    history.push(ui::placeNodes(f.engine, std::move(nodes), "Place 3 x fern", &created));
    REQUIRE(created.size() == 3);
    CHECK(composition->nodeCount() == 3);
    CHECK(history.undoLabel() == "Place 3 x fern");

    // Move.
    history.push(ui::moveNodes(f.engine, created, glm::vec3(0.0f, 5.0f, 0.0f)));
    CHECK_THAT(f.positionOf(created[0]).y, Catch::Matchers::WithinAbs(5.0, 1e-4));

    // Delete one.
    history.push(ui::deleteNodes(f.engine, std::vector<std::string>{created[1]}));
    CHECK(composition->nodeCount() == 2);

    // Back up the whole way.
    CHECK(history.undo(f.engine).ok());
    CHECK(composition->nodeCount() == 3);
    CHECK(history.undo(f.engine).ok());
    CHECK_THAT(f.positionOf(created[0]).y, Catch::Matchers::WithinAbs(0.0, 1e-4));
    CHECK(history.undo(f.engine).ok());
    CHECK(composition->nodeCount() == 0);
    CHECK_FALSE(history.canUndo());

    // And forward again.
    CHECK(history.redo(f.engine).ok());
    CHECK(composition->nodeCount() == 3);
    CHECK(history.redo(f.engine).ok());
    CHECK_THAT(f.positionOf(created[0]).y, Catch::Matchers::WithinAbs(5.0, 1e-4));
    CHECK(history.redo(f.engine).ok());
    CHECK(composition->nodeCount() == 2);
    CHECK_FALSE(history.canRedo());
}

TEST_CASE("a new edit after an undo discards the redo stack") {
    Fixture f;
    ui::EditHistory history;
    const std::string a = f.add("a", glm::vec3(0.0f));
    history.push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(1.0f, 0.0f, 0.0f)));
    CHECK(history.undo(f.engine).ok());
    CHECK(history.canRedo());
    history.push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(0.0f, 0.0f, 2.0f)));
    CHECK_FALSE(history.canRedo());
}

TEST_CASE("a drag is one undo step, and a drag that ends where it began is none") {
    Fixture f;
    ui::EditHistory history;
    const std::string a = f.add("a", glm::vec3(0.0f));
    const std::vector<std::string> paths = ui::transformParamPaths(std::vector<std::string>{a});

    history.beginDrag(f.engine, "Move a", paths);
    for (int frame = 1; frame <= 30; ++frame) {
        ui::setNodePosition(f.engine, a, glm::vec3(static_cast<float>(frame) * 0.2f, 0.0f, 0.0f));
    }
    history.commitDrag(f.engine);
    CHECK(history.undoSize() == 1); // thirty frames of writing, one thing to undo
    CHECK(history.undo(f.engine).ok());
    CHECK_THAT(f.positionOf(a).x, Catch::Matchers::WithinAbs(0.0, 1e-4));

    // The undo above moved that command to the redo stack, so the undo stack is empty. A drag that
    // ends where it began must leave it empty: an editor that records a no-op is one you have to
    // press undo twice to get past.
    CHECK(history.undoSize() == 0);
    history.beginDrag(f.engine, "Move a", paths);
    ui::setNodePosition(f.engine, a, glm::vec3(3.0f, 0.0f, 0.0f));
    ui::setNodePosition(f.engine, a, glm::vec3(0.0f, 0.0f, 0.0f)); // back where it started
    history.commitDrag(f.engine);
    CHECK(history.undoSize() == 0);
}

TEST_CASE("escape during a drag puts the transform back") {
    Fixture f;
    ui::EditHistory history;
    const std::string a = f.add("a", glm::vec3(2.0f, 0.0f, 0.0f));
    history.beginDrag(f.engine, "Move a", ui::transformParamPaths(std::vector<std::string>{a}));
    ui::setNodePosition(f.engine, a, glm::vec3(99.0f, 0.0f, 0.0f));
    history.cancelDrag(f.engine);
    CHECK_THAT(f.positionOf(a).x, Catch::Matchers::WithinAbs(2.0, 1e-4));
    CHECK(history.undoSize() == 0);
}

// ---- duplication ------------------------------------------------------------------------------------

TEST_CASE("duplicating a group copies the hierarchy rather than adding to the original") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-1.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(1.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "g", &group));

    std::vector<std::string> created;
    ui::EditCommand command =
        ui::duplicateNodes(f.engine, std::vector<std::string>{group}, glm::vec3(20.0f, 0.0f, 0.0f), &created);
    REQUIRE(created.size() == 1);
    const std::string copy = created.front();
    CHECK(copy != group);
    // The original group still has exactly its two children, and the copy has two of its own.
    CHECK(ui::descendantsOf(*composition, group).size() == 2);
    CHECK(ui::descendantsOf(*composition, copy).size() == 2);
    // And the copy is where the offset put it.
    CHECK_THAT(composition->nodeWorldTransform(*composition->findNode(copy)).position.x -
                   composition->nodeWorldTransform(*composition->findNode(group)).position.x,
               Catch::Matchers::WithinAbs(20.0, 1e-3));
}

// ---- the ghost ---------------------------------------------------------------------------------------

TEST_CASE("the ghost says where a placement lands and why it may not") {
    Fixture f;
    auto* composition = f.engine.composition();

    // A world with a hill and a lake, so slope and water are real rather than asserted.
    scene::CompositionNode terrain;
    terrain.name = "ground";
    terrain.kind = scene::NodeKind::Terrain;
    terrain.worldMap = world::defaultWorld();
    terrain.worldMap.size = glm::vec2(200.0f, 200.0f);
    terrain.worldMap.prepare();
    REQUIRE(f.engine.composition()->addNode(std::move(terrain)).has_value());

    assets::AssetDescriptor descriptor;
    descriptor.id = "fern";
    descriptor.name = "Fern";
    descriptor.naturalSize = glm::vec3(1.0f, 2.0f, 1.0f);
    descriptor.preferredScale = 2.0f;
    ui::BrushAsset asset{&descriptor, f.glb.generic_string()};

    app::PlacementSettings settings;
    settings.mode = app::PlacementMode::Single;
    settings.seed = 7u;
    settings.yawJitter = 0.0f;
    settings.scaleJitter = 0.0f;

    // In the middle of the map, on whatever the ground is there.
    const ui::GroundSample middle = ui::sampleGroundAt(*composition, glm::vec2(0.0f, 0.0f));
    REQUIRE(middle.valid);
    CHECK(middle.hasTerrain);
    CHECK(middle.insideWorld);

    ui::BrushPreview ok = ui::planBrush(*composition, settings, asset, middle, 1u);
    REQUIRE(ok.instances.size() == 1);
    // The ghost's instance is on the ground, not on the plane the cursor happened to be over.
    CHECK_THAT(ok.instances[0].position.y, Catch::Matchers::WithinAbs(middle.position.y, 1e-3));
    CHECK(ok.instances[0].footprintRadius > 0.0f);
    CHECK(ok.instances[0].height > 0.0f);

    // Outside the world's extent: refused, and it says so.
    const ui::GroundSample outside = ui::sampleGroundAt(*composition, glm::vec2(5000.0f, 5000.0f));
    ui::BrushPreview far = ui::planBrush(*composition, settings, asset, outside, 1u);
    REQUIRE(far.instances.size() == 1);
    CHECK(far.instances[0].issue == ui::PlacementIssue::OutsideWorld);
    CHECK(far.reason == "outside the world");
    CHECK_FALSE(far.placeable());

    // A slope limit of zero refuses anything that is not perfectly flat, and the reason carries the
    // numbers -- a warning without them is one nobody can act on.
    app::PlacementSettings steep = settings;
    steep.maxSlopeDegrees = 0.0f;
    ui::BrushPreview blocked = ui::planBrush(*composition, steep, asset, middle, 1u);
    if (middle.slopeDegrees > 0.0f) {
        CHECK(blocked.instances[0].issue == ui::PlacementIssue::TooSteep);
        CHECK(blocked.reason.find("limit") != std::string::npos);
    }

    // Nothing armed is its own honest answer rather than an empty ghost.
    ui::BrushPreview none = ui::planBrush(*composition, settings, ui::BrushAsset{}, middle, 1u);
    CHECK(none.issue == ui::PlacementIssue::NoAsset);
    CHECK_FALSE(none.armed);
}

TEST_CASE("the ghost refuses to plant inside something that is already there") {
    Fixture f;
    auto* composition = f.engine.composition();
    const std::string rock = f.add("rock", glm::vec3(0.0f, 0.0f, 0.0f));
    const scene::WorldBounds bounds = composition->nodeBounds(rock);
    REQUIRE(bounds.valid);

    assets::AssetDescriptor descriptor;
    descriptor.id = "fern";
    descriptor.naturalSize = glm::vec3(1.0f, 1.0f, 1.0f);
    descriptor.preferredScale = 1.0f;
    ui::BrushAsset asset{&descriptor, f.glb.generic_string()};

    app::PlacementSettings settings;
    settings.mode = app::PlacementMode::Single;
    settings.avoidCollisions = true;
    settings.seed = 3u;

    ui::GroundSample on;
    on.valid = true;
    on.position = glm::vec3(bounds.centre().x, bounds.min.y, bounds.centre().z);
    ui::BrushPreview blocked = ui::planBrush(*composition, settings, asset, on, 1u);
    REQUIRE(blocked.instances.size() == 1);
    CHECK(blocked.instances[0].issue == ui::PlacementIssue::Collides);
    CHECK(blocked.instances[0].blockedBy == rock);
    CHECK(blocked.reason == "blocked by " + rock);

    // Well clear of it: allowed.
    ui::GroundSample away = on;
    away.position.x += 50.0f;
    ui::BrushPreview allowed = ui::planBrush(*composition, settings, asset, away, 1u);
    CHECK(allowed.instances[0].valid());
    CHECK(allowed.placeable());

    // And with collision avoidance off, the artist's judgement wins.
    app::PlacementSettings anyway = settings;
    anyway.avoidCollisions = false;
    CHECK(ui::planBrush(*composition, anyway, asset, on, 1u).instances[0].valid());
}

TEST_CASE("a brush plan respects its spacing and its density") {
    app::PlacementSettings settings;
    settings.mode = app::PlacementMode::Brush;
    settings.brushRadius = 8.0f;
    settings.spacing = 2.0f;
    settings.density = 1.0f;
    const auto full = app::planPlacements(settings, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f), 11u);
    REQUIRE(full.size() > 4);
    for (std::size_t i = 0; i < full.size(); ++i) {
        for (std::size_t j = i + 1; j < full.size(); ++j) {
            CHECK(glm::length(full[i].position - full[j].position) >= settings.spacing - 1e-3f);
        }
    }
    settings.density = 0.25f;
    const auto thin = app::planPlacements(settings, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f), 11u);
    CHECK(thin.size() < full.size());
    // Thinner, not closer together: density must not become a second spacing control.
    for (std::size_t i = 0; i < thin.size(); ++i) {
        for (std::size_t j = i + 1; j < thin.size(); ++j) {
            CHECK(glm::length(thin[i].position - thin[j].position) >= settings.spacing - 1e-3f);
        }
    }
}

// ---- the probe --------------------------------------------------------------------------------------

TEST_CASE("a ray finds the ground it points at, and reports nothing when it points at the sky") {
    Fixture f;
    scene::CompositionNode terrain;
    terrain.name = "ground";
    terrain.kind = scene::NodeKind::Terrain;
    terrain.worldMap = world::defaultWorld();
    terrain.worldMap.size = glm::vec2(400.0f, 400.0f);
    terrain.worldMap.prepare();
    REQUIRE(f.engine.composition()->addNode(std::move(terrain)).has_value());
    auto* composition = f.engine.composition();
    // The map from the composition, not the local that was just moved out of.
    const world::WorldMap& map = composition->findNode("ground")->worldMap;

    const scene::Camera camera = lookingDown();
    const ui::ViewRay down = ui::rayThroughNdc(camera, 16.0f / 9.0f, glm::vec2(0.0f, 0.0f));
    const ui::GroundSample hit = ui::sampleGroundAlong(*composition, down);
    REQUIRE(hit.valid);
    // The point the march found is on the surface: the height function agrees with it.
    CHECK_THAT(hit.position.y,
               Catch::Matchers::WithinAbs(map.height(glm::vec2(hit.position.x, hit.position.z)), 0.05));
    // And it is on the ray.
    const glm::vec3 along = down.origin + down.direction * hit.distance;
    CHECK_THAT(glm::length(along - hit.position), Catch::Matchers::WithinAbs(0.0, 0.05));

    ui::ViewRay up;
    up.origin = glm::vec3(0.0f, 10.0f, 0.0f);
    up.direction = glm::vec3(0.0f, 1.0f, 0.0f);
    CHECK_FALSE(ui::sampleGroundAlong(*composition, up).valid);
}

TEST_CASE("a box over the screen catches what is inside it and nothing else") {
    Fixture f;
    const std::string near = f.add("near", glm::vec3(0.0f, 0.0f, 0.0f));
    const std::string far = f.add("far", glm::vec3(300.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    const scene::Camera camera = lookingDown();
    const std::vector<std::string> caught =
        ui::nodesInScreenRect(*composition, camera, 16.0f / 9.0f, glm::vec2(-0.5f, -0.5f), glm::vec2(0.5f, 0.5f));
    CHECK(std::find(caught.begin(), caught.end(), near) != caught.end());
    CHECK(std::find(caught.begin(), caught.end(), far) == caught.end());
}

TEST_CASE("a point behind the camera does not project to a plausible screen position") {
    const scene::Camera camera = lookingDown();
    const ui::Projected behind = ui::projectPoint(camera, 16.0f / 9.0f, glm::vec3(0.0f, 40.0f, 400.0f));
    CHECK_FALSE(behind.inFront);
    const ui::Projected ahead = ui::projectPoint(camera, 16.0f / 9.0f, glm::vec3(0.0f, 0.0f, 0.0f));
    CHECK(ahead.inFront);
    CHECK(std::abs(ahead.ndc.x) < 0.1f);
}

// ---- the gizmo ---------------------------------------------------------------------------------------

TEST_CASE("an axis drag moves by what the ray says, not by the mouse delta") {
    const scene::Camera camera = lookingDown();
    const float aspect = 16.0f / 9.0f;
    ui::GizmoFrame frame;
    frame.origin = glm::vec3(0.0f);
    frame.scale = ui::gizmoWorldScale(camera, frame.origin);
    CHECK(frame.scale > 0.0f);

    // Press on the X arm. Its projected position is where the handle picker must find it.
    const auto [a, b] = ui::axisSegment(frame, ui::GizmoHandle::AxisX);
    const ui::Projected mid = ui::projectPoint(camera, aspect, (a + b) * 0.5f);
    REQUIRE(mid.inFront);
    CHECK(ui::pickHandle(camera, aspect, frame, ui::GizmoMode::Move, mid.ndc, 0.033f) ==
          ui::GizmoHandle::AxisX);

    ui::GizmoDrag drag;
    REQUIRE(ui::beginGizmoDrag(drag, camera, aspect, frame, ui::GizmoMode::Move, ui::GizmoHandle::AxisX,
                               mid.ndc));
    // Drag to where a point four metres along +X projects: the delta must come out as four metres.
    const ui::Projected target = ui::projectPoint(camera, aspect, (a + b) * 0.5f + glm::vec3(4.0f, 0.0f, 0.0f));
    const ui::GizmoDelta delta = ui::updateGizmoDrag(drag, camera, aspect, target.ndc, ui::GizmoSnap{});
    REQUIRE(delta.valid);
    CHECK_THAT(delta.translation.x, Catch::Matchers::WithinAbs(4.0, 0.05));
    CHECK_THAT(delta.translation.y, Catch::Matchers::WithinAbs(0.0, 1e-4));
    CHECK_THAT(delta.translation.z, Catch::Matchers::WithinAbs(0.0, 1e-4));
    CHECK(delta.readout.find("along X") != std::string::npos);

    // Asking twice gives the same answer: the update is pure, so the caller can re-apply from the
    // original transforms every frame instead of accumulating.
    const ui::GizmoDelta again = ui::updateGizmoDrag(drag, camera, aspect, target.ndc, ui::GizmoSnap{});
    CHECK_THAT(again.translation.x, Catch::Matchers::WithinAbs(delta.translation.x, 1e-6));
}

TEST_CASE("move snapping lands on the grid") {
    const scene::Camera camera = lookingDown();
    const float aspect = 16.0f / 9.0f;
    ui::GizmoFrame frame;
    frame.scale = ui::gizmoWorldScale(camera, frame.origin);
    const auto [a, b] = ui::axisSegment(frame, ui::GizmoHandle::AxisX);
    const glm::vec3 press = (a + b) * 0.5f;
    ui::GizmoDrag drag;
    REQUIRE(ui::beginGizmoDrag(drag, camera, aspect, frame, ui::GizmoMode::Move, ui::GizmoHandle::AxisX,
                               ui::projectPoint(camera, aspect, press).ndc));
    ui::GizmoSnap snap;
    snap.move = 1.0f;
    const ui::Projected target = ui::projectPoint(camera, aspect, press + glm::vec3(4.4f, 0.0f, 0.0f));
    const ui::GizmoDelta delta = ui::updateGizmoDrag(drag, camera, aspect, target.ndc, snap);
    REQUIRE(delta.valid);
    CHECK_THAT(delta.translation.x, Catch::Matchers::WithinAbs(4.0, 1e-3));
}

TEST_CASE("rotate and scale drags report their own units") {
    const scene::Camera camera = lookingDown();
    const float aspect = 16.0f / 9.0f;
    ui::GizmoFrame frame;
    frame.scale = ui::gizmoWorldScale(camera, frame.origin);

    ui::GizmoDrag rotate;
    const std::vector<glm::vec3> ring = ui::rotationRing(frame, ui::GizmoHandle::AxisY, 48);
    REQUIRE(ring.size() == 48);
    REQUIRE(ui::beginGizmoDrag(rotate, camera, aspect, frame, ui::GizmoMode::Rotate, ui::GizmoHandle::AxisY,
                               ui::projectPoint(camera, aspect, ring[0]).ndc));
    const ui::GizmoDelta turned = ui::updateGizmoDrag(
        rotate, camera, aspect, ui::projectPoint(camera, aspect, ring[12]).ndc, ui::GizmoSnap{});
    REQUIRE(turned.valid);
    CHECK(turned.readout.find("deg") != std::string::npos);
    // A quarter of the way round the ring is ninety degrees, whichever way the sign comes out.
    const float degrees = glm::degrees(2.0f * std::acos(std::clamp(turned.rotation.w, -1.0f, 1.0f)));
    CHECK_THAT(degrees, Catch::Matchers::WithinAbs(90.0, 2.0));

    ui::GizmoDrag scale;
    const auto [a, b] = ui::axisSegment(frame, ui::GizmoHandle::AxisX);
    REQUIRE(ui::beginGizmoDrag(scale, camera, aspect, frame, ui::GizmoMode::Scale, ui::GizmoHandle::AxisX,
                               ui::projectPoint(camera, aspect, b).ndc));
    const glm::vec3 twiceAsFar = frame.origin + (b - frame.origin) * 2.0f;
    const ui::GizmoDelta grown = ui::updateGizmoDrag(
        scale, camera, aspect, ui::projectPoint(camera, aspect, twiceAsFar).ndc, ui::GizmoSnap{});
    REQUIRE(grown.valid);
    CHECK_THAT(grown.scale.x, Catch::Matchers::WithinAbs(2.0, 0.05));
    CHECK_THAT(grown.scale.y, Catch::Matchers::WithinAbs(1.0, 1e-4)); // an axis handle scales one axis
}

// ---- serialization (§45) --------------------------------------------------------------------------------

TEST_CASE("painted assets, groups and transforms survive a save and a load") {
    Fixture f;
    auto* composition = f.engine.composition();
    const std::string a = f.add("a", glm::vec3(-3.0f, 0.0f, 1.0f));
    const std::string b = f.add("b", glm::vec3(3.0f, 0.0f, -1.0f));
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "arrangement", &group));
    // Move and turn the group, so what is written is the edit and not the authored transform.
    static_cast<void>(ui::moveNodes(f.engine, std::vector<std::string>{group}, glm::vec3(12.0f, 2.0f, -4.0f)));
    ui::setNodeRotation(f.engine, group, glm::vec3(0.0f, 35.0f, 0.0f));
    ui::setNodeScale(f.engine, a, glm::vec3(1.7f, 1.7f, 1.7f));

    const glm::vec3 worldA = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 worldB = composition->nodeWorldTransform(*composition->findNode(b)).position;
    const std::size_t nodes = composition->nodeCount();

    // Both halves of the round trip, because the project's `parameters` block overrides the scene
    // file and this project has twice lost time to an edit that was written to only one of them.
    const fs::path sceneFile = f.dir / "edited.json";
    const fs::path projectFile = f.dir / "edited.avgen.json";
    REQUIRE(f.engine.saveComposition(sceneFile).has_value());
    REQUIRE(f.engine.saveProject(projectFile).has_value());

    SECTION("the scene file alone") {
        app::Engine fresh(app::EngineMode::Offline);
        REQUIRE(fresh.loadComposition(sceneFile).has_value());
        auto* loaded = fresh.composition();
        REQUIRE(loaded != nullptr);
        CHECK(loaded->nodeCount() == nodes);
        REQUIRE(loaded->findNode(group) != nullptr);
        CHECK(loaded->findNode(group)->kind == scene::NodeKind::Group);
        CHECK(loaded->findNode(a)->parent == group);
        const glm::vec3 backA = loaded->nodeWorldTransform(*loaded->findNode(a)).position;
        const glm::vec3 backB = loaded->nodeWorldTransform(*loaded->findNode(b)).position;
        CHECK_THAT(backA.x, Catch::Matchers::WithinAbs(worldA.x, 1e-2));
        CHECK_THAT(backA.y, Catch::Matchers::WithinAbs(worldA.y, 1e-2));
        CHECK_THAT(backA.z, Catch::Matchers::WithinAbs(worldA.z, 1e-2));
        CHECK_THAT(backB.x, Catch::Matchers::WithinAbs(worldB.x, 1e-2));
        CHECK_THAT(backB.z, Catch::Matchers::WithinAbs(worldB.z, 1e-2));
        // The scale edit came back too.
        const auto* scale = fresh.params().find("nodes/" + a + "/scale");
        REQUIRE(scale != nullptr);
        CHECK_THAT(scale->baseComponent(0), Catch::Matchers::WithinAbs(1.7, 1e-3));
    }

    SECTION("the project, which is what an offline render reloads") {
        app::Engine fresh(app::EngineMode::Offline);
        REQUIRE(fresh.loadProject(projectFile).has_value());
        auto* loaded = fresh.composition();
        REQUIRE(loaded != nullptr);
        CHECK(loaded->nodeCount() == nodes);
        const glm::vec3 backA = loaded->nodeWorldTransform(*loaded->findNode(a)).position;
        CHECK_THAT(backA.x, Catch::Matchers::WithinAbs(worldA.x, 1e-2));
        CHECK_THAT(backA.y, Catch::Matchers::WithinAbs(worldA.y, 1e-2));
        CHECK_THAT(backA.z, Catch::Matchers::WithinAbs(worldA.z, 1e-2));
    }
}

TEST_CASE("a node that is deleted and undone saves the transform it had, not the one it was born with") {
    // The trap this guards: a CompositionNode registers its parameters from its own `transform`, so
    // an editor that moved things by writing only the parameter would have the move silently
    // reverted the moment the node left the scene and came back.
    Fixture f;
    ui::EditHistory history;
    const std::string a = f.add("a", glm::vec3(0.0f));
    history.push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(0.0f, 0.0f, 9.0f)));
    history.push(ui::deleteNodes(f.engine, std::vector<std::string>{a}));
    CHECK(history.undo(f.engine).ok());
    CHECK_THAT(f.positionOf(a).z, Catch::Matchers::WithinAbs(9.0, 1e-4));

    const fs::path file = f.dir / "restored.json";
    REQUIRE(f.engine.saveComposition(file).has_value());
    app::Engine fresh(app::EngineMode::Offline);
    REQUIRE(fresh.loadComposition(file).has_value());
    const auto* position = fresh.params().find("nodes/" + a + "/position");
    REQUIRE(position != nullptr);
    CHECK_THAT(position->baseComponent(2), Catch::Matchers::WithinAbs(9.0, 1e-3));
}

// ---- the editor as a whole -------------------------------------------------------------------------

TEST_CASE("the editor's own commands go through the history") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    editor.applyPick(f.engine, a, false, false);
    CHECK(editor.selection.nodes() == std::vector<std::string>{a});
    editor.applyPick(f.engine, b, true, false); // shift-click
    CHECK(editor.selection.size() == 2);

    editor.groupSelection(f.engine);
    REQUIRE(editor.selection.size() == 1);
    const std::string group = editor.selection.primary();
    CHECK(composition->findNode(group)->kind == scene::NodeKind::Group);

    // Clicking a member now selects the group; alt-clicking reaches the member itself.
    editor.applyPick(f.engine, a, false, false);
    CHECK(editor.selection.primary() == group);
    editor.applyPick(f.engine, a, false, true);
    CHECK(editor.selection.primary() == a);

    // Duplicate, then take all of it back.
    editor.selection.set(group);
    editor.duplicateSelection(f.engine);
    CHECK(composition->nodeCount() == 6);
    editor.undo(f.engine);
    CHECK(composition->nodeCount() == 3);
    editor.undo(f.engine); // the grouping
    CHECK(composition->nodeCount() == 2);
    CHECK(composition->findNode(a)->parent.empty());

    // Delete and undo.
    editor.selection.set(std::vector<std::string>{a, b});
    editor.deleteSelection(f.engine);
    CHECK(composition->nodeCount() == 0);
    editor.undo(f.engine);
    CHECK(composition->nodeCount() == 2);
    // Undo restored what was selected when the delete happened, so the artist can see what came
    // back rather than staring at a scene with nothing chosen.
    CHECK(editor.selection.size() == 2);
}

TEST_CASE("copy and paste leave the original alone") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("a", glm::vec3(0.0f));
    editor.selection.set(a);
    CHECK(editor.clipboardEmpty());
    editor.copySelection(f.engine);
    CHECK_FALSE(editor.clipboardEmpty());
    editor.paste(f.engine);
    CHECK(f.engine.composition()->nodeCount() == 2);
    CHECK(editor.selection.primary() != a);
    editor.paste(f.engine); // again, from the same clipboard
    CHECK(f.engine.composition()->nodeCount() == 3);
    editor.undo(f.engine);
    editor.undo(f.engine);
    CHECK(f.engine.composition()->nodeCount() == 1);
}

// ---- §44: placing one thing must not rebuild the world ------------------------------------------------

TEST_CASE("reusing a terrain's products builds the same scene as re-meshing it") {
    // The whole risk of the cache (ADR-092) is that a reused terrain is not the terrain that would
    // have been built. So: flatten a world, add a node, flatten again, and compare the two against
    // a run with the reuse switched off. If the scene differs by a single mesh or a single chunk
    // bound, the optimisation is a bug with a benchmark attached.
    const auto build = [](bool cache) {
        app::Engine engine(app::EngineMode::Offline);
        engine.newComposition();
        scene::CompositionNode terrain;
        terrain.name = "ground";
        terrain.kind = scene::NodeKind::Terrain;
        terrain.worldMap = world::defaultWorld();
        terrain.worldMap.size = glm::vec2(160.0f, 160.0f);
        terrain.worldMap.prepare();
        terrain.terrain.chunkSize = 40.0f;
        terrain.terrain.resolution = 16;
        REQUIRE(engine.composition()->addNode(std::move(terrain)).has_value());

        if (!cache) {
            ::setenv("AVGEN_NO_TERRAIN_CACHE", "1", 1);
        } else {
            ::unsetenv("AVGEN_NO_TERRAIN_CACHE");
        }
        // First flatten.
        static_cast<void>(engine.composition()->nodeBounds("ground"));
        // A structural edit that has nothing to do with the terrain, then a second flatten.
        scene::CompositionNode orb;
        orb.name = "orb";
        orb.kind = scene::NodeKind::Orb;
        orb.transform.position = glm::vec3(3.0f, 1.0f, 0.0f);
        REQUIRE(engine.composition()->addNode(std::move(orb)).has_value());
        static_cast<void>(engine.composition()->nodeBounds("orb"));

        struct Shape {
            std::size_t meshes = 0;
            std::size_t entities = 0;
            std::size_t chunks = 0;
            std::size_t triangles = 0;
            glm::vec3 lo{0.0f};
            glm::vec3 hi{0.0f};
        } shape;
        const scene::Scene& s = engine.composition()->scene();
        shape.meshes = s.meshes.size();
        shape.entities = s.entities.size();
        const scene::CompositionNode* built = engine.composition()->findNode("ground");
        shape.chunks = built->chunks.size();
        for (const world::TerrainChunk& chunk : built->chunks) {
            shape.triangles += s.meshes[chunk.meshes[0]].indices.size() / 3;
            shape.lo = glm::min(shape.lo, chunk.boundsMin);
            shape.hi = glm::max(shape.hi, chunk.boundsMax);
        }
        return shape;
    };

    const auto reused = build(true);
    const auto rebuilt = build(false);
    ::unsetenv("AVGEN_NO_TERRAIN_CACHE");

    CHECK(reused.chunks > 0);
    CHECK(reused.triangles > 0);
    CHECK(reused.meshes == rebuilt.meshes);
    CHECK(reused.entities == rebuilt.entities);
    CHECK(reused.chunks == rebuilt.chunks);
    // The triangle count is read through the chunks' *mesh ids*, so this also proves the rebasing:
    // a cached chunk whose ids were not moved to where its meshes actually landed would index some
    // other node's geometry and the count would not match.
    CHECK(reused.triangles == rebuilt.triangles);
    CHECK_THAT(reused.lo.y, Catch::Matchers::WithinAbs(rebuilt.lo.y, 1e-4));
    CHECK_THAT(reused.hi.y, Catch::Matchers::WithinAbs(rebuilt.hi.y, 1e-4));
}

TEST_CASE("duplicating a group and one of its members does not move the member twice") {
    // `topmostOf` drops the member from the set that gets the offset, but the member is still in the
    // batch as a descendant, and an earlier version of `duplicateNodes` treated anything the caller
    // named as a root. The child's local transform is relative to its parent, which has already
    // moved, so it came out twice as far away as the group it belongs to.
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-1.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(1.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "g", &group));

    const glm::vec3 worldA = composition->nodeWorldTransform(*composition->findNode(a)).position;
    const glm::vec3 offset(25.0f, 0.0f, 0.0f);
    std::vector<std::string> created;
    // The group *and* one of its members, which is what a shift-click and a Cmd+D produce.
    static_cast<void>(
        ui::duplicateNodes(f.engine, std::vector<std::string>{group, a}, offset, &created));

    // Find the copy of `a`: the child of the new group whose name is not `b`'s copy.
    std::string copiedGroup;
    for (const auto& node : composition->nodes()) {
        if (node && node->kind == scene::NodeKind::Group && node->name != group) {
            copiedGroup = node->name;
        }
    }
    REQUIRE_FALSE(copiedGroup.empty());
    const std::vector<std::string> children = ui::descendantsOf(*composition, copiedGroup);
    REQUIRE(children.size() == 2);
    for (const std::string& child : children) {
        const glm::vec3 world = composition->nodeWorldTransform(*composition->findNode(child)).position;
        // Every member of the copy is exactly one offset from its original, never two.
        const float dx = world.x - (child.find(a) == 0 ? worldA.x
                                                       : composition->nodeWorldTransform(
                                                             *composition->findNode(b)).position.x);
        CHECK_THAT(dx, Catch::Matchers::WithinAbs(offset.x, 1e-3));
    }
}

// ---- §3: one spatial-query surface, not one per consumer ---------------------------------------------

TEST_CASE("the ghost's terrain facts are the shared query's, to the last decimal") {
    // §3 forbids separate terrain logic per consumer, and the way a project acquires it is not by
    // deciding to -- it is by one consumer wanting a slightly different answer and writing three
    // lines instead of asking. So this asserts the brush's ground sample *is* TerrainQuery's answer,
    // which is the property that stops them drifting.
    Fixture f;
    scene::CompositionNode terrain;
    terrain.name = "ground";
    terrain.kind = scene::NodeKind::Terrain;
    terrain.worldMap = world::defaultWorld();
    terrain.worldMap.size = glm::vec2(300.0f, 300.0f);
    terrain.worldMap.prepare();
    REQUIRE(f.engine.composition()->addNode(std::move(terrain)).has_value());
    auto* composition = f.engine.composition();
    const world::TerrainQuery query = composition->terrainQuery();
    REQUIRE(query.valid());

    for (const glm::vec2 p : {glm::vec2(0.0f, 0.0f), glm::vec2(40.0f, -70.0f), glm::vec2(-120.0f, 95.0f)}) {
        const ui::GroundSample sample = ui::sampleGroundAt(*composition, p);
        const world::TerrainPoint point = query.at(p);
        CHECK_THAT(sample.position.y, Catch::Matchers::WithinAbs(point.height, 1e-5));
        CHECK_THAT(sample.waterDepth, Catch::Matchers::WithinAbs(point.waterDepth, 1e-5));
        CHECK(sample.submerged == point.water);
        CHECK_THAT(sample.canopyHeight, Catch::Matchers::WithinAbs(point.canopy, 1e-5));
        CHECK(sample.reject == point.reject);
        CHECK(sample.walkable == point.walkable);
        // And the degrees the artist sets a limit in are the degrees of the query's own normal.
        CHECK_THAT(sample.slopeDegrees,
                   Catch::Matchers::WithinAbs(glm::degrees(std::acos(std::clamp(point.normal.y, -1.0f, 1.0f))),
                                              1e-4));
    }
}

TEST_CASE("a refused placement can be nudged to somewhere the world accepts") {
    Fixture f;
    scene::CompositionNode terrain;
    terrain.name = "ground";
    terrain.kind = scene::NodeKind::Terrain;
    terrain.worldMap = world::defaultWorld();
    terrain.worldMap.size = glm::vec2(300.0f, 300.0f);
    terrain.worldMap.prepare();
    REQUIRE(f.engine.composition()->addNode(std::move(terrain)).has_value());
    auto* composition = f.engine.composition();

    // Well outside the map: refused for being out of bounds, whatever else is true of it.
    const glm::vec2 far(900.0f, 900.0f);
    CHECK_FALSE(ui::sampleGroundAt(*composition, far).insideWorld);

    assets::AssetDescriptor descriptor;
    descriptor.id = "fern";
    descriptor.naturalSize = glm::vec3(1.0f, 2.0f, 1.0f);
    descriptor.preferredScale = 2.0f;
    ui::BrushAsset asset{&descriptor, f.glb.generic_string()};

    app::PlacementSettings settings;
    settings.mode = app::PlacementMode::Single;
    settings.seed = 5u;
    settings.avoidCollisions = false;
    const ui::GroundSample outside = ui::sampleGroundAt(*composition, far);

    // Without the nudge it is refused, and the ghost says which constraint did it.
    const ui::BrushPreview refused = ui::planBrush(*composition, settings, asset, outside, 1u);
    REQUIRE(refused.instances.size() == 1);
    CHECK(refused.instances[0].issue == ui::PlacementIssue::OutsideWorld);

    // The nudge searches the world's own `nearestValidPoint`. From that far out there is nothing
    // within the search radius, so it stays refused rather than being teleported across the map --
    // which is the behaviour that matters: a snap that always succeeds is a snap that lies.
    app::PlacementSettings snapping = settings;
    snapping.snapToValid = true;
    snapping.snapSearchRadius = 10.0f;
    CHECK(ui::planBrush(*composition, snapping, asset, outside, 1u).instances[0].issue ==
          ui::PlacementIssue::OutsideWorld);

    // Just over the edge, though, it finds its way back in.
    const glm::vec2 edge(composition->findNode("ground")->worldMap.max().x + 4.0f, 0.0f);
    const ui::GroundSample justOut = ui::sampleGroundAt(*composition, edge);
    CHECK_FALSE(ui::planBrush(*composition, settings, asset, justOut, 1u).instances[0].valid());
    app::PlacementSettings reach = snapping;
    reach.snapSearchRadius = 60.0f;
    const ui::BrushPreview nudged = ui::planBrush(*composition, reach, asset, justOut, 1u);
    REQUIRE(nudged.instances.size() == 1);
    CHECK(nudged.instances[0].valid());
    // And it moved: the ghost is where the thing will actually be, not where the cursor was.
    CHECK(nudged.instances[0].position.x < edge.x);
}

// ---- regressions ---------------------------------------------------------------------------------

TEST_CASE("undoing a command that both removed and added does not collide over a recycled name") {
    // A Replace stroke erases `a` and paints something that is then given the name `a`, because
    // `uniqueName` hands out the first free one. If undo restores the old `a` while the new one is
    // still in the scene, the old one is renamed on the way in -- and every parameter path and
    // selection record in the command then names a node that is not there. The fix is to free the
    // names before handing them back: removals are taken first in *both* directions.
    Fixture f;
    ui::EditHistory history;
    const std::string original = f.add("a", glm::vec3(0.0f, 0.0f, 7.0f));
    REQUIRE(original == "a");

    ui::EditCommand replace("Replace");
    ui::EditCommand removal = ui::deleteNodes(f.engine, std::vector<std::string>{original});
    REQUIRE(removal.removed.size() == 1);
    for (ui::NodeRecord& record : removal.removed) {
        replace.removed.push_back(std::move(record));
    }
    // The name is free now, so the replacement takes it.
    scene::CompositionNode fresh;
    fresh.name = "a";
    fresh.kind = scene::NodeKind::Gltf;
    fresh.asset = f.glb.generic_string();
    fresh.transform.position = glm::vec3(0.0f, 0.0f, -7.0f);
    std::vector<scene::CompositionNode> batch;
    batch.push_back(std::move(fresh));
    std::vector<std::string> created;
    ui::EditCommand placed = ui::placeNodes(f.engine, std::move(batch), "Replace", &created);
    REQUIRE(created.size() == 1);
    CHECK(created.front() == "a"); // the collision this test is about
    for (ui::NodeRecord& record : placed.added) {
        replace.added.push_back(std::move(record));
    }
    history.push(std::move(replace));

    auto* composition = f.engine.composition();
    CHECK(composition->nodeCount() == 1);
    CHECK_THAT(f.positionOf("a").z, Catch::Matchers::WithinAbs(-7.0, 1e-4));

    const ui::EditApply undone = history.undo(f.engine);
    CHECK(undone.ok()); // no "came back as" problem
    CHECK(composition->nodeCount() == 1);
    REQUIRE(composition->findNode("a") != nullptr);
    // And it is the *original* that came back, at the position the original had.
    CHECK_THAT(f.positionOf("a").z, Catch::Matchers::WithinAbs(7.0, 1e-4));

    const ui::EditApply redone = history.redo(f.engine);
    CHECK(redone.ok());
    CHECK_THAT(f.positionOf("a").z, Catch::Matchers::WithinAbs(-7.0, 1e-4));
}

TEST_CASE("rotating an object inside a turned group turns it about the world axis, not its parent's") {
    // The gizmo's delta is world space; the parameter it writes is the node's *local* rotation.
    // Multiplying them directly is right only when the parent chain is unrotated, and wrong by
    // exactly the parent's rotation when it is not.
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    std::string group;
    static_cast<void>(ui::groupNodes(f.engine, std::vector<std::string>{a, b}, "g", &group));
    // Turn the group a quarter turn about X -- deliberately a different axis from the one the drag
    // will use. A parent turned about the *same* axis commutes with the delta and the wrong formula
    // gives the right answer, which is how this bug survives a test written without thinking about
    // it: the first version of this one rotated the group about Y and passed either way.
    ui::setNodeRotation(f.engine, group, glm::vec3(90.0f, 0.0f, 0.0f));

    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Rotate;
    editor.localSpace = false; // the world's Y, which is the axis the handle stands for
    editor.selection.set(a);

    const scene::Camera camera = lookingDown();
    const float aspect = 16.0f / 9.0f;
    ui::EditorInput input;
    input.overCanvas = true;

    // One frame to settle the gizmo frame, then read it back and aim at its Y ring.
    editor.update(f.engine, nullptr, camera, aspect, input);
    REQUIRE(editor.visuals().showGizmo);
    const ui::GizmoFrame frame = editor.visuals().gizmo;
    const std::vector<glm::vec3> ring = ui::rotationRing(frame, ui::GizmoHandle::AxisY, 48);
    REQUIRE(ring.size() == 48);

    const glm::quat worldBefore = composition->nodeWorldTransform(*composition->findNode(a)).rotation;

    // Pressed at 45 degrees round the ring rather than at 0. The three rotation rings intersect
    // wherever one of them crosses another's plane -- the Y ring's zero point lies on the X ring
    // too -- and at a crossing the picker takes the first axis it tested. Anywhere between the
    // crossings names exactly one ring.
    REQUIRE(ui::pickHandle(camera, aspect, frame, ui::GizmoMode::Rotate,
                           ui::projectPoint(camera, aspect, ring[6]).ndc,
                           0.033f) == ui::GizmoHandle::AxisY);
    input.ndc = ui::projectPoint(camera, aspect, ring[6]).ndc;
    input.leftPressed = true;
    input.leftDown = true;
    editor.update(f.engine, nullptr, camera, aspect, input);

    input.leftPressed = false;
    input.ndc = ui::projectPoint(camera, aspect, ring[12]).ndc; // a further eighth: 45 degrees on
    editor.update(f.engine, nullptr, camera, aspect, input);
    rig.frame(); // the drag's value is sent at the client's next frame
    f.engine.update(FrameTime{}); // the engine's frame recomputes the finals the node's world transform reads

    const glm::quat worldAfter = composition->nodeWorldTransform(*composition->findNode(a)).rotation;
    // The world-space change is a rotation about the world's Y and nothing else.
    const glm::quat delta = worldAfter * glm::inverse(worldBefore);
    const glm::vec3 axis = glm::axis(glm::normalize(delta));
    const float degrees = glm::degrees(glm::angle(glm::normalize(delta)));
    CHECK_THAT(degrees, Catch::Matchers::WithinAbs(45.0, 3.0));
    CHECK_THAT(std::abs(axis.y), Catch::Matchers::WithinAbs(1.0, 0.02));
    CHECK_THAT(axis.x, Catch::Matchers::WithinAbs(0.0, 0.02));
    CHECK_THAT(axis.z, Catch::Matchers::WithinAbs(0.0, 0.02));

    input.leftDown = false;
    input.leftReleased = true;
    editor.update(f.engine, nullptr, camera, aspect, input);
    CHECK(editor.history().undoSize() == 1); // and the whole drag is one thing to undo
}

// ---- ADR-2423: the gizmo writes through the Session ----------------------------------------------------------------

namespace {
// Presses on the X arm of a Move gizmo and drags `steps` frames along it, one client frame each. Returns the input, left
// held down, so the caller decides how it ends.
struct XDrag {
    scene::Camera camera = lookingDown();
    float aspect = 16.0f / 9.0f;
    ui::EditorInput input;
    ui::GizmoFrame frame;
    float grab = 0.5f; // where along the arm the press lands: a point the editor's own hit test calls the X arm
    glm::vec2 at(ui::WorldEditor& editor, float t) {
        const auto [from, to] = ui::axisSegment(editor.visuals().gizmo, ui::GizmoHandle::AxisX);
        return ui::projectPoint(camera, aspect, from + (to - from) * t).ndc;
    }
    // The plane handles crowd the inner arm and the head narrows the outer one: ask the picker rather than guess.
    void aim(ui::WorldEditor& editor) {
        for (int step = 0; step <= 14; ++step) {
            const float t = 0.30f + 0.04f * static_cast<float>(step);
            if (ui::pickHandle(camera, aspect, editor.visuals().gizmo, ui::GizmoMode::Move, at(editor, t),
                               ui::kHandlePickRadius) == ui::GizmoHandle::AxisX) {
                grab = t;
                return;
            }
        }
        FAIL("no point of the X arm picks as the X arm");
    }
};
} // namespace

TEST_CASE("A gizmo drag is one Session transaction: one history entry by You, undoable", "[ui][editor][gizmo][session]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set(a);
    const glm::vec3 before = f.positionOf(a);

    XDrag d;
    d.input.overCanvas = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    REQUIRE(editor.visuals().showGizmo);
    d.aim(editor);
    d.input.ndc = d.at(editor, d.grab);
    d.input.leftPressed = true;
    d.input.leftDown = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    REQUIRE(rig.gizmo->dragging()); // the press opened the transaction
    d.input.leftPressed = false;
    for (int i = 1; i <= 8; ++i) {
        d.input.ndc = d.at(editor, d.grab + 0.04f * static_cast<float>(i));
        editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
        rig.frame();
    }
    CHECK(f.positionOf(a).x > before.x + 0.1f);
    CHECK(edits.history().undoSize() == 0); // nothing is an entry until the release

    d.input.leftDown = false;
    d.input.leftReleased = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    rig.frame();
    REQUIRE(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "Move " + a);
    CHECK(ui::authorLabel(*edits.history().undoEntries()[0].command) == "You");
    const glm::vec3 after = f.positionOf(a);
    CHECK(after.x > before.x + 0.1f);

    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(f.positionOf(a) == before);
    REQUIRE(edits.execute(app::EditAction::Redo, f.engine));
    CHECK(f.positionOf(a) == after);
}

TEST_CASE("Esc during a gizmo drag restores the node and records nothing", "[ui][editor][gizmo][session]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(1.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set(a);
    const glm::vec3 before = f.positionOf(a);

    XDrag d;
    d.input.overCanvas = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    d.aim(editor);
    d.input.ndc = d.at(editor, d.grab);
    d.input.leftPressed = true;
    d.input.leftDown = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    d.input.leftPressed = false;
    for (int i = 1; i <= 5; ++i) {
        d.input.ndc = d.at(editor, d.grab + 0.04f * static_cast<float>(i));
        editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
        rig.frame();
    }
    REQUIRE(f.positionOf(a).x > before.x + 0.1f);

    d.input.escape = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    CHECK(f.positionOf(a) == before);
    CHECK(edits.history().undoSize() == 0);
    CHECK_FALSE(rig.gizmo->dragging());
    // Still held, and the pointer keeps moving: the cancelled drag does not come back to life.
    d.input.escape = false;
    d.input.ndc = d.at(editor, d.grab + 0.3f);
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    rig.frame();
    CHECK(f.positionOf(a) == before);
}

TEST_CASE("A gizmo press the Session refuses starts no drag, and says why", "[ui][editor][gizmo][session]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set(a);
    const glm::vec3 before = f.positionOf(a);

    // The engine answered BUSY to the gesture's first call: the gate shows it Busy until the next info tick.
    rig.availability.noteBusy(ui::session::tool::transaction_begin,
                              ai::ToolError{ai::ToolErrorCode::Busy, "Not during a show", "Waits for the show to stop", nullptr});

    XDrag d;
    d.input.overCanvas = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    d.aim(editor);
    d.input.ndc = d.at(editor, d.grab);
    d.input.leftPressed = true;
    d.input.leftDown = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    CHECK(editor.visuals().dragging == ui::GizmoHandle::None);
    CHECK_FALSE(editor.visuals().notice.empty());
    d.input.leftPressed = false;
    for (int i = 1; i <= 4; ++i) {
        d.input.ndc = d.at(editor, d.grab + 0.04f * static_cast<float>(i));
        editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
        rig.frame();
    }
    CHECK(f.positionOf(a) == before); // it never moved, so it cannot snap back
    CHECK(edits.history().undoSize() == 0);
}

TEST_CASE("A scale drag writes scale and position in the one entry", "[ui][editor][gizmo][session]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Scale;
    editor.selection.set(a);
    const glm::vec3 scaleBefore = [&] {
        const auto* p = f.engine.params().find("nodes/" + a + "/scale");
        return glm::vec3(p->baseComponent(0), p->baseComponent(1), p->baseComponent(2));
    }();

    XDrag d;
    d.input.overCanvas = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    REQUIRE(editor.visuals().showGizmo);
    const auto [from, to] = ui::axisSegment(editor.visuals().gizmo, ui::GizmoHandle::AxisX);
    d.input.ndc = ui::projectPoint(d.camera, d.aspect, from + (to - from) * 0.5f).ndc;
    d.input.leftPressed = true;
    d.input.leftDown = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    d.input.leftPressed = false;
    for (int i = 1; i <= 6; ++i) {
        d.input.ndc = ui::projectPoint(d.camera, d.aspect, from + (to - from) * (0.5f + 0.07f * static_cast<float>(i))).ndc;
        editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
        rig.frame();
    }
    d.input.leftDown = false;
    d.input.leftReleased = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    rig.frame();
    REQUIRE(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "Scale " + a);
    const auto* p = f.engine.params().find("nodes/" + a + "/scale");
    CHECK(p->baseComponent(0) != scaleBefore.x);
    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(p->baseComponent(0) == scaleBefore.x);
}

TEST_CASE("A drag that began on a panel does not open a selection box", "[ui][editor][box]") {
    // The bug: dragging a slider in the Parameters panel, or scrubbing the sequencer's timeline,
    // opened a selection box across the world.
    //
    // `EditorInput::leftDown` is a global fact about the mouse -- the button is down, somewhere --
    // and the box only ever asked that. Its *start* correctly required a press that landed on the
    // canvas, so a press on a panel left `boxFrom_` holding the last canvas press's position; then
    // the next frame saw "button down, and the pointer is a long way from boxFrom_" and called that
    // a drag. The further the panel from wherever you last clicked on the world, the more certain.
    Fixture f;
    f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));

    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const scene::Camera camera = lookingDown();
    const float aspect = 16.0f / 9.0f;

    // A real box first, so `boxFrom_` holds a live position -- which is what made the bug reachable.
    ui::EditorInput input;
    input.overCanvas = true;
    input.ndc = glm::vec2(-0.8f, -0.8f);
    input.leftPressed = true;
    input.leftDown = true;
    editor.update(f.engine, nullptr, camera, aspect, input);
    input.leftPressed = false;
    input.ndc = glm::vec2(0.8f, 0.8f);
    editor.update(f.engine, nullptr, camera, aspect, input);
    CHECK(editor.visuals().boxing); // the ordinary case still works
    input.leftDown = false;
    input.leftReleased = true;
    editor.update(f.engine, nullptr, camera, aspect, input);
    CHECK_FALSE(editor.visuals().boxing);

    // The legitimate box above selected what it swept, which is the point of it. Cleared here so
    // the checks below are about the phantom box and nothing else.
    editor.selection.clear();

    // Now a press that never touches the world: the button goes down over a panel, so `leftPressed`
    // is true but `overCanvas` is false -- exactly what ImGui reports when a slider takes the press,
    // or when a panel is being dragged by its tab.
    input.leftReleased = false;
    input.overCanvas = false;
    input.ndc = glm::vec2(-0.9f, 0.2f);
    input.leftPressed = true;
    input.leftDown = true;
    editor.update(f.engine, nullptr, camera, aspect, input);
    CHECK_FALSE(editor.visuals().boxing);

    // Held, and travelling far -- a slider drag. Nothing on the world may open.
    input.leftPressed = false;
    for (const float x : {-0.5f, 0.0f, 0.5f, 0.9f}) {
        input.ndc = glm::vec2(x, 0.2f);
        editor.update(f.engine, nullptr, camera, aspect, input);
        INFO("panel drag reached ndc x " << x);
        CHECK_FALSE(editor.visuals().boxing);
        CHECK_FALSE(editor.wantsMouse());
    }

    // And releasing it selects nothing, rather than catching whatever the phantom box swept.
    input.leftDown = false;
    input.leftReleased = true;
    editor.update(f.engine, nullptr, camera, aspect, input);
    CHECK(editor.selection.empty());
}

TEST_CASE("A history state has an identity, not just a depth", "[ui][editor][history]") {
    // What "is this what was saved?" needs. Depth cannot answer it: undo twice, make a different
    // edit, and the stack stands at the same height holding an entirely different document. A save
    // marker compared against a count would call that saved. So each command names the state it
    // produced, and the state is named by the newest one.
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f));
    const std::vector<std::string> one{a};
    ui::EditHistory history;

    const std::uint64_t empty = history.stateId();
    history.push(ui::moveNodes(f.engine, one, glm::vec3(1.0f, 0.0f, 0.0f)));
    const std::uint64_t afterFirst = history.stateId();
    CHECK(afterFirst != empty);

    history.push(ui::moveNodes(f.engine, one, glm::vec3(0.0f, 1.0f, 0.0f)));
    const std::uint64_t afterSecond = history.stateId();
    CHECK(afterSecond != afterFirst);

    SECTION("undo returns to the state that was there before, not to a new one") {
        history.undo(f.engine);
        CHECK(history.stateId() == afterFirst);
        history.undo(f.engine);
        CHECK(history.stateId() == empty);
        history.redo(f.engine);
        CHECK(history.stateId() == afterFirst);
        history.redo(f.engine);
        CHECK(history.stateId() == afterSecond);
    }

    SECTION("a different edit at the same depth is a different state") {
        // The case the save marker exists for. Both stacks are one deep; the documents are not the
        // same document, and nothing may call the second one saved because the first one was.
        history.undo(f.engine);
        REQUIRE(history.undoSize() == 1);
        history.push(ui::moveNodes(f.engine, one, glm::vec3(0.0f, 0.0f, 9.0f)));
        // Two deep again -- the same depth the second edit reached -- holding a different document.
        // A save marker that compared depths would call this saved.
        CHECK(history.undoSize() == 2);
        CHECK(history.stateId() != afterSecond);
        CHECK(history.stateId() != afterFirst);
        CHECK_FALSE(history.canRedo()); // and the old branch is gone
    }

    SECTION("clearing is a new identity, not a return to the beginning") {
        // A project was loaded or a scene swapped: the empty history now describes a different
        // document, and a marker taken before the clear must not match after it.
        history.clear();
        CHECK(history.stateId() != empty);
        CHECK(history.stateId() != afterFirst);
        CHECK(history.stateId() != afterSecond);
    }

    SECTION("the revision moves on every change, so a panel can tell without re-reading") {
        const std::uint64_t r0 = history.revision();
        history.undo(f.engine);
        const std::uint64_t r1 = history.revision();
        CHECK(r1 != r0);
        history.redo(f.engine);
        CHECK(history.revision() != r1);
        history.clear();
        CHECK(history.revision() != r0);
    }
}

TEST_CASE("Trimming moves what the empty stack means", "[ui][editor][history]") {
    // With a command dropped off the bottom, "undo everything" no longer lands on the document the
    // session opened with -- it lands on the document as it stood after the dropped command. If the
    // empty-stack identity did not move with it, a save marker could match a state the history can
    // no longer reach, and the project would claim to be saved when it is not.
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f));
    const std::vector<std::string> one{a};
    ui::EditHistory history(2); // capacity two, so the third push drops the first

    const std::uint64_t openedWith = history.stateId();
    history.push(ui::moveNodes(f.engine, one, glm::vec3(1.0f, 0.0f, 0.0f)));
    history.push(ui::moveNodes(f.engine, one, glm::vec3(1.0f, 0.0f, 0.0f)));
    CHECK(history.undoSize() == 2);
    CHECK(history.stateId() != openedWith);

    history.push(ui::moveNodes(f.engine, one, glm::vec3(1.0f, 0.0f, 0.0f)));
    CHECK(history.undoSize() == 2); // capacity held

    history.undo(f.engine);
    history.undo(f.engine);
    CHECK_FALSE(history.canUndo());
    // Back as far as the history goes -- and that is not where the session started.
    CHECK(history.stateId() != openedWith);
}

TEST_CASE("What you copied is still yours after deleting it", "[ui][editor][clipboard]") {
    // The clipboard used to hold the *names* of the selected nodes, so copy, delete, paste pasted
    // nothing -- and said so in a warning, which is a clear symptom of a clipboard that never held
    // anything. A person who copies something expects to still have it after deleting the original.
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);

    const std::string a = f.add("rock", glm::vec3(1.0f, 0.0f, 0.0f));
    editor.selection.set(a);
    editor.copySelection(f.engine);
    CHECK(edits.clipboard().holds(ui::kWorldNodesClipboardType));
    CHECK(edits.clipboard().payload().count == 1);

    // Delete the original. The clipboard is unaffected: it is holding a clone, not a reference.
    editor.deleteSelection(f.engine);
    REQUIRE(f.engine.composition()->findNode(a) == nullptr);
    CHECK(edits.clipboard().holds(ui::kWorldNodesClipboardType));

    editor.paste(f.engine);
    // Something came back, under a name of its own rather than colliding with the deleted one.
    const std::size_t nodes = f.engine.composition()->nodes().size();
    CHECK(nodes == 1);
    CHECK_FALSE(editor.selection.empty());

    // And the paste is one undoable step that takes it away again.
    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(f.engine.composition()->nodes().empty());
}

TEST_CASE("Paste gives new objects, never a second name for an old one", "[ui][editor][clipboard]") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);

    const std::string a = f.add("rock", glm::vec3(0.0f));
    editor.selection.set(a);
    editor.copySelection(f.engine);
    editor.paste(f.engine);
    editor.paste(f.engine);

    auto* composition = f.engine.composition();
    REQUIRE(composition->nodes().size() == 3); // the original and two pastes
    std::set<std::string> names;
    for (const auto& node : composition->nodes()) {
        names.insert(node->name);
    }
    // Three objects, three names: a paste that reused a name would be a second handle on one object,
    // and moving either would move both.
    CHECK(names.size() == 3);
    CHECK(names.contains(a));

    // The original is untouched by either paste.
    const scene::CompositionNode* original = composition->findNode(a);
    REQUIRE(original != nullptr);
    CHECK(original->transform.position == glm::vec3(0.0f));
}

TEST_CASE("Cut is one step, and undoing it brings the objects back", "[ui][editor][clipboard]") {
    // Copy changes nothing and is not an edit; the removal is. Undoing a cut has to bring the
    // objects back in one press rather than leaving the user to discover that the first Cmd+Z only
    // took back a copy.
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);

    const std::string a = f.add("rock", glm::vec3(0.0f));
    const std::string b = f.add("fern", glm::vec3(2.0f, 0.0f, 0.0f));
    editor.selection.set(std::vector<std::string>{a, b});

    REQUIRE(editor.cutSelection(f.engine));
    CHECK(f.engine.composition()->nodes().empty());
    CHECK(edits.clipboard().holds(ui::kWorldNodesClipboardType));
    // One entry, and it says what the user did rather than what the code reused.
    CHECK(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "Cut 2 objects");

    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(f.engine.composition()->nodes().size() == 2);
    // And the selection comes back with them, so the user can see what returned.
    CHECK(editor.selection.nodes().size() == 2);
}

TEST_CASE("A continuous edit is one entry, however many writes it made", "[ui][editor][history]") {
    // §20's requirement, at the level the edit system sees it. A slider or a numeric field writes a
    // parameter on every frame it is touched; sixty entries for one interaction makes undo useless,
    // because taking back "that change" becomes sixty presses and the user cannot tell how many.
    //
    // The mechanism is the history's drag coalescing: open once, write through, close once. This
    // tests it against the *system*, since that is what the menu and Cmd+Z now act on.
    Fixture f;
    app::EditSystem edits;
    const std::string a = f.add("lamp", glm::vec3(0.0f));
    const std::string path = "nodes/" + a + "/position";

    edits.history().beginDrag(f.engine, "Change Position", {path}, {a});
    CHECK(edits.history().dragging());
    // Many writes, the way an interaction makes them.
    for (int i = 1; i <= 60; ++i) {
        ui::setBaseComponents(f.engine, path, {static_cast<float>(i) * 0.1f, 0.0f, 0.0f});
    }
    // Nothing is in the history yet: the interaction is still happening.
    CHECK(edits.history().undoSize() == 0);
    CHECK_FALSE(edits.canExecute(app::EditAction::Undo));

    edits.history().commitDrag(f.engine);
    // One entry for the whole interaction.
    REQUIRE(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "Change Position");

    // And one press takes back the whole of it -- to where it stood before the interaction began,
    // not to the second-to-last frame of it.
    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(ui::baseComponents(f.engine, path)[0] == 0.0f);

    SECTION("an interaction that ends where it started leaves no entry") {
        // Press, wobble, come back, release. Nothing changed, so there is nothing to take back --
        // an entry here is one the user would press Cmd+Z for and see nothing happen.
        edits.history().beginDrag(f.engine, "Change Position", {path}, {a});
        ui::setBaseComponents(f.engine, path, {5.0f, 0.0f, 0.0f});
        ui::setBaseComponents(f.engine, path, {0.0f, 0.0f, 0.0f});
        edits.history().commitDrag(f.engine);
        CHECK(edits.history().undoSize() == 0);
    }

    SECTION("a cancelled interaction puts the value back and leaves no entry") {
        edits.history().beginDrag(f.engine, "Change Position", {path}, {a});
        ui::setBaseComponents(f.engine, path, {9.0f, 0.0f, 0.0f});
        edits.history().cancelDrag(f.engine);
        CHECK(edits.history().undoSize() == 0);
        CHECK(ui::baseComponents(f.engine, path)[0] == 0.0f);
    }
}

// ---- lock and hide ---------------------------------------------------------------------------------
//
// The complaint this answers: in Glowmere, aiming at anything standing on the valley floor selects
// the valley floor, because the ground is under the pointer everywhere. The image-editor answer is
// a padlock on the layer, so that is the answer here.

TEST_CASE("A lock covers what it is on and everything under it", "[ui][editor][lock]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    std::string group;
    const std::vector<std::string> members{a, b};
    ui::EditCommand command = ui::groupNodes(f.engine, members, "rocks", &group);
    REQUIRE_FALSE(group.empty());

    // The control: nothing is locked, so nothing answers yes.
    CHECK_FALSE(ui::nodeLocked(*composition, a));
    CHECK_FALSE(ui::nodeLocked(*composition, group));

    composition->findNode(a)->locked = true;
    CHECK(ui::nodeLocked(*composition, a));
    CHECK_FALSE(ui::nodeLocked(*composition, b));    // a sibling is not swept up
    CHECK_FALSE(ui::nodeLocked(*composition, group)); // nor is the parent

    composition->findNode(a)->locked = false;
    composition->findNode(group)->locked = true;
    CHECK(ui::nodeLocked(*composition, a)); // but a lock above does reach down
    CHECK(ui::nodeLocked(*composition, b));

    CHECK_FALSE(ui::nodeLocked(*composition, "no such node"));
}

TEST_CASE("A locked object does not answer the pointer", "[ui][editor][lock]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);

    // The control first, and it is the important half: every check below has to be able to fail.
    editor.applyPick(f.engine, a, false, false);
    REQUIRE(editor.selection.nodes() == std::vector<std::string>{a});

    const std::vector<std::string> one{a};
    editor.setNodesLocked(f.engine, one, true);
    // Locking what was held lets it go: a locked object with a gizmo still on it is still being
    // moved by the arrow keys, which is the one thing the lock was for.
    CHECK(editor.selection.empty());

    editor.applyPick(f.engine, a, false, false);
    CHECK(editor.selection.empty());
    // And it does not quietly select something else instead -- the click lands on nothing, the way
    // a click on the sky does.
    editor.applyPick(f.engine, b, false, false);
    REQUIRE(editor.selection.nodes() == std::vector<std::string>{b});
    editor.applyPick(f.engine, a, true, false); // shift-click: adds nothing, drops nothing
    CHECK(editor.selection.nodes() == std::vector<std::string>{b});

    SECTION("Select All leaves it out") {
        editor.selectAll(f.engine);
        CHECK(editor.selection.nodes() == std::vector<std::string>{b});
        editor.setNodesLocked(f.engine, one, false);
        editor.selectAll(f.engine);
        CHECK(editor.selection.size() == 2); // the control
    }

    SECTION("a drag box sweeps past it") {
        const scene::Camera camera = lookingDown();
        const float aspect = 16.0f / 9.0f;
        // Wide enough to catch both, so what it catches is decided by the lock and nothing else.
        const std::vector<std::string> caught =
            ui::nodesInScreenRect(*f.engine.composition(), camera, aspect, glm::vec2(-1.0f, -1.0f),
                                  glm::vec2(1.0f, 1.0f));
        REQUIRE(std::find(caught.begin(), caught.end(), a) != caught.end());
        REQUIRE(std::find(caught.begin(), caught.end(), b) != caught.end());

        const auto box = [&](ui::WorldEditor& ed) {
            ui::EditorInput input;
            input.overCanvas = true;
            input.ndc = glm::vec2(-0.95f, -0.95f);
            input.leftPressed = true;
            input.leftDown = true;
            ed.update(f.engine, nullptr, camera, aspect, input);
            input.leftPressed = false;
            input.ndc = glm::vec2(0.95f, 0.95f);
            ed.update(f.engine, nullptr, camera, aspect, input);
            REQUIRE(ed.visuals().boxing);
            input.leftDown = false;
            input.leftReleased = true;
            ed.update(f.engine, nullptr, camera, aspect, input);
        };

        editor.selection.clear();
        box(editor);
        CHECK(editor.selection.nodes() == std::vector<std::string>{b});

        // The control: unlocked, the very same drag catches both.
        editor.setNodesLocked(f.engine, one, false);
        editor.selection.clear();
        box(editor);
        CHECK(editor.selection.size() == 2);
    }
}

TEST_CASE("Hiding is an edit and locking is not", "[ui][editor][lock]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::vector<std::string> one{a};

    // Locking says how you are working, not what the scene is. Undo must not spend a press on it --
    // a padlock sitting between two real edits makes Cmd+Z do nothing visible and the user press it
    // again, which takes back the edit they wanted to keep.
    editor.setNodesLocked(f.engine, one, true);
    CHECK(edits.history().undoSize() == 0);
    editor.setNodesLocked(f.engine, one, false);
    CHECK(edits.history().undoSize() == 0);

    // Hiding is a change to the document, so it is one entry, and undo brings it back.
    const std::string path = "nodes/" + a + "/visible";
    REQUIRE(ui::baseComponents(f.engine, path).size() == 1);
    REQUIRE(ui::baseComponents(f.engine, path)[0] != 0.0f);
    editor.setNodesVisible(f.engine, one, false);
    REQUIRE(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "Hide " + a);
    CHECK(ui::baseComponents(f.engine, path)[0] == 0.0f);
    CHECK_FALSE(f.engine.composition()->findNode(a)->visible);

    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    CHECK(ui::baseComponents(f.engine, path)[0] != 0.0f);
    CHECK(f.engine.composition()->findNode(a)->visible);

    // Hiding what is already hidden is not an edit either: an entry here is one the user would
    // press Cmd+Z for and watch nothing happen.
    const std::size_t before = edits.history().undoSize();
    editor.setNodesVisible(f.engine, one, true);
    CHECK(edits.history().undoSize() == before);
}

TEST_CASE("A lock is saved with the scene, and a scene with no locks is written as it was",
          "[ui][editor][lock]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    const std::string clean = composition->toJson().dump();
    CHECK(clean.find("locked") == std::string::npos); // additive: an untouched scene gains no key

    composition->findNode(a)->locked = true;
    const nlohmann::json saved = composition->toJson();
    CHECK(saved["nodes"][0]["locked"] == true);

    auto reloaded = scene::Composition::fromJson(saved, f.engine.assets());
    REQUIRE(reloaded.has_value());
    CHECK((*reloaded)->findNode(a)->locked);
    CHECK_FALSE((*reloaded)->findNode("b")->locked);
}

// ---- heroes (ADR-072/074) --------------------------------------------------------------------
//
// The `heroes` block existed and could only be reached by hand-editing a scene file -- the camera
// director's "found no heroes to shoot" had no answer inside the application. These cover the half
// of the toggle that is not pixels: what a designated hero is measured to be, that it is undoable,
// and that undoing one gives back the hero that was there rather than a fresh guess at it.

TEST_CASE("designating an object measures the hero from the object") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("tower", glm::vec3(3.0f, 0.0f, -4.0f));
    auto* composition = f.engine.composition();
    CHECK_FALSE(ui::nodeIsHero(*composition, a));

    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    REQUIRE(composition->heroes().size() == 1);
    const world::HeroPoint& hero = composition->heroes().front();
    CHECK(hero.name == a);          // the hero is the object: the name is the whole of the tie
    CHECK(hero.assetId.empty());    // and it is a node in a scene, not an entry in a library
    CHECK(ui::nodeIsHero(*composition, a));

    // Measured, not guessed: the hero sits at the middle of the box the object occupies, and is as
    // big as that box.
    const scene::WorldBounds bounds = composition->nodeBounds(a);
    REQUIRE(bounds.valid);
    CHECK_THAT(hero.position.x, Catch::Matchers::WithinAbs(bounds.centre().x, 1e-4));
    CHECK_THAT(hero.position.y, Catch::Matchers::WithinAbs(bounds.centre().y, 1e-4));
    CHECK_THAT(hero.position.z, Catch::Matchers::WithinAbs(bounds.centre().z, 1e-4));
    CHECK_THAT(hero.height, Catch::Matchers::WithinAbs(bounds.size().y, 1e-4));
    CHECK_THAT(hero.radius,
               Catch::Matchers::WithinAbs(std::max(bounds.size().x, bounds.size().z) * 0.5f, 1e-4));
    // A camera has somewhere to stand, and the hero activates before the camera gets there --
    // `validate()` rejects the other way round, and a hero that activates inside its own shot never
    // activates while it is being looked at.
    CHECK(hero.preferredCameraDistance > 0.0f);
    CHECK(hero.activationRadius >= hero.preferredCameraDistance);
    CHECK(hero.validate().has_value());

    // Designating it again is not a second hero.
    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    CHECK(composition->heroes().size() == 1);
}

TEST_CASE("undesignating a hero is undoable and gives the authored one back") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("elder", glm::vec3(0.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    // An authored hero, with the judgements a person would have made about it: which one the shot
    // is about, and how it answers the music. None of that is derivable from the geometry, which is
    // the whole reason the command carries the hero rather than a flag.
    world::HeroPoint authored = ui::heroFromNode(*composition, a);
    authored.importance = 0.93f;
    authored.reactionProfile = "organism";
    authored.colorAccent = glm::vec3(0.1f, 0.8f, 0.4f);
    REQUIRE(composition->setHeroes({authored}).has_value());
    REQUIRE(ui::nodeIsHero(*composition, a));

    editor.setNodesHero(f.engine, std::vector<std::string>{a}, false);
    CHECK(composition->heroes().empty());
    CHECK_FALSE(ui::nodeIsHero(*composition, a));

    REQUIRE(edits.history().canUndo());
    CHECK(edits.history().undo(f.engine).ok());
    REQUIRE(composition->heroes().size() == 1);
    const world::HeroPoint& back = composition->heroes().front();
    CHECK(back.reactionProfile == "organism");          // not re-measured from the node
    CHECK_THAT(back.importance, Catch::Matchers::WithinAbs(0.93, 1e-6));
    CHECK_THAT(back.colorAccent.g, Catch::Matchers::WithinAbs(0.8, 1e-6));

    CHECK(edits.history().redo(f.engine).ok());
    CHECK(composition->heroes().empty());
}

TEST_CASE("heroes stay ranked, so the director's subject is the most important one") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string small = f.add("lamp", glm::vec3(-5.0f, 0.0f, 0.0f));
    const std::string big = f.add("spire", glm::vec3(5.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    editor.setNodesHero(f.engine, std::vector<std::string>{small}, true);
    editor.setNodesHero(f.engine, std::vector<std::string>{big}, true);
    REQUIRE(composition->heroes().size() == 2);
    // Equal importance: the tie is broken by the order they were designated in, which is the rule
    // the panel's tooltip states.
    CHECK(composition->heroes().front().name == small);

    // ...and a hero that is more important than the rest is the subject wherever it was declared.
    std::vector<world::HeroPoint> ranked = composition->heroes();
    ranked.back().importance = 0.9f;
    REQUIRE(composition->setHeroes(ranked).has_value());
    const std::string third = f.add("arch", glm::vec3(0.0f, 0.0f, -9.0f));
    editor.setNodesHero(f.engine, std::vector<std::string>{third}, true);
    CHECK(composition->heroes().front().name == big);
}

TEST_CASE("a designated hero survives a save and a load") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("monument", glm::vec3(1.0f, 0.0f, 2.0f));
    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    const world::HeroPoint declared = f.engine.composition()->heroes().front();

    const auto scenePath = f.dir / "heroic.scene.json";
    REQUIRE(f.engine.saveComposition(scenePath).has_value());
    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadComposition(scenePath).has_value());
    REQUIRE(reopened.composition()->heroes().size() == 1);
    const world::HeroPoint& loaded = reopened.composition()->heroes().front();
    CHECK(loaded.name == declared.name);
    CHECK(loaded.assetId.empty());
    CHECK_THAT(loaded.radius, Catch::Matchers::WithinAbs(declared.radius, 1e-4));
    CHECK(ui::nodeIsHero(*reopened.composition(), a));
}

// A hero is one object (ADR-107), and the name is the whole of the tie. A hero left in a file whose
// object is gone -- renamed, deleted, or written by hand for something that never existed -- still
// has to be visible in the panel and still has to be removable, or it is a subject the director
// keeps travelling to that nothing in the application can talk about. That is what the old
// "assembly" hero was, permanently.
TEST_CASE("a hero whose object is missing can still be undeclared") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    f.add("elder-crown", glm::vec3(0.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();

    world::HeroPoint orphan;
    orphan.name = "elder";     // nothing in this scene is called that
    orphan.importance = 0.95f;
    REQUIRE(composition->setHeroes({orphan}).has_value());
    CHECK_FALSE(ui::nodeIsHero(*composition, "elder-crown"));   // no row carries it
    REQUIRE(composition->findNode("elder") == nullptr);

    editor.setNodesHero(f.engine, std::vector<std::string>{"elder"}, false);
    CHECK(composition->heroes().empty());
    CHECK(edits.history().undo(f.engine).ok());
    REQUIRE(composition->heroes().size() == 1);
    CHECK(composition->heroes().front().name == "elder");

    // Declaring still needs an object to measure, so a name that is nobody's is refused rather than
    // producing a hero standing at the origin with a made-up size.
    editor.setNodesHero(f.engine, std::vector<std::string>{"nothing-called-this"}, true);
    CHECK(composition->heroes().size() == 1);
}

TEST_CASE("the overlay is told about every hero, and which one is the subject") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("lamp", glm::vec3(-5.0f, 0.0f, 0.0f));
    const std::string b = f.add("spire", glm::vec3(5.0f, 0.0f, 0.0f));
    editor.setNodesHero(f.engine, std::vector<std::string>{a, b}, true);
    // Ranked as a scene file would carry them -- most important first, which is the order
    // `briefFromHeroes` reads and the order the editor's writes keep.
    std::vector<world::HeroPoint> ranked = f.engine.composition()->heroes();
    REQUIRE(ranked.size() == 2);
    std::sort(ranked.begin(), ranked.end(),
              [&](const world::HeroPoint& x, const world::HeroPoint& y) { return x.name > y.name; });
    ranked.front().importance = 0.9f;   // spire
    ranked.back().importance = 0.3f;    // lamp
    REQUIRE(ranked.front().name == b);
    REQUIRE(f.engine.composition()->setHeroes(ranked).has_value());

    const scene::Camera camera = lookingDown();
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    // Nothing selected, nothing drawn: five heroes in a world used to be five rings standing over
    // the scenery at all times, in the viewport and in a take alike.
    CHECK(editor.visuals().heroMarkers.empty());

    editor.selection.set(std::vector<std::string>{a, b});
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    const auto& markers = editor.visuals().heroMarkers;
    REQUIRE(markers.size() == 2);
    CHECK(markers[0].name == b);        // ranked, so the subject is first
    CHECK(markers[0].subject);
    CHECK_FALSE(markers[1].subject);
    CHECK(markers[0].radius > 0.0f);
    CHECK(markers[0].height > 0.0f);

    // Unstarring takes the mark away with it: that is the feedback the toggle was missing.
    editor.setNodesHero(f.engine, std::vector<std::string>{b}, false);
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    REQUIRE(editor.visuals().heroMarkers.size() == 1);
    CHECK(editor.visuals().heroMarkers.front().name == a);

    // Playing does not hide them: something selected while the piece plays is something being
    // worked on.
    REQUIRE(f.engine.play().has_value());
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    CHECK(editor.visuals().heroMarkers.size() == 1);
    editor.selection.clear();
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    CHECK(editor.visuals().heroMarkers.empty());
}

// A hero describes an object that is already placed, so moving the object has to move the
// description with it. It used to be a snapshot taken at designation: drag the object and the
// director went on framing the space it used to occupy, with the editor's hero mark still on the
// ground where it had been. The screenshot that reported this had the ring twenty metres under the
// thing it was supposed to be describing.
TEST_CASE("a hero follows the object it describes") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("arch", glm::vec3(0.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    composition->setHeroSettleSeconds(0.0);   // settle immediately; the debounce has its own test
    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    REQUIRE(composition->heroes().size() == 1);

    auto tick = [&](double at) {
        FrameTime time;
        time.renderTime = at;
        time.deltaTime = 1.0 / 60.0;
        f.engine.update(time);
    };
    tick(0.0);
    const glm::vec3 declaredAt = composition->heroes().front().position;
    const float declaredRadius = composition->heroes().front().radius;

    // Move it the way the editor does, through the parameter.
    edits.history().push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(12.0f, 3.0f, -7.0f)));
    tick(1.0);
    const world::HeroPoint& moved = composition->heroes().front();
    CHECK_THAT(moved.position.x, Catch::Matchers::WithinAbs(declaredAt.x + 12.0, 1e-3));
    CHECK_THAT(moved.position.y, Catch::Matchers::WithinAbs(declaredAt.y + 3.0, 1e-3));
    CHECK_THAT(moved.position.z, Catch::Matchers::WithinAbs(declaredAt.z - 7.0, 1e-3));
    // By a delta, so a hero deliberately placed off-centre stays off-centre, and its size is not
    // re-measured behind the user's back.
    CHECK_THAT(moved.radius, Catch::Matchers::WithinAbs(declaredRadius, 1e-4));

    // Undo puts the object back, and the hero comes with it.
    CHECK(edits.history().undo(f.engine).ok());
    tick(2.0);
    CHECK_THAT(composition->heroes().front().position.x, Catch::Matchers::WithinAbs(declaredAt.x, 1e-3));
    CHECK_THAT(composition->heroes().front().position.z, Catch::Matchers::WithinAbs(declaredAt.z, 1e-3));

    SECTION("an authored offset between hero and object survives the move") {
        std::vector<world::HeroPoint> offset = composition->heroes();
        offset.front().position += glm::vec3(0.0f, -9.0f, 0.0f);   // as Glowmere's elder is
        REQUIRE(composition->setHeroes(offset).has_value());
        const glm::vec3 before = composition->heroes().front().position;
        edits.history().push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(4.0f, 0.0f, 0.0f)));
        tick(3.0);
        CHECK_THAT(composition->heroes().front().position.x, Catch::Matchers::WithinAbs(before.x + 4.0, 1e-3));
        CHECK_THAT(composition->heroes().front().position.y, Catch::Matchers::WithinAbs(before.y, 1e-3));
    }

    SECTION("a hero whose object is missing has nothing to follow and is left alone") {
        world::HeroPoint orphan;
        orphan.name = "elder";   // no node of that name
        orphan.position = glm::vec3(1.0f, 2.0f, 3.0f);
        REQUIRE(composition->setHeroes({orphan}).has_value());
        edits.history().push(ui::moveNodes(f.engine, std::vector<std::string>{a}, glm::vec3(50.0f, 0.0f, 0.0f)));
        tick(4.0);
        CHECK_THAT(composition->heroes().front().position.x, Catch::Matchers::WithinAbs(1.0, 1e-4));
    }
}

// Moving an object is a drag: sixty positions a second. Each one reaching the hero revision would
// re-cut the directed shot sixty times a second, and a re-cut folds the whole track. The world
// follows immediately; the revision waits for the motion to stop.
TEST_CASE("a hero's move reaches the director once, when the object stops") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("arch", glm::vec3(0.0f, 0.0f, 0.0f));
    auto* composition = f.engine.composition();
    composition->setHeroSettleSeconds(0.25);
    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    auto tick = [&](double at) {
        FrameTime time;
        time.renderTime = at;
        time.deltaTime = 1.0 / 60.0;
        f.engine.update(time);
    };
    tick(0.0);
    // The *placement* revision: a hero following its object is not a change to the cast, and the two
    // are counted apart so that a hero walking about during playback does not re-cut the film.
    const std::uint64_t before = composition->heroPlacementRevision();
    const std::uint64_t cast = composition->heroRevision();
    const float declaredX = composition->heroes().front().position.x;

    // A drag: twenty frames of movement inside the settle window.
    double now = 0.0;
    for (int frame = 1; frame <= 20; ++frame) {
        now = static_cast<double>(frame) / 60.0;
        REQUIRE(ui::setNodePosition(f.engine, a, glm::vec3(static_cast<float>(frame) * 0.5f, 0.0f, 0.0f)));
        tick(now);
        INFO("frame " << frame);
        CHECK(composition->heroPlacementRevision() == before);   // the shot is not re-cut mid-drag
    }
    // ...but the world already knows where it is, so nothing that reads a hero is stale meanwhile.
    CHECK_THAT(composition->heroes().front().position.x,
               Catch::Matchers::WithinAbs(static_cast<double>(declaredX) + 10.0, 0.5));

    // Let go: one bump, and only one, and the cast never moved.
    tick(now + 0.3);
    CHECK(composition->heroPlacementRevision() == before + 1);
    tick(now + 0.6);
    CHECK(composition->heroPlacementRevision() == before + 1);
    CHECK(composition->heroRevision() == cast);
}

// Importance, where the camera looks and how far it stands off decided every directed shot and
// could only be reached by hand-editing the scene file. The panel edits them live under the mouse
// and records one undo step when the drag ends, which is the same shape as a gizmo drag -- so this
// covers the half that is not pixels: the edit lands, it is undoable, and dragging does not re-cut
// the film sixty times a second.
TEST_CASE("a hero's importance, aim and stand-off can be edited and undone") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string a = f.add("arch", glm::vec3(2.0f, 0.0f, -3.0f));
    auto* composition = f.engine.composition();
    composition->setHeroSettleSeconds(0.0);
    editor.setNodesHero(f.engine, std::vector<std::string>{a}, true);
    REQUIRE(composition->heroes().size() == 1);
    const world::HeroPoint before = composition->heroes().front();

    auto tick = [&](double at) {
        FrameTime time;
        time.renderTime = at;
        time.deltaTime = 1.0 / 60.0;
        f.engine.update(time);
    };

    // A drag: the value lands immediately, and the *set* revision does not move -- only the
    // placement one, once the drag settles. That is what keeps a directed shot from being re-cut on
    // every frame of a slider.
    const std::uint64_t cast = composition->heroRevision();
    world::HeroPoint edited = before;
    for (int frame = 1; frame <= 5; ++frame) {
        edited.importance = 0.1f * static_cast<float>(frame);
        edited.position = before.position + glm::vec3(0.0f, 0.4f * static_cast<float>(frame), 0.0f);
        edited.preferredCameraDistance = before.preferredCameraDistance + static_cast<float>(frame);
        REQUIRE(composition->editHero(a, edited).has_value());
        CHECK_THAT(composition->heroes().front().importance,
                   Catch::Matchers::WithinAbs(static_cast<double>(edited.importance), 1e-6));
        CHECK(composition->heroRevision() == cast);
    }
    tick(1.0);   // the settle
    CHECK(composition->heroRevision() == cast);

    // One undo step for the whole drag, recorded when it ended.
    editor.recordHeroEdit(f.engine, before, edited);
    REQUIRE(edits.history().canUndo());
    CHECK(edits.history().undoLabel() == "Adjust hero " + a);
    CHECK(edits.history().undo(f.engine).ok());
    const world::HeroPoint back = composition->heroes().front();
    CHECK_THAT(back.importance, Catch::Matchers::WithinAbs(before.importance, 1e-6));
    CHECK_THAT(back.position.y, Catch::Matchers::WithinAbs(before.position.y, 1e-5));
    CHECK_THAT(back.preferredCameraDistance,
               Catch::Matchers::WithinAbs(before.preferredCameraDistance, 1e-5));
    CHECK(edits.history().redo(f.engine).ok());
    CHECK_THAT(composition->heroes().front().importance,
               Catch::Matchers::WithinAbs(0.5, 1e-6));

    // An edit the scene could not hold is refused rather than half-applied: a hero that activates
    // closer than the camera is meant to stand never activates on its own shot.
    world::HeroPoint impossible = composition->heroes().front();
    impossible.preferredCameraDistance = 100.0f;
    impossible.activationRadius = 10.0f;
    CHECK_FALSE(composition->editHero(a, impossible).has_value());
    CHECK_THAT(composition->heroes().front().preferredCameraDistance,
               Catch::Matchers::WithinAbs(before.preferredCameraDistance + 5.0, 1e-5));
    // ...and renaming is not an edit to a hero, it is a change to the cast.
    world::HeroPoint renamed = composition->heroes().front();
    renamed.name = "something-else";
    CHECK_FALSE(composition->editHero(a, renamed).has_value());
}

// ---- the navigation overlay (ADR-197) ----------------------------------------------------------
//
// `explore` has published a route, a leg, a destination and a path status since ADR-093 and nothing
// drew any of it. These pin the collection half -- what ends up in `EditorVisuals` given a
// selection -- for the same reason every other decision in this file is pinned here: the drawing
// itself is looked at with tools/overlay_shot.cpp, and the decision about *what* to draw must not
// need a window.

TEST_CASE("a route is collected for the selected walker and for nothing else",
          "[ui][editor][navigation]") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    const std::string walker = f.add("wanderer", glm::vec3(0.0f, 0.0f, 0.0f));
    const std::string rock = f.add("rock", glm::vec3(8.0f, 0.0f, 0.0f));

    entity::EntityDesc explorer;
    explorer.name = "wanderer";
    explorer.node = walker;
    explorer.behaviors.push_back({.kind = "explore", .name = "explore", .settings = {}});
    // A second entity that navigates nothing. It is the control: an overlay that drew a route for
    // a hovering craft would be inventing one, and a count alone could not tell the two apart.
    entity::EntityDesc hoverer;
    hoverer.name = "rock";
    hoverer.node = rock;
    hoverer.behaviors.push_back({.kind = "hover", .name = "hover", .settings = {}});
    REQUIRE(f.engine.composition()->setEntities({explorer, hoverer}).has_value());
    f.engine.rebind();

    const scene::Camera camera = lookingDown();
    const auto step = [&] { editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{}); };

    // Nothing selected, nothing drawn. The hero markers and the parent link work this way for the
    // stated reason -- a world of always-on annotations is a cat's cradle over the scenery -- and a
    // route, which is a polyline that moves every few seconds, is the worst offender of the three.
    step();
    CHECK(editor.visuals().navRoutes.empty());

    editor.selection.set(std::vector<std::string>{walker});
    step();
    REQUIRE(editor.visuals().navRoutes.size() == 1);
    const ui::EditorVisuals::NavRoute& route = editor.visuals().navRoutes.front();
    CHECK(route.entity == "wanderer");
    CHECK(route.node == walker);
    // The label is the whole point when there is no route to draw: a phase, so a character standing
    // still says which of the six things it is doing.
    CHECK(route.label.find("wanderer") != std::string::npos);
    CHECK(route.label.find("no navigation") == std::string::npos);

    // Selecting something that is not an entity is silent, rather than a route belonging to
    // whatever entity happened to be first.
    editor.selection.set(std::vector<std::string>{rock});
    step();
    REQUIRE(editor.visuals().navRoutes.size() == 1);
    CHECK(editor.visuals().navRoutes.front().entity == "rock");
    CHECK(editor.visuals().navRoutes.front().label.find("no navigation") != std::string::npos);

    // The toggle is wired to the collection, not only to the drawing: turning it off has to stop
    // the work, not just hide the result.
    editor.selection.set(std::vector<std::string>{walker});
    editor.showNavRoute = false;
    step();
    CHECK(editor.visuals().navRoutes.empty());
    CHECK(editor.navStatus().find("Choose a character") == std::string::npos);
}

TEST_CASE("the navigation overlay says why it is drawing nothing", "[ui][editor][navigation]") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    f.add("rock", glm::vec3(0.0f, 0.0f, 0.0f));
    const scene::Camera camera = lookingDown();

    editor.showNavGrid = true;
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    // Three switches are on and three of them draw nothing, because this scene has no terrain and
    // therefore no navigation graph. Every one of those states is said out loud: a checkbox whose
    // effect cannot be seen is indistinguishable from a checkbox wired to nothing, and shipping the
    // second one is this project's recurring failure.
    CHECK(editor.visuals().navCells.empty());
    CHECK(editor.navStatus().find("No characters in this scene") != std::string::npos);
    CHECK(editor.navStatus().find("Choose a character") != std::string::npos);
}

TEST_CASE("the nav grid overlay collects the cells near the view and counts what it capped",
          "[ui][editor][navigation]") {
    Fixture f;
    app::EditSystem edits;
    ui::Selection selection; // ADR-2364: the editor edits a selection it does not own
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    f.add("rock", glm::vec3(0.0f, 0.0f, 0.0f));

    // A flat two hundred metre square with nothing on it. Installed directly on the entity world
    // rather than built from a terrain node, because what is under test is the *collection* -- the
    // radius, the cap and the flags -- and generating a quarter of a million triangles to check a
    // radius would be measuring the terrain generator.
    //
    // Safe only because this composition has no entities: `rebuild()` re-installs the navigator
    // when there is somebody to walk (ADR-193), and would otherwise replace this one.
    world::WorldMap map;
    map.name = "flat";
    map.size = glm::vec2(200.0f, 200.0f);
    map.baseHeight = 0.0f;
    map.prepare();
    world::Ecology ecology;
    world::ClearanceField clearance;
    clearance.map = &map;
    clearance.ecology = &ecology;
    clearance.cameraRadius = 0.6f;
    clearance.groundClearance = 0.0f;
    entity::Navigator nav(&map, clearance);
    nav.buildGrid(4.0f);
    REQUIRE(nav.grid() != nullptr);
    REQUIRE(nav.grid()->valid());
    f.engine.composition()->entityWorld().setNavigator(nav);

    scene::Camera camera = lookingDown();
    camera.position = glm::vec3(0.0f, 60.0f, 60.0f);
    camera.target = glm::vec3(0.0f, 0.0f, 0.0f);

    editor.showNavGrid = true;
    editor.navGridRadius = 20.0f;
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    const std::size_t near = editor.visuals().navCells.size();
    // A disc of radius 20 at four-metre cells is about pi*400/16 ~= 78 cells. Bounded rather than
    // pinned to a number, because the exact count depends on where the cell lattice falls.
    CHECK(near > 50);
    CHECK(near < 120);
    CHECK_THAT(editor.visuals().navCellSize, Catch::Matchers::WithinAbs(4.0, 1e-6));
    // Every collected cell really is near the view, and not merely in the same grid.
    for (const ui::EditorVisuals::NavCellMark& cell : editor.visuals().navCells) {
        const float dx = cell.centre.x - camera.target.x;
        const float dz = cell.centre.z - camera.target.z;
        CHECK(std::sqrt(dx * dx + dz * dz) <= 20.0f + 1e-3f);
        CHECK((cell.flags & entity::NavWalkable) != 0); // flat ground with nothing on it
    }

    // The radius is the cost knob, so it has to actually change the cost.
    editor.navGridRadius = 60.0f;
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    CHECK(editor.visuals().navCells.size() > near * 5);
    CHECK(editor.navStatus().find("squares drawn") != std::string::npos);

    // Off means off, and the status stops claiming a count it is not producing.
    editor.showNavGrid = false;
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    CHECK(editor.visuals().navCells.empty());
    CHECK(editor.navStatus().find("squares drawn") == std::string::npos);

    // The interest points the grid extracted, which nothing in this project has ever read. A flat
    // square with no water has no shore; it does have walkable local maxima, so `vista` is the arm
    // that can fail here and `shore` is the arm that says the two are not the same list.
    editor.showNavPoints = true;
    editor.update(f.engine, nullptr, camera, 16.0f / 9.0f, ui::EditorInput{});
    CHECK(editor.visuals().navShore.size() == nav.grid()->shorePoints().size());
    CHECK(editor.visuals().navVistas.size() == nav.grid()->vistaPoints().size());
}

// ---- lights in the undo history ----------------------------------------------------------------

TEST_CASE("adding and deleting a light is one undo step each") {
    // The panel spec's §18: create -> modify -> delete -> undo restores the light. The record is
    // the whole list before and after (`LightChange`), so the inverse of any light edit is the
    // list it replaced -- there is no per-gesture inverse to get wrong.
    Fixture f;
    ui::EditHistory history;
    auto* comp = f.engine.composition();
    REQUIRE(comp != nullptr);

    const auto lightNames = [&] {
        std::vector<std::string> out;
        for (const auto& a : comp->authoredLights()) {
            out.push_back(a.light.name);
        }
        return out;
    };

    // Create.
    {
        ui::EditCommand add("Add light");
        add.lights = std::make_unique<ui::LightChange>();
        add.lights->before = comp->authoredLights();
        scene::Composition::AuthoredLight lamp;
        lamp.light.name = "Key";
        lamp.light.type = scene::PunctualLight::Type::Spot;
        lamp.light.intensity = 5.0f;
        add.lights->after = add.lights->before;
        add.lights->after.push_back(lamp);
        REQUIRE(ui::applyEdit(f.engine, add, true).ok());
        history.push(std::move(add));
    }
    REQUIRE(lightNames() == std::vector<std::string>{"Key"});
    // Present *and* addressable: a light nobody can key is not authored.
    CHECK(f.engine.params().find("lights/Key/intensity") != nullptr);

    // Modify, through the parameter -- which is where a numeric edit belongs (ADR-271), not in
    // the LightChange.
    auto* intensity = f.engine.params().findAs<float>("lights/Key/intensity");
    REQUIRE(intensity != nullptr);
    intensity->setBase(9.0f);
    // Then step a frame, because that is when `applyParameters` writes the base back into the
    // authored light. Without it the delete below would capture the intensity the light was
    // *created* with and the undo would restore 5.0 over the user's 9.0 -- which is what this test
    // did before the tick was added, and is a real ordering dependency rather than a formality.
    {
        FrameTime time;
        time.renderTime = 0.0;
        time.deltaTime = 1.0 / 60.0;
        f.engine.update(time);
    }
    REQUIRE_THAT(comp->authoredLights()[0].light.intensity, Catch::Matchers::WithinAbs(9.0, 1e-4));

    // Delete.
    {
        ui::EditCommand del("Delete light");
        del.lights = std::make_unique<ui::LightChange>();
        del.lights->before = comp->authoredLights();
        del.lights->after = {};
        REQUIRE(ui::applyEdit(f.engine, del, true).ok());
        history.push(std::move(del));
    }
    CHECK(comp->authoredLights().empty());
    // The knobs go with it, or the Parameters window lists a light the scene no longer has.
    CHECK(f.engine.params().find("lights/Key/intensity") == nullptr);

    // Undo the delete.
    REQUIRE(history.canUndo());
    REQUIRE(history.undo(f.engine).ok());
    REQUIRE(lightNames() == std::vector<std::string>{"Key"});
    CHECK(f.engine.params().find("lights/Key/intensity") != nullptr);
    // Back with what it was, not with a default: the deleted light carried a 9.0 the user set.
    CHECK_THAT(comp->authoredLights()[0].light.intensity, Catch::Matchers::WithinAbs(9.0, 1e-4));

    // Undo the add.
    REQUIRE(history.undo(f.engine).ok());
    CHECK(comp->authoredLights().empty());

    // And redo brings it back, which is the arm that catches an inverse applied in one direction
    // only.
    REQUIRE(history.canRedo());
    REQUIRE(history.redo(f.engine).ok());
    CHECK(lightNames() == std::vector<std::string>{"Key"});
}

// ---- a light that rides a node: the editor finds it where it lights from -------------------------------------------

namespace {
// "post" hangs under "turned", which is moved, turned a quarter and scaled unevenly; "riding" hangs on "post".
void ridingLightScene(Fixture& f) {
    using nlohmann::json;
    const json box{{"name", "post"}, {"kind", "procedural"}, {"parent", "turned"}, {"position", {1.0, 0.0, 0.0}},
                   {"procedural", {{"source", {{"kind", "box"}, {"size", {0.2, 0.2, 0.2}}}},
                                   {"distribution", {{"kind", "single"}}}}}};
    const json turned{{"name", "turned"}, {"kind", "group"}, {"position", {10.0, 0.0, 0.0}},
                      {"rotation", {0.0, 90.0, 0.0}}, {"scale", {2.0, 1.0, 3.0}}};
    const json riding{{"name", "riding"}, {"type", "spot"}, {"node", "post"}, {"position", {0.5, 2.0, 0.0}},
                      {"direction", {0.0, -1.0, 0.0}}};
    const json free{{"name", "free"}, {"type", "point"}, {"position", {-10.0, 2.0, 0.0}}};
    const auto loaded = f.engine.setCompositionJson(json{{"format", "avgen-scene"}, {"version", 1}, {"name", "light"},
                                                         {"nodes", {turned, box}}, {"lights", {riding, free}}});
    REQUIRE(loaded.has_value());
    f.engine.update(FrameTime{0.0, 0.0, 0});
}

const scene::PunctualLight& drawnLight(Fixture& f, const std::string& name) {
    for (const scene::PunctualLight& l : f.engine.composition()->scene().lights) {
        if (l.name == name) {
            return l;
        }
    }
    FAIL("no drawn light " << name);
    return f.engine.composition()->scene().lights.front();
}

glm::vec3 markerOf(const ui::WorldEditor& editor, const std::string& name) {
    for (const auto& m : editor.visuals().lightMarkers) {
        if (m.name == name) {
            return m.position;
        }
    }
    FAIL("no marker " << name);
    return {};
}

bool near3(glm::vec3 a, glm::vec3 b, float eps = 1e-3f) { return glm::length(a - b) < eps; }

glm::vec3 localLightPosition(Fixture& f) {
    const auto* p = f.engine.params().find("lights/riding/position");
    REQUIRE(p != nullptr);
    return {p->baseComponent(0), p->baseComponent(1), p->baseComponent(2)};
}

scene::Camera lookingAt(glm::vec3 p) {
    scene::Camera camera = lookingDown();
    camera.position = p + glm::vec3(0.0f, 12.0f, 12.0f);
    camera.target = p;
    return camera;
}

// A move along the gizmo's X arm, or a turn about its X ring, pressed, dragged and released.
void dragX(Fixture& f, GizmoRig& rig, ui::WorldEditor& editor, XDrag& d) {
    d.input.overCanvas = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    REQUIRE(editor.visuals().showGizmo);
    std::vector<glm::vec2> path;
    if (editor.gizmoMode == ui::GizmoMode::Move) {
        d.aim(editor);
        for (int i = 0; i <= 8; ++i) {
            path.push_back(d.at(editor, d.grab + 0.04f * static_cast<float>(i)));
        }
    } else {
        const auto ring = ui::rotationRing(editor.visuals().gizmo, ui::GizmoHandle::AxisX, 72);
        for (std::size_t s = 0; s < ring.size() && path.empty(); ++s) {
            const glm::vec2 at = ui::projectPoint(d.camera, d.aspect, ring[s]).ndc;
            if (ui::pickHandle(d.camera, d.aspect, editor.visuals().gizmo, editor.gizmoMode, at,
                               ui::kHandlePickRadius) == ui::GizmoHandle::AxisX) {
                for (std::size_t i = 0; i <= 6; ++i) {
                    path.push_back(ui::projectPoint(d.camera, d.aspect, ring[(s + i) % ring.size()]).ndc);
                }
            }
        }
    }
    REQUIRE(!path.empty());
    d.input.ndc = path.front();
    d.input.leftPressed = true;
    d.input.leftDown = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    REQUIRE(rig.gizmo->dragging());
    d.input.leftPressed = false;
    for (std::size_t i = 1; i < path.size(); ++i) {
        d.input.ndc = path[i];
        editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
        rig.frame();
        f.engine.update(FrameTime{0.0, 0.0, 0});
    }
    d.input.leftDown = false;
    d.input.leftReleased = true;
    editor.update(f.engine, nullptr, d.camera, d.aspect, d.input);
    rig.frame();
    f.engine.update(FrameTime{0.0, 0.0, 0});
}
} // namespace

TEST_CASE("A riding light's marker is where it lights from", "[ui][editor][ridinglight]") {
    Fixture f;
    ridingLightScene(f);
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.update(f.engine, nullptr, lookingDown(), 16.0f / 9.0f, ui::EditorInput{});
    CHECK(near3(drawnLight(f, "riding").position, glm::vec3(10.0f, 2.0f, -3.0f)));
    CHECK(near3(markerOf(editor, "riding"), drawnLight(f, "riding").position));
    CHECK(near3(markerOf(editor, "free"), glm::vec3(-10.0f, 2.0f, 0.0f)));

    // The node it rides moves: so does the marker.
    auto* parent = f.engine.params().find("nodes/turned/position");
    REQUIRE(parent != nullptr);
    parent->setBaseComponent(0, 14.0f);
    f.engine.update(FrameTime{0.0, 0.0, 0});
    editor.update(f.engine, nullptr, lookingDown(), 16.0f / 9.0f, ui::EditorInput{});
    CHECK(near3(markerOf(editor, "riding"), glm::vec3(14.0f, 2.0f, -3.0f)));
}

TEST_CASE("A click on a riding light finds it, and framing goes to it", "[ui][editor][ridinglight]") {
    Fixture f;
    ridingLightScene(f);
    const glm::vec3 at = drawnLight(f, "riding").position;
    scene::Camera camera = lookingDown();
    camera.position = at + glm::vec3(0.0f, 0.0f, 5.0f);
    camera.target = at;
    CHECK(ui::pickLightMarker(*f.engine.composition(), camera, 16.0f / 9.0f, glm::vec2(0.0f)) == 0);

    scene::WorldBounds bounds;
    const std::vector<ui::SelectionRef> refs{{ui::SelectionRef::Kind::Light, "riding"}};
    ui::includeSelectedPoints(bounds, *f.engine.composition(), refs);
    REQUIRE(bounds.valid);
    CHECK(near3(bounds.centre(), at));
}

TEST_CASE("Dragging a riding light moves it along the world, writing its own offset", "[ui][editor][ridinglight]") {
    Fixture f;
    ridingLightScene(f);
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set({ui::SelectionRef::Kind::Light, "riding"});
    const glm::vec3 before = drawnLight(f, "riding").position;
    const glm::vec3 local = localLightPosition(f);

    XDrag d;
    d.camera = lookingAt(before);
    dragX(f, rig, editor, d);
    const glm::vec3 moved = drawnLight(f, "riding").position - before;
    CHECK(moved.x > 0.1f);
    CHECK(std::abs(moved.y) < 1e-3f);
    CHECK(std::abs(moved.z) < 1e-3f);
    // turned a quarter and scaled by 3 across: world east is the light's own +Z, a third as far
    CHECK(near3(localLightPosition(f), local + glm::vec3(0.0f, 0.0f, moved.x / 3.0f)));
    CHECK(near3(markerOf(editor, "riding"), drawnLight(f, "riding").position));
    REQUIRE(edits.history().undoSize() == 1);
    REQUIRE(edits.execute(app::EditAction::Undo, f.engine));
    f.engine.update(FrameTime{0.0, 0.0, 0});
    CHECK(near3(localLightPosition(f), local));
    CHECK(near3(drawnLight(f, "riding").position, before));
}

TEST_CASE("Turning a riding light turns its beam about the world axis", "[ui][editor][ridinglight]") {
    Fixture f;
    ridingLightScene(f);
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Rotate;
    editor.selection.set({ui::SelectionRef::Kind::Light, "riding"});
    const glm::vec3 place = drawnLight(f, "riding").position;
    const glm::vec3 before = drawnLight(f, "riding").direction;

    XDrag d;
    d.camera = lookingAt(place);
    d.camera.position.x += 10.0f; // from the side too: head on, the ring about X is a line
    dragX(f, rig, editor, d);
    const glm::vec3 after = drawnLight(f, "riding").direction;
    CHECK(glm::length(after - before) > 0.05f);
    CHECK(std::abs(after.x - before.x) < 1e-3f); // a turn about world X leaves X alone
    CHECK(near3(drawnLight(f, "riding").position, place));
    CHECK(edits.history().undoSize() == 1);
}

TEST_CASE("A light dragged along with the node it rides moves once", "[ui][editor][ridinglight]") {
    Fixture f;
    ridingLightScene(f);
    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    GizmoRig rig(f, edits, editor);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set("turned"); // the light rides a node inside it
    editor.selection.toggle({ui::SelectionRef::Kind::Light, "riding"});
    const glm::vec3 before = drawnLight(f, "riding").position;
    const glm::vec3 local = localLightPosition(f);
    const glm::vec3 node = f.positionOf("turned");

    XDrag d;
    d.camera = lookingAt(before);
    dragX(f, rig, editor, d);
    CHECK(f.positionOf("turned").x > node.x + 0.1f);
    CHECK(near3(localLightPosition(f), local));
    CHECK(near3(drawnLight(f, "riding").position - before, f.positionOf("turned") - node));
    CHECK(edits.history().undoSize() == 1);
}
