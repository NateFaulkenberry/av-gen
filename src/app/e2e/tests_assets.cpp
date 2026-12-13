// Studio E2E: Inspect > Assets (spec category L). The scope switch, the search field, a click on an asset opening its
// detail in the Inspector, and Refresh. ("This project" listing the project's own files is regress.inspect-assets-
// this-project, a known defect until ui/114-open-grant merges.)

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>

#include <cctype>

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
    if (d.present(in(kAssets, "All visible"))) {
        return StepResult::done();
    }
    return clickDockTab(d, "Assets", "###inspect.assets");
}

} // namespace

void addAssetTests(std::vector<TestDef>& out) {
    out.push_back(
        T("assets.search-and-open", "assets", "All visible lists assets; search narrows them; a click opens the detail")
            .screen("Inspect > Assets")
            .component("scope, search, asset rows, Inspector detail")
            .expect("All visible lists rows; typing grass narrows the list to rows naming grass; a click on one makes it "
                    "the Inspector's subject; clearing the search brings the rows back")
            .tag("smoke")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show Assets", showAssets)
            .click("All visible", in(kAssets, "All visible"))
            .waitFor("rows", [](Driver& d) { return assetRows(d) > 0; }, "asset rows under All visible", 15.0)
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
}

} // namespace avgen::app::e2e
