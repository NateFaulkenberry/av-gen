// Studio E2E: Substance 3D Designer for the art agent (ADR-3093), driven as a person does.
//
// The person points Settings > Claude > Agents at Substance 3D Designer (here a stand-in in the scratch home's
// Applications, which tools/studio-e2e/run.sh puts there), then asks Create for a floor texture in plain words. The fake
// Claude delegates to the art agent, whose designer tools render the project's material on the art lane, in the real
// sandbox; the maps land in art/materials/<name>/ under the shared names and the delegation row lists them.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr const char* kThread = "###create.thread";
constexpr const char* kRequest = "give the floor a wet cobblestone texture";

fs::path home() {
    const char* h = std::getenv("HOME");
    return fs::path(h != nullptr ? h : "/nonexistent");
}

fs::path fakeDesigner() { return home() / "Applications" / "Fake Designer.app"; }

json savedSettings() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(fs::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    return json::parse(in, nullptr, false);
}

std::string savedDesignerPath() {
    const json doc = savedSettings();
    if (doc.is_discarded() || !doc.contains("claude") || !doc["claude"].contains("agents")) {
        return "<absent>";
    }
    return doc["claude"]["agents"].value("designer", std::string("<absent>"));
}

std::string savedMaterialLibrary() {
    const json doc = savedSettings();
    if (doc.is_discarded() || !doc.contains("claude") || !doc["claude"].contains("agents")) {
        return "<absent>";
    }
    return doc["claude"]["agents"].value("materialLibrary", std::string("<absent>"));
}

fs::path libraryFolder() { return home() / "Substance Library"; }

// The person's own library: files they downloaded, in folders. Dummy bytes: only the listing is under test.
StepResult writeLibrary(Driver&) {
    std::error_code ec;
    fs::remove_all(libraryFolder(), ec);
    for (const char* f : {"Forest/moss_dark.sbsar", "Forest/leaf_litter.sbsar", "Stone/mossy_rock.sbsar"}) {
        fs::create_directories((libraryFolder() / f).parent_path(), ec);
        std::ofstream(libraryFolder() / f) << "{}";
    }
    fs::create_directories(libraryFolder() / "Forest" / ".alg_meta", ec); // hidden: not counted
    std::ofstream(libraryFolder() / "Forest" / ".alg_meta" / "moss_dark.sbsar") << "{}";
    return StepResult::done();
}

fs::path materialsFolder(Driver& d) { return d.projectFile().parent_path() / "art" / "materials" / "wet_cobble"; }

StepResult closeSettings(Driver& d) {
    ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (!d.windowOpen(kSettings) || w == nullptr) {
        return StepResult::done();
    }
    const ImGuiStyle& st = ImGui::GetStyle();
    const float size = ImGui::GetFontSize();
    return d.clickAt(w->Pos.x + w->Size.x - st.FramePadding.x - size * 0.5f, w->Pos.y + st.FramePadding.y + size * 0.5f);
}

StepResult scrollSettingsToEnd(Driver& d) {
    ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (w == nullptr) {
        return StepResult::fail("Settings has no window");
    }
    return d.scroll(w->Pos.x + w->Size.x * 0.7f, w->Pos.y + w->Size.y * 0.6f, -40.0f, 8);
}

// The project's own material: the stand-in's format (a stone with every map AV Gen reads, a colour and a preset).
StepResult writeMaterial(Driver& d) {
    const fs::path file = d.projectFile().parent_path() / "art" / "src" / "designer" / "e2e_cobble.sbsar";
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const json material{
        {"graphs", json::array({{{"url", "pkg://cobble"},
                                 {"inputs", json::array({{{"id", "color"}, {"type", "FLOAT3"}}})},
                                 {"outputs", json::array({{{"id", "basecolor"}, {"usage", "baseColor"}},
                                                          {{"id", "normal"}, {"usage", "normal"}},
                                                          {{"id", "roughness"}, {"usage", "roughness"}},
                                                          {{"id", "ambientocclusion"}, {"usage", "ambientOcclusion"}},
                                                          {{"id", "height"}, {"usage", "height"}}})},
                                 {"presets", json::array({"Wet Stone"})}}})},
        {"normal", "directx"}};
    std::ofstream(file) << material.dump();
    fs::remove_all(materialsFolder(d), ec); // a rerun starts clean
    return StepResult::done();
}

} // namespace

void addDesignerLibraryTests(std::vector<TestDef>& out);

