// Studio E2E: Inspect > Assets (spec category L). The scope switch, the search field, a click on an asset opening its
// detail in the Inspector, and Refresh. (the tab listing the project's own files is regress.inspect-assets-
// this-project, a known defect until ui/114-open-grant merges.)

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>

#include <cctype>
#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {

namespace {

constexpr const char* kAssets = "###inspect.assets";

int assetRows(Driver& d) {
    int n = 0;
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) && it.label.find("##") != std::string::npos &&
            it.label.rfind("##", 0) != 0 && it.label != it.window && it.reachable()) { // not the panel's own item
            ++n;
        }
    }
    return n;
}

StepResult showAssets(Driver& d) {
    if (d.present(in(kAssets, "Refresh"))) {
        return StepResult::done();
    }
    return clickDockTab(d, "Assets", "###inspect.assets");
}

bool referenceRowShown(Driver& d, const std::string& name) {
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) && it.reachable() &&
            it.label.rfind(name + "##ref-", 0) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

void addAssetTests(std::vector<TestDef>& out) {
    out.push_back(
        T("assets.references-listed", "assets", "A file in the project's references folder is listed in the Assets tab")
            .screen("Inspect > Assets")
            .component("References group")
            .expect("a file put into the project's references/ folder shows as a row in the Assets tab, a click on the row "
                    "leaves the tab as it was, and the row is gone once the file is")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show Assets", showAssets)
            .step("attach a file", [](Driver& d) {
                const std::filesystem::path dir = d.projectFile().parent_path() / "references";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                std::ofstream(dir / "e2e-reference.txt") << "a reference";
                return std::filesystem::exists(dir / "e2e-reference.txt") ? StepResult::done()
                                                                          : StepResult::fail("could not write the reference");
            })
            .step("the row, scrolled to",
                  [](Driver& d) {
                      return scrollDownUntil(d, kAssets, [](Driver& x) { return referenceRowShown(x, "e2e-reference.txt"); });
                  },
                  15.0)
            .step("click it", [](Driver& d) {
                for (const Item& it : d.items().items()) {
                    if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) && it.reachable() &&
                        it.label.rfind("e2e-reference.txt##ref-", 0) == 0) {
                        return d.click(byId(kAssets, it.label));
                    }
                }
                return StepResult::fail("the row went away");
            })
            .step("remove the file", [](Driver& d) {
                std::error_code ec;
                std::filesystem::remove(d.projectFile().parent_path() / "references" / "e2e-reference.txt", ec);
                return StepResult::done();
            })
            .waitFor("the row goes", [](Driver& d) { return !referenceRowShown(d, "e2e-reference.txt"); },
                     "the row to go with its file", 15.0)
            .cleanup("remove the file", [](Driver& d) {
                std::error_code ec;
                std::filesystem::remove(d.projectFile().parent_path() / "references" / "e2e-reference.txt", ec);
                return StepResult::done();
            })
            .take());

    out.push_back(
        T("assets.search-and-open", "assets", "The Assets tab lists the project's assets; search narrows them; a click opens the detail")
            .screen("Inspect > Assets")
            .component("search, asset rows, Inspector detail")
            .expect("the project's own files are listed; typing grass narrows the list to rows naming grass; a click on one makes it "
                    "the Inspector's subject; clearing the search brings the rows back")
            .tag("smoke")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show Assets", showAssets)
            .waitFor("rows", [](Driver& d) { return assetRows(d) > 0; }, "asset rows", 15.0)
            .step("count", [](Driver& d) {
                d.setNum("all", assetRows(d));
                return StepResult::done(fmt::format("{} rows shown", assetRows(d)));
            })
            .type("search grass", byId(kAssets, "##asset-search"), "grass")
            .waitFor("narrowed",
                     [](Driver& d) {
                         const int n = assetRows(d);
                         if (n == 0) {
                             return false;
                         }
                         for (const Item& it : d.items().items()) {
                             if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) &&
                                 it.label.find("##") != std::string::npos && it.label.rfind("##", 0) != 0 &&
                                 it.label != it.window && it.reachable()) {
                                 std::string lower = it.label;
                                 for (char& ch : lower) {
                                     ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                                 }
                                 if (lower.find("grass") == std::string::npos) {
                                     return false;
                                 }
                             }
                         }
                         return true;
                     },
                     "only rows naming grass", 10.0)
            .capture("assets-search")
            .step("click the first", [](Driver& d) {
                for (const Item& it : d.items().items()) {
                    if (ui::e2e::windowMatches(it.window, it.rootWindow, kAssets) && it.label.find("grass") != std::string::npos &&
                        it.reachable()) {
                        d.vars["asset"] = it.label;
                        return d.click(byId(kAssets, it.label));
                    }
                }
                return StepResult::fail("no grass row to click");
            })
            .frames("the Inspector follows", 4)
            .check("the asset is the subject", [](Driver& d) -> std::optional<std::string> {
                const auto& s = d.store().workspace.project.subject;
                if (s.kind != ui::studio::InspectedSubject::Kind::Asset) {
                    return fmt::format("clicking \"{}\" did not open its detail", d.vars["asset"]);
                }
                return std::nullopt;
            })
            .type("clear the search", byId(kAssets, "##asset-search"), "")
            .waitFor("rows back", [](Driver& d) { return assetRows(d) >= static_cast<int>(d.num("all")); },
                     "the full list again", 10.0)
            .click("Refresh", exactly(kAssets, "Refresh"))
            .waitFor("rows after Refresh", [](Driver& d) { return assetRows(d) > 0; }, "the list after Refresh", 15.0)
            .check("no error logged", noErrorsLogged)
            .take());

    // ADR-2790: a file the project uses from outside its folder is listed on Overview with Import; Import all copies it
    // in (the original stays) and the section goes. The fixture names one outside stem (tools/studio-e2e/run.sh).
    out.push_back(
        T("assets.import-outside", "assets", "Overview's Import all copies a file kept outside the project into it")
            .screen("Overview")
            .component("Outside this project, Import all")
            .expect("the section lists the outside stem; Import all copies it into the project's audio folder, leaves the "
                    "original, marks the project unsaved and the section disappears")
            .tag("smoke")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("the section", [](Driver& d) { return d.present(exactly("###studio-overview", "Import all")); },
                     "an Import all button (the fixture keeps a stem outside the project)", 20.0)
            .capture("assets-import-outside")
            .click("Import all", exactly("###studio-overview", "Import all"))
            .waitFor("the section goes", [](Driver& d) { return !d.present(exactly("###studio-overview", "Import all")); },
                     "Import all gone once nothing is outside", 20.0)
            .check("copied, original kept, unsaved", [](Driver& d) -> std::optional<std::string> {
                const auto folder = d.projectFile().parent_path();
                if (!std::filesystem::exists(folder / "audio" / "E2E-outside.wav")) {
                    return std::string("no copy in the project's audio folder");
                }
                if (!std::filesystem::exists(folder.parent_path() / "project" / "home" / "Desktop" / "E2E-outside.wav")) {
                    return std::string("the original is gone: Import must copy, not move");
                }
                std::string error;
                const nlohmann::json report = d.callTool("project.refresh_assets", nlohmann::json::object(), &error);
                if (report.value("externalCount", 1) != 0) {
                    return std::string("the project still names files outside it");
                }
                if (!d.store().session.revisions.dirty) {
                    return std::string("the import did not mark the project unsaved");
                }
                return std::nullopt;
            })
            .check("no error logged", noErrorsLogged)
            .take());
}

} // namespace avgen::app::e2e
