// ADR-2364: ONE selection. The world editor's, the legacy World panel's and the application's three selection stores
// are collapsed into the Studio store's `SceneSelection` (`workspace.project.selection`) and `InspectedSubject`.
//
// What is checked: after a viewport pick, an outline pick, an undo and a redo, there is one selection and it reads the
// same through every reader -- the world editor (what the gizmo and the edits act on), the legacy World panel
// (`worldSelectionOf`, what its Overview highlights and its Inspector shows) and Inspect (the store's subject and
// selection, what the outline highlights and the inspector shows).

#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "support/gltf_fixture.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/studio/store.hpp"
#include "ui/world_edit.hpp"
#include "ui/world_editor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;
using Subject = ui::studio::InspectedSubject;

namespace {

struct Fixture {
    fs::path dir;
    fs::path glb;
    app::Engine engine{app::EngineMode::Offline};
    ui::studio::StudioStore store;
    ui::WorldEditor editor{store.workspace.project.selection};
    app::EditSystem edits;

    Fixture() {
        dir = fs::temp_directory_path() / ("avgen_inspect_selection_" + std::to_string(static_cast<long long>(::getpid())));
        fs::remove_all(dir);
        fs::create_directories(dir);
        const auto tmp = testsupport::writeTriangleGlb("inspect_selection");
        glb = dir / "tri.glb";
        fs::copy_file(tmp, glb, fs::copy_options::overwrite_existing);
        fs::remove(tmp);
        engine.newComposition();
        editor.attachEdits(edits);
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
};

// Every reader's answer to "what is selected", after the store has caught up as it does at the top of each frame.
struct Views {
    std::vector<std::string> editorNodes;  // the world editor's (the same object as the store's)
    std::string editorPrimary;
    ui::WorldSelection worldPanel;         // the legacy World panel's Overview highlight and Inspector
    std::vector<std::string> inspectNodes; // Inspect's outline highlight
    Subject inspectSubject;                // Inspect's inspector
};

Views look(Fixture& f) {
    f.store.syncSelection();
    Views v;
    v.editorNodes = f.editor.selection.nodes();
    v.editorPrimary = f.editor.selection.primary();
    v.worldPanel = ui::worldSelectionOf(f.store.workspace.project);
    for (const ui::SelectionRef& r : f.store.workspace.project.selection.refs()) {
        v.inspectNodes.push_back(r.name);
    }
    v.inspectSubject = f.store.workspace.project.subject;
    return v;
}

// One consistent selection whose primary node is `primary`.
void requireOne(Fixture& f, const std::vector<std::string>& nodes, const std::string& primary) {
    const Views v = look(f);
    CHECK(&f.editor.selection == &f.store.workspace.project.selection); // one object, not two kept in step
    CHECK(v.editorNodes == nodes);
    CHECK(v.inspectNodes == nodes);
    CHECK(v.editorPrimary == primary);
    CHECK(v.worldPanel == ui::WorldSelection{ui::WorldSelection::Kind::Node, primary});
    CHECK(v.inspectSubject.kind == Subject::Kind::Scene);
    CHECK(v.inspectSubject.ref == ui::SelectionRef{ui::SelectionRef::Kind::Node, primary});
}

} // namespace

TEST_CASE("A viewport pick, an outline pick, an undo and a redo each leave one selection, read the same by the World "
          "panel and Inspect",
          "[ui][inspect][selection]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(-2.0f, 0.0f, 0.0f));
    const std::string b = f.add("b", glm::vec3(2.0f, 0.0f, 0.0f));

    // The viewport pick: Application::serviceViewportPick hands the GPU's answer to the editor.
    f.editor.applyPick(f.engine, a, false, false);
    requireOne(f, {a}, a);

    // An edit, so the history has a selection to give back.
    f.editor.nudgeSelection(f.engine, glm::vec3(0.0f, 0.0f, 1.0f));
    requireOne(f, {a}, a);

    // The outline pick (Inspect): plain replaces.
    ui::selectFromOutline(f.store, {ui::SelectionRef::Kind::Node, b}, ui::PickModifier::Replace);
    requireOne(f, {b}, b);

    // Undo takes back the nudge and restores what was selected when it was made.
    REQUIRE(f.edits.execute(app::EditAction::Undo, f.engine));
    requireOne(f, {a}, a);

    // Redo makes it again, with the selection it had.
    REQUIRE(f.edits.execute(app::EditAction::Redo, f.engine));
    requireOne(f, {a}, a);

    // Shift in the outline adds; the primary is the last added, everywhere.
    ui::selectFromOutline(f.store, {ui::SelectionRef::Kind::Node, b}, ui::PickModifier::Add);
    requireOne(f, {a, b}, b);
    // Cmd toggles it off again.
    ui::selectFromOutline(f.store, {ui::SelectionRef::Kind::Node, b}, ui::PickModifier::Toggle);
    requireOne(f, {a}, a);
}

TEST_CASE("The World panel writes the one selection: a node selects it, an element becomes only the subject",
          "[ui][inspect][selection]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f));
    const std::string b = f.add("b", glm::vec3(3.0f, 0.0f, 0.0f));

    // A node row in the World panel's Overview selects it for the editor and Inspect too.
    ui::selectWorld(f.store, {ui::WorldSelection::Kind::Node, b});
    requireOne(f, {b}, b);

    // A field (an element of the flattened scene) is what the World panel inspects; the scene selection stays.
    ui::selectWorld(f.store, {ui::WorldSelection::Kind::Field, "wind"});
    Views v = look(f);
    CHECK(v.worldPanel == ui::WorldSelection{ui::WorldSelection::Kind::Field, "wind"});
    CHECK(v.inspectSubject.kind == Subject::Kind::Element);
    CHECK(v.inspectSubject.element == "field");
    CHECK(v.inspectSubject.id == "wind");
    CHECK(v.editorNodes == std::vector<std::string>{b});

    // A viewport pick then takes over: the subject follows the picked node in both readers.
    f.editor.applyPick(f.engine, a, false, false);
    requireOne(f, {a}, a);

    // A click on the sky clears it everywhere.
    ui::selectWorld(f.store, {ui::WorldSelection::Kind::Environment, ""});
    f.editor.applyPick(f.engine, {}, false, false);
    v = look(f);
    CHECK(v.editorNodes.empty());
    CHECK(v.worldPanel.kind == ui::WorldSelection::Kind::None);
    CHECK(v.inspectSubject.empty());

    // An opened asset is the subject without touching the selection, and survives a selection change's absence.
    f.editor.applyPick(f.engine, a, false, false);
    f.store.inspect({Subject::Kind::Asset, {}, "asset://project/models/tri.glb", {}});
    v = look(f);
    CHECK(v.inspectSubject.kind == Subject::Kind::Asset);
    CHECK(v.worldPanel == ui::WorldSelection{ui::WorldSelection::Kind::Node, a});
}

TEST_CASE("Another project clears the one selection in place: the editor's reference stays valid",
          "[ui][inspect][selection]") {
    Fixture f;
    const std::string a = f.add("a", glm::vec3(0.0f));
    f.editor.applyPick(f.engine, a, false, false);
    requireOne(f, {a}, a);
    const ui::Selection* before = &f.store.workspace.project.selection;
    (void)f.store.noteEngineGeneration(1);    // the generation the store starts with
    REQUIRE(f.store.noteEngineGeneration(2)); // another project
    CHECK(&f.store.workspace.project.selection == before);
    CHECK(f.editor.selection.empty());
    CHECK(f.store.workspace.project.subject.empty());
    CHECK_FALSE(f.store.syncSelection()); // the reset was seen; nothing more to catch up
}
