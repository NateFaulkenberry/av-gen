// Studio E2E: what the person has approved, in Overview, and the reviewer's row in Settings (ADR-3371). Real input: the
// Remove button and the row's switch are clicked; what happened is read from the engine and the settings file.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {

namespace {

constexpr const char* kOverview = "###studio-overview";

Query removeQuery(const std::string& id) { return byId(kOverview, "Remove##approved-" + id); }
Query anywhere(Query q) {
    q.reachableOnly = false;
    return q;
}

std::size_t heldCount(Driver& d) {
    const nlohmann::json state = d.callTool("project.get_state", nlohmann::json::object());
    return state.is_object() && state.contains("approved") ? state.at("approved").size() : 999;
}

// "" or why the approval was refused.
std::string approve(Driver& d, const std::string& thing, const std::string& words) {
    std::string err;
    (void)d.callAssistantTool("project.approve", {{"thing", thing}, {"words", words}}, &err);
    return err;
}

// Scroll the page until the entry's Remove can be reached.
StepResult reach(Driver& d, const std::string& id) {
    const Item* button = d.items().find(anywhere(removeQuery(id)));
    if (button == nullptr) {
        return StepResult::fail("no Remove for " + id);
    }
    if (button->reachable()) {
        return StepResult::done();
    }
    return d.scroll(d.windowWidth() * 0.5f, d.windowHeight() * 0.5f, button->rect.y0 > d.windowHeight() * 0.5f ? -2.0f : 2.0f);
}

nlohmann::json savedReviewer() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(std::filesystem::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (!doc.is_object() || !doc.contains("claude") || !doc["claude"].contains("agents") ||
        !doc["claude"]["agents"].contains("reviewer")) {
        return nullptr;
    }
    return doc["claude"]["agents"]["reviewer"];
}

// The clean-up settings as the file has them; null while it has none.
nlohmann::json savedStudio() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(std::filesystem::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    return doc.is_object() && doc.contains("studio") ? doc["studio"] : nlohmann::json();
}
// Presses the slider at a part of its width.
StepResult pressKeep(Driver& d, float along) {
    const Item* i = d.items().find(anywhere(byId(kSettings, "##cleanup-keep")));
    return i == nullptr ? StepResult::fail("there is no slider")
                        : d.clickAt(i->rect.x0 + (i->rect.x1 - i->rect.x0) * along, (i->rect.y0 + i->rect.y1) * 0.5f);
}
bool savedKeep(const char* word) {
    const auto s = savedStudio();
    return s.is_object() && s.value("cleanupKeep", std::string{}) == word;
}
bool savedCleanup(bool on) {
    const auto s = savedStudio();
    return s.is_object() && s.value("cleanup", !on) == on;
}

} // namespace

// Closes Settings with its title bar's close button: Cmd+, after a click in the page brings it forward and leaves it open,
// over every test after this one.
StepResult closeSettingsWithButton(Driver& d) {
    ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
    if (!d.windowOpen(kSettings) || w == nullptr) {
        return StepResult::done();
    }
    const ImGuiStyle& st = ImGui::GetStyle();
    const float size = ImGui::GetFontSize();
    return d.clickAt(w->Pos.x + w->Size.x - st.FramePadding.x - size * 0.5f, w->Pos.y + st.FramePadding.y + size * 0.5f);
}

