// Studio E2E: inputs (spec category H) through the Edit Inspector: find a parameter with the Inspector's search, move
// its slider with the pointer, and check that the ENGINE's value moved (parameter.get), that the project is edited,
// and that Undo puts the engine back. A slider that redraws but does not reach the engine fails here.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>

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
}

} // namespace avgen::app::e2e
