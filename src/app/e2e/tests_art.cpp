// The art agent's applications in the real window (ADR-3091, ADR-3092). Every Studio here runs the fake `claude` and the
// stand-ins for blender-mcp and Houdini's hython (tools/studio-e2e/run.sh seeds their paths), under the real art sandbox.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "spatial/grid_field.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>

namespace avgen::app::e2e {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr const char* kThread = "###create.thread"; // Create's conversation and composer

std::string fakeLog(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The fake's record of one tool result, by its call id: {success, ...} or null.
json resultOf(Driver& d, const std::string& id) {
    std::istringstream lines(fakeLog(d));
    std::string line;
    json found;
    while (std::getline(lines, line)) {
        const json rec = json::parse(line, nullptr, false);
        if (rec.is_object() && rec.value("event", "") == "tool_result" && rec.value("id", "") == id) {
            found = rec;
        }
    }
    return found;
}

fs::path projectDir(Driver& d) { return d.projectFile().parent_path(); }

} // namespace

void addArtTests(std::vector<TestDef>& out) {
    // ADR-3092: a request that names no application. The art agent makes the shape in Houdini (an OBJ, as an Apprentice
    // licence allows), makes the GLB from it in Blender, and imports it: the model is in the project's assets.
    out.push_back(
        T("regress.art-houdini-chain", "regress", "A procedural request goes Houdini OBJ, Blender GLB, import")
            .screen("Create > composer")
            .component("the art agent's Houdini and Blender tools")
            .expect("typing the request and pressing Send runs houdini.run twice, the second building on the first's "
                    "scene (art/work/e2e_rocks/e2e_rocks.obj), then "
                    "blender.run from that OBJ (art/out/e2e_rocks.glb), then asset.import; the model is in "
                    "assets/models/, each application's source is in art/src/<app>/, the engine agent places it at "
                    "Houdini's 12 placements with scene.create_node (scatter), makes Houdini's dust volume the "
                    "fog's density with document.patch, and Studio logged no error")
            .tag("regress")
            .tag("art")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("a message", byId(kThread, "##message"), "Make a procedural rock pile for the stage")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the art agent's calls and the engine agent's placement answered",
                     [](Driver& d) { return !resultOf(d, "e2e_place_volume").is_null(); },
                     "houdini.run, blender.run, asset.import and scene.create_node to finish", 120.0)
            .check("Houdini made the OBJ, Blender the GLB, and the import landed",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* id : {"e2e_art_houdini_base", "e2e_art_houdini", "e2e_art_blender",
                                              "e2e_art_import", "e2e_place_scatter"}) {
                           const json r = resultOf(d, id);
                           if (!r.is_object() || r.value("isError", true)) {
                               return fmt::format("{} failed: {}", id, r.dump().substr(0, 600));
                           }
                       }
                       const fs::path p = projectDir(d);
                       if (!fs::is_regular_file(p / "art" / "work" / "e2e_rocks" / "e2e_rocks.obj")) {
                           return std::string("no art/work/e2e_rocks/e2e_rocks.obj from Houdini");
                       }
                       if (!fs::is_regular_file(p / "art" / "out" / "e2e_rocks.glb")) {
                           return std::string("no art/out/e2e_rocks.glb from Blender");
                       }
                       if (!fs::is_regular_file(p / "assets" / "models" / "e2e_rocks.glb")) {
                           return std::string("the GLB was not imported into assets/models/");
                       }
                       // ADR-3091 (amended): each application's editable source stays in art/src/<app>/.
                       for (const char* source : {"art/src/houdini/e2e_rocks.py", "art/src/houdini/e2e_rocks.hipnc",
                                                  "art/src/blender/e2e_rocks.blend"}) {
                           if (!fs::is_regular_file(p / source)) {
                               return fmt::format("no {}: the asset's source was not kept", source);
                           }
                       }
                       // ADR-3123: the engine agent placed the model at Houdini's twelve placements, one scatter.
                       const json placed = resultOf(d, "e2e_place_scatter");
                       const json result = placed.value("content", json::object()).value("result", json::object());
                       if (result.value("instances", 0) != 12) {
                           return fmt::format("the scatter did not place 12 rocks: {}", placed.dump().substr(0, 600));
                       }
                       // ADR-3145: Houdini's dust volume is the fog's density: its grid loaded the file's 512 values.
                       const json volume = resultOf(d, "e2e_place_volume");
                       if (!volume.is_object() || volume.value("isError", true)) {
                           return fmt::format("the volume was not placed: {}", volume.dump().substr(0, 600));
                       }
                       if (!fs::is_regular_file(p / "art" / "out" / "e2e_dust.density.f32")) {
                           return std::string("no art/out/e2e_dust.density.f32 from Houdini");
                       }
                       const scene::Composition* comp = d.engine() != nullptr ? d.engine()->composition() : nullptr;
                       bool loaded = false;
                       if (comp != nullptr) {
                           for (const spatial::GridField& g : comp->grids()) {
                               loaded = loaded || (g.name == "e2e_dust" && g.initial.size() == 512 &&
                                                   g.initial[g.index(4, 4, 4)] == 1.0f);
                           }
                       }
                       if (!loaded) {
                           return std::string("the dust grid did not load art/out/e2e_dust.density.f32");
                       }
                       return std::nullopt;
                   })
            .check("no error logged", noErrorsLogged)
            .take());
}

} // namespace avgen::app::e2e