void addApprovedTests(std::vector<TestDef>& out) {
    out.push_back(
        T("approved.list-and-remove", "direction", "Overview lists what was approved; Remove takes one away")
            .screen("Overview")
            .component("Approved list")
            .expect("no Approved section with nothing approved; each approval is listed with an enabled Remove; one click removes "
                    "that one alone and marks the project edited")
            .tag("smoke")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("Overview is read", [](Driver& d) { return d.items().find(anywhere(byId(kOverview, "##direction-world"))) != nullptr; },
                     "the creative direction", 10.0)
            .check("nothing approved, nothing shown",
                   [](Driver& d) -> std::optional<std::string> {
                       if (heldCount(d) != 0) {
                           return std::string("the test's project already has approvals");
                       }
                       return d.items().find(anywhere(removeQuery("a1"))) == nullptr ? std::nullopt
                                                                                    : std::optional<std::string>("a Remove is drawn");
                   })
            .step("the person approves two things",
                  [](Driver& d) {
                      std::string err = approve(d, "the glass dome", "I love the dome, leave it exactly like that");
                      err += approve(d, "the water in the garden", "the water is right now");
                      return err.empty() ? StepResult::done() : StepResult::fail("an approval was refused: " + err);
                  })
            .waitFor("both are listed",
                     [](Driver& d) {
                         return d.items().find(anywhere(removeQuery("a1"))) != nullptr &&
                                d.items().find(anywhere(removeQuery("a2"))) != nullptr;
                     },
                     "two entries with Remove", 8.0)
            .step("reach the first (scroll)", [](Driver& d) { return reach(d, "a1"); })
            .step("reach the first (scroll)", [](Driver& d) { return reach(d, "a1"); })
            .step("reach the first (scroll)", [](Driver& d) { return reach(d, "a1"); })
            .check("Remove is enabled",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* b = d.find(removeQuery("a1"));
                       return b != nullptr && !b->disabled ? std::nullopt : std::optional<std::string>("Remove is not there or is disabled");
                   })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .capture("approved-list")
            .click("Remove the dome", removeQuery("a1"))
            .waitFor("one is left", [](Driver& d) { return heldCount(d) == 1; }, "the engine to drop it", 5.0)
            .waitFor("the row goes", [](Driver& d) { return d.items().find(anywhere(removeQuery("a1"))) == nullptr; }, "the row to go", 5.0)
            .check("the other stays",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.items().find(anywhere(removeQuery("a2"))) != nullptr ? std::nullopt
                                                                                    : std::optional<std::string>("the other entry went too");
                   })
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("approved.smallest-window", "direction", "The Approved list at the smallest window: long words wrap, Remove is in reach")
            .screen("Overview")
            .component("Approved list")
            .expect("at 1280x800 an entry with long words wraps inside the page and its Remove is inside the window")
            .tag("visual")
            .step("project", needProject, 20.0)
            .step("window 1280x800", [](Driver& d) { return d.resizeWindow(1280, 800); })
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .step("an approval with long words",
                  [](Driver& d) {
                      std::string words;
                      for (int i = 0; i < 36; ++i) {
                          words += "this is just how I want it ";
                      }
                      const std::string err = approve(d, "the long glass bridge over the water", words);
                      return err.empty() ? StepResult::done() : StepResult::fail(err);
                  })
            .step("find its id",
                  [](Driver& d) {
                      const nlohmann::json state = d.callTool("project.get_state", nlohmann::json::object());
                      d.vars["id"] = state.at("approved").back().at("id").get<std::string>();
                      return StepResult::done();
                  })
            .waitFor("listed", [](Driver& d) { return d.items().find(anywhere(removeQuery(d.vars["id"]))) != nullptr; }, "the entry", 8.0)
            .step("reach it (scroll)", [](Driver& d) { return reach(d, d.vars["id"]); })
            .step("reach it (scroll)", [](Driver& d) { return reach(d, d.vars["id"]); })
            .step("reach it (scroll)", [](Driver& d) { return reach(d, d.vars["id"]); })
            .step("reach it (scroll)", [](Driver& d) { return reach(d, d.vars["id"]); })
            .check("Remove is inside the window",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* b = d.find(removeQuery(d.vars["id"]));
                       if (b == nullptr) {
                           return std::string("Remove cannot be reached");
                       }
                       return b->rect.x0 >= 0.0f && b->rect.x1 <= d.windowWidth()
                                  ? std::nullopt
                                  : std::optional<std::string>(fmt::format("Remove spans {:.0f}-{:.0f}", b->rect.x0, b->rect.x1));
                   })
            .capture("approved-smallest-window")
            .step("click Remove", [](Driver& d) { return d.click(removeQuery(d.vars["id"])); })
            .waitFor("removed", [](Driver& d) { return d.items().find(anywhere(removeQuery(d.vars["id"]))) == nullptr; }, "it to go", 5.0)
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("approved.reviewer-switch", "direction", "Settings > Claude > Agents: the Reviewer row switches the reviewer off and on")
            .screen("Settings")
            .component("Agents table")
            .expect("the third agent's row, Reviewer, is on; a click writes it off to the settings file, another writes it on")
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Claude", exactly(kSettings, "Claude"))
            .frames("the page", 6)
            .click("switch it off", withIndex(byId(kSettings, "##on"), 2))
            .waitFor("written off",
                     [](Driver&) {
                         const auto r = savedReviewer();
                         return r.is_object() && !r.value("enabled", true);
                     },
                     "settings.json to have it off", 10.0)
            .click("switch it on", withIndex(byId(kSettings, "##on"), 2))
            .waitFor("written on",
                     [](Driver&) {
                         const auto r = savedReviewer();
                         return r.is_object() && r.value("enabled", false);
                     },
                     "settings.json to have it on", 10.0)
            .step("close Settings", closeSettingsWithButton)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("settings.cleanup", "settings", "Settings: the clean-up switch and slider are written to the settings file; the slider is dead while it is off")
            .home()
            .tag("cleanup")
            .screen("Settings")
            .component("Clean-up")
            .expect("Least and More are written as chosen; off is written, the slider then changes nothing; on is written")
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .frames("the page", 6)
            .step("slide to Least", [](Driver& d) { return pressKeep(d, 0.04f); })
            .waitFor("written as least", [](Driver&) { return savedKeep("least"); }, "settings.json to have least", 10.0)
            .step("slide to More", [](Driver& d) { return pressKeep(d, 0.96f); })
            .waitFor("written as more", [](Driver&) { return savedKeep("more"); }, "settings.json to have more", 10.0)
            .click("switch it off", byId(kSettings, "Clean up projects automatically"))
            .waitFor("written off", [](Driver&) { return savedCleanup(false); }, "settings.json to have it off", 10.0)
            .step("press the slider while it is off", [](Driver& d) { return pressKeep(d, 0.04f); })
            .frames("a moment", 30)
            .capture("settings-cleanup-off")
            .click("switch it on", byId(kSettings, "Clean up projects automatically"))
            .waitFor("written on", [](Driver&) { return savedCleanup(true); }, "settings.json to have it on", 10.0)
            .check("the slider is where it was",
                   [](Driver&) { return savedKeep("more") ? std::nullopt : std::optional<std::string>("it moved while off"); })
            .step("back to Balanced", [](Driver& d) { return pressKeep(d, 0.5f); })
            .waitFor("written as balanced", [](Driver&) { return savedKeep("balanced"); }, "settings.json to have balanced", 10.0)
            .step("close Settings", closeSettingsWithButton)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .check("no error logged", noErrorsLogged)
            .take());
}

} // namespace avgen::app::e2e