void addDesignerTests(std::vector<TestDef>& out) {
    addDesignerLibraryTests(out);
    out.push_back(
        T("regress.designer-floor-texture", "regress",
          "Set Substance 3D Designer in Settings, ask for a floor texture: the maps land in art/materials")
            .screen("Settings > Claude > Agents; Create > composer")
            .component("the Substance 3D Designer path field; the art agent's designer tools")
            .expect("typing the Designer path into Settings saves it; asking Create for a wet cobblestone floor texture "
                    "has the art agent render the project's material, and art/materials/wet_cobble/ holds "
                    "wet_cobble_baseColor.png, _orm.png, _normal.png and _height.png with a handoff.json")
            .tag("regress")
            .tag("real-input")
            .tag("art")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("a Designer is installed",
                  [](Driver&) {
                      std::error_code ec;
                      return fs::exists(fakeDesigner() / "Contents" / "MacOS" / "sbsrender", ec)
                                 ? StepResult::done()
                                 : StepResult::skip("no stand-in Designer in the scratch home (tools/studio-e2e/run.sh puts it there)");
                  })
            .step("a material in the project", writeMaterial)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to the end", scrollSettingsToEnd, 15.0)
            .frames("settled", 4)
            .type("the Designer path", byId(kSettings, "##designer-path"), fakeDesigner().string())
            .key("Enter", "Enter")
            .waitFor("the path is saved", [](Driver&) { return savedDesignerPath() == fakeDesigner().string(); },
                     "settings.json to name the Designer", 10.0)
            .step("close Settings", closeSettings)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kThread, "##message"), kRequest)
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the maps are written",
                     [](Driver& d) {
                         std::error_code ec;
                         return fs::exists(materialsFolder(d) / "handoff.json", ec);
                     },
                     "art/materials/wet_cobble/handoff.json", 90.0)
            .check("the shared map names, a readable handoff",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path dir = materialsFolder(d);
                       for (const char* map : {"baseColor", "orm", "normal", "height"}) {
                           std::error_code ec;
                           const fs::path f = dir / fmt::format("wet_cobble_{}.png", map);
                           if (!fs::is_regular_file(f, ec) || fs::file_size(f, ec) == 0) {
                               return "no " + f.filename().string();
                           }
                       }
                       std::ifstream in(dir / "handoff.json");
                       const json h = json::parse(in, nullptr, false);
                       if (h.is_discarded() || h.value("normal", "") != "opengl" ||
                           h.value("material", "") != "art/src/designer/e2e_cobble.sbsar") {
                           return "handoff.json is not the render's: " + (h.is_discarded() ? std::string("unreadable") : h.dump());
                       }
                       return std::nullopt;
                   })
            .take());
}

void addDesignerLibraryTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.settings-material-library", "regress",
          "Settings > Claude > Agents > Material library: type a folder, choose one, see how many materials it holds")
            .screen("Settings > Claude > Agents")
            .component("the Material library field and its Choose... button")
            .expect("typing a folder that is not there saves it and says Folder not found; Choose... with the library folder "
                    "saves it and says 3 materials (hidden folders not counted); a path that is not a full path is refused "
                    "and not saved; an empty field clears the setting")
            .tag("regress")
            .tag("real-input")
            .tag("art")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("a library of materials", writeLibrary)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to the end", scrollSettingsToEnd, 15.0)
            .frames("settled", 4)
            .type("a folder that is not there", byId(kSettings, "##material-library"), (home() / "No Such Library").string())
            .key("Enter", "Enter")
            .waitFor("it is saved", [](Driver&) { return savedMaterialLibrary() == (home() / "No Such Library").string(); },
                     "settings.json to name the folder", 10.0)
            .waitFor("it says so", [](Driver& d) { return d.present(exactly(kSettings, "Folder not found")); },
                     "Folder not found", 5.0)
            .type("a relative path", byId(kSettings, "##material-library"), "Substance Library")
            .key("Enter", "Enter")
            .frames("refused", 6)
            .check("the relative path was not saved",
                   [](Driver&) -> std::optional<std::string> {
                       return savedMaterialLibrary() == (home() / "No Such Library").string()
                                  ? std::nullopt
                                  : std::optional<std::string>("settings.json now says " + savedMaterialLibrary());
                   })
            .step("the picker's answer: the library",
                  [](Driver& d) {
                      d.answerNextDialog(libraryFolder().string());
                      return StepResult::done();
                  })
            .click("Choose...", exactly(kSettings, "Choose..."))
            .waitFor("the library is saved", [](Driver&) { return savedMaterialLibrary() == libraryFolder().string(); },
                     "settings.json to name the library", 10.0)
            .waitFor("it counts the materials", [](Driver& d) { return d.present(exactly(kSettings, "3 materials")); },
                     "3 materials", 5.0)
            .type("an empty field", byId(kSettings, "##material-library"), "")
            .key("Enter", "Enter")
            .waitFor("the setting is cleared", [](Driver&) { return savedMaterialLibrary().empty(); },
                     "settings.json to hold no library", 10.0)
            .step("close Settings", closeSettings)
            .take());
}

} // namespace avgen::app::e2e
