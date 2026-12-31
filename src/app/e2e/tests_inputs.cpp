// Studio E2E: inputs (spec category H) through the Edit Inspector: find a parameter with the Inspector's search, move
// its slider with the pointer, and check that the ENGINE's value moved (parameter.get), that the project is edited,
// and that Undo puts the engine back. A slider that redraws but does not reach the engine fails here.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kInspector = "###inspect.inspector";
constexpr const char* kPath = "camera/fov";

std::string engineValue(Driver& d) {
    std::string err;
    const auto v = d.callTool("parameter.get", {{"paths", nlohmann::json::array({kPath})}}, &err);
    return err.empty() ? v.dump() : "error: " + err;
}

const Item* slider(Driver& d) {
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kInspector) && it.label == "##v" && it.reachable() &&
            !it.disabled) {
            return &it;
        }
    }
    return nullptr;
}

StepResult clickSliderAt(Driver& d, float fraction) {
    if (d.phase() == 0) {
        const Item* s = slider(d);
        if (s == nullptr) {
            return StepResult::fail(fmt::format("the Inspector shows no value control for {}", kPath));
        }
        d.setNum("sx", s->rect.x0 + (s->rect.x1 - s->rect.x0) * fraction);
        d.setNum("sy", (s->rect.y0 + s->rect.y1) * 0.5f);
        d.setPhase(1);
        return StepResult::running();
    }
    d.setPhase(d.phase() - 1);
    StepResult r = d.clickAt(static_cast<float>(d.num("sx")), static_cast<float>(d.num("sy")));
    d.setPhase(d.phase() + 1);
    return r;
}

constexpr const char* kWords = "E2E Words";

// overlay.list's entry of the test's words.
nlohmann::json words(Driver& d) {
    std::string err;
    const nlohmann::json all = d.callTool("overlay.list", nlohmann::json::object(), &err);
    for (const auto& layer : err.empty() ? all.value("layers", nlohmann::json::array()) : nlohmann::json::array()) {
        if (layer.value("name", "") == kWords) {
            return layer;
        }
    }
    return nlohmann::json::object();
}

// The Composition panel's font box. A combo reports no label, so it is found by its ID beside the words' name field.
const Item* fontBox(Driver& d) {
    const int layer = static_cast<int>(words(d).value("id", 0));
    for (const Item& it : d.items().items()) {
        const ImGuiID seed = ImHashData(&layer, sizeof layer, it.windowId);
        if (it.label == "##name" && it.id == ImHashStr("##name", 0, seed)) {
            const Item* box = d.items().findId(ImHashStr("##font", 0, seed));
            return box != nullptr && box->reachable() ? box : nullptr;
        }
    }
    return nullptr;
}

} // namespace

void addInputTests(std::vector<TestDef>& out) {
    out.push_back(
        T("inputs.inspector-slider-reaches-engine", "inputs", "An Inspector slider moved with the pointer changes the engine")
            .screen("Inspect > Inspector")
            .component("Inspector search, value slider, Undo")
            .expect("searching camera/fov shows its slider; a click near its right end raises the engine's value; "
                    "the project is edited; Cmd+Z restores the engine's value")
            .tag("smoke")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("settle", 10)
            .step("select the environment (an earlier test may have left an asset open)",
                  [](Driver& d) { return d.click([] {
                      Query q;
                      q.window = "###inspect.outline";
                      q.label = "Environment##env";
                      q.fullLabel = true;
                      q.exact = false;
                      return q;
                  }()); })
            .frames("the inspector follows", 5)
            .step("the engine's value before", [](Driver& d) {
                d.vars["before"] = engineValue(d);
                return StepResult::done(d.vars["before"]);
            })
            .type("search", byId(kInspector, "##inspector.search"), kPath)
            .waitFor("its slider", [](Driver& d) { return slider(d) != nullptr; }, "a value control for " + std::string(kPath),
                     10.0)
            .capture("inputs-inspector-search")
            .step("click near the slider's right end", [](Driver& d) { return clickSliderAt(d, 0.85f); })
            .waitFor("the engine moved", [](Driver& d) { return engineValue(d) != d.vars["before"]; },
                     "parameter.get camera/fov to change", 5.0)
            .check("edited", [](Driver& d) -> std::optional<std::string> {
                if (!d.store().session.dirty()) {
                    return std::string("the slider changed the engine but the project does not say it is edited");
                }
                return std::nullopt;
            })
            .step("leave the field", [](Driver& d) { return d.moveTo(d.windowWidth() * 0.5f, 8.0f); })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("Undo restored the engine", [](Driver& d) { return engineValue(d) == d.vars["before"]; },
                     "parameter.get camera/fov to return to its value before", 5.0)
            .type("clear the search", byId(kInspector, "##inspector.search"), "")
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("inputs.font-list-system", "inputs", "The Mac's own font is picked from the font list of the Composition panel")
            .screen("Advanced > Composition")
            .component("the font box and its list")
            .expect("words set in Helvetica are selected in the panel; its font list has System; a click on it sets the words in the "
                    "Mac's own font, and nothing says a font is missing")
            .step("project", needProject, 20.0)
            .step("words over the picture",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("overlay.text", {{"name", kWords}, {"text", "Low Tide"}, {"font", "Helvetica"}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("overlay.text refused: " + err);
                  })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .frames("the panels are drawn", 10)
            .step("the Composition tab", [](Driver& d) { return clickDockTab(d, "Composition", "Composition"); })
            .frames("settle", 10)
            .click("the words in the list", in("Composition", kWords))
            .frames("their settings", 5)
            .click("fold Transform", exactly("Composition", "Transform"))
            .click("fold Timing", exactly("Composition", "Timing"))
            .waitFor("the font box", [](Driver& d) { return fontBox(d) != nullptr; }, "the font box in sight", 5.0)
            .step("open the list",
                  [](Driver& d) {
                      if (d.phase() == 0) {
                          const Item* box = fontBox(d);
                          if (box == nullptr) {
                              return StepResult::running("no font box");
                          }
                          d.setNum("_fontX", box->centre().x);
                          d.setNum("_fontY", box->centre().y);
                      }
                      return d.clickAt(static_cast<float>(d.num("_fontX")), static_cast<float>(d.num("_fontY")));
                  })
            .frames("the list", 5)
            .capture("composition-font-list")
            .click("System", exactly("##Combo", "System"))
            .waitFor("the words are set in it",
                     [](Driver& d) {
                         const auto font = words(d).value("font", nlohmann::json::object());
                         return font.dump().find("System") != std::string::npos && !font.value("substituted", true);
                     },
                     "overlay.list to say System, and not a substitute", 5.0)
            .capture("composition-font-system")
            .check("no error logged", noErrorsLogged)
            .cleanup("take the words out",
                     [](Driver& d) {
                         std::string err;
                         (void)d.callTool("overlay.remove", {{"name", kWords}}, &err);
                         return StepResult::done(err);
                     })
            .take());
}

} // namespace avgen::app::e2e
