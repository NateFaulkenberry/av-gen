// Studio E2E: Substance 3D Painter for the art agent (ADR-3130), driven as a person does.
//
// The person points Settings > Claude > Agents at Substance 3D Painter (here a stand-in in the scratch home's
// Applications, which tools/studio-e2e/run.sh puts there), then asks Create to make the crate rusty in Painter. The fake
// Claude delegates to the art agent, whose painter.texture runs the stand-in Painter through its remote-scripting
// endpoint; the maps land in art/work/<asset>/maps/ under the shared names and the .spp in art/src/painter/.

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
constexpr const char* kRequest = "make the crate rusty in Painter";

fs::path home() {
    const char* h = std::getenv("HOME");
    return fs::path(h != nullptr ? h : "/nonexistent");
}

fs::path fakePainter() { return home() / "Applications" / "Fake Painter.app"; }

json savedSettings() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(fs::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    return json::parse(in, nullptr, false);
}

std::string savedPainterPath() {
    const json doc = savedSettings();
    if (doc.is_discarded() || !doc.contains("claude") || !doc["claude"].contains("agents")) {
        return "<absent>";
    }
    return doc["claude"]["agents"].value("painter", std::string("<absent>"));
}

fs::path mapsFolder(Driver& d) { return d.projectFile().parent_path() / "art" / "work" / "e2e_crate" / "maps"; }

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

// The model to texture: a small quad with UVs, the person's own, in the project.
StepResult writeModel(Driver& d) {
    const fs::path file = d.projectFile().parent_path() / "art" / "work" / "e2e_crate" / "e2e_crate.obj";
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file) << "o e2e_crate\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
                           "usemtl crate_mat\nf 1/1 2/2 3/3\nf 1/1 3/3 4/4\n";
    fs::remove_all(mapsFolder(d), ec); // a rerun starts clean
    fs::remove(d.projectFile().parent_path() / "art" / "src" / "painter" / "e2e_crate.spp", ec);
    return StepResult::done();
}

} // namespace

void addPainterTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.painter-texture-model", "regress",
          "Set Substance 3D Painter in Settings, ask to make the crate rusty: the maps land in art/work/<asset>/maps")
            .screen("Settings > Claude > Agents; Create > composer")
            .component("the Substance 3D Painter path field; the art agent's painter tools")
            .expect("typing the Painter path into Settings saves it; asking Create to make the crate rusty in Painter has the "
                    "art agent run painter.texture with a smart material, and art/work/e2e_crate/maps/ holds "
                    "e2e_crate_baseColor.png, _orm.png and _normal.png with a handoff.json, and art/src/painter/ the .spp")
            .tag("regress")
            .tag("real-input")
            .tag("art")
            .tag("last")
            .step("project", needProject, 20.0)
            .step("a Painter is installed",
                  [](Driver&) {
                      std::error_code ec;
                      return fs::exists(fakePainter() / "Contents" / "MacOS" / "Adobe Substance 3D Painter", ec)
                                 ? StepResult::done()
                                 : StepResult::skip("no stand-in Painter in the scratch home (tools/studio-e2e/run.sh puts it there)");
                  })
            .step("a model in the project", writeModel)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .step("scroll to the end", scrollSettingsToEnd, 15.0)
            .frames("settled", 4)
            .type("the Painter path", byId(kSettings, "##painter-path"), fakePainter().string())
            .key("Enter", "Enter")
            .waitFor("the path is saved", [](Driver&) { return savedPainterPath() == fakePainter().string(); },
                     "settings.json to name Painter", 10.0)
            .step("close Settings", closeSettings)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kThread, "##message"), kRequest)
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the maps are written",
                     [](Driver& d) {
                         std::error_code ec;
                         return fs::exists(mapsFolder(d) / "handoff.json", ec);
                     },
                     "art/work/e2e_crate/maps/handoff.json", 90.0)
            .check("the shared map names, the handoff, the .spp source",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path dir = mapsFolder(d);
                       for (const char* map : {"baseColor", "orm", "normal"}) {
                           std::error_code ec;
                           const fs::path f = dir / fmt::format("e2e_crate_{}.png", map);
                           if (!fs::is_regular_file(f, ec) || fs::file_size(f, ec) == 0) {
                               return "no " + f.filename().string();
                           }
                       }
                       std::ifstream in(dir / "handoff.json");
                       const json h = json::parse(in, nullptr, false);
                       if (h.is_discarded() || h.value("normal", "") != "opengl" || h.value("smartMaterial", "") != "Iron Rusty") {
                           return "handoff.json is not Painter's: " + (h.is_discarded() ? std::string("unreadable") : h.dump());
                       }
                       std::error_code ec;
                       if (!fs::is_regular_file(d.projectFile().parent_path() / "art" / "src" / "painter" / "e2e_crate.spp", ec)) {
                           return std::string("no art/src/painter/e2e_crate.spp");
                       }
                       return std::nullopt;
                   })
            .take());
}

} // namespace avgen::app::e2e
