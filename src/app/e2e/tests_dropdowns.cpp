// Studio E2E: dropdowns (spec category D). Each combo opened with a click: its list appears inside the window, has
// options, takes a click on one and closes; Escape closes it without a choice. The last choice made is the first
// option, so a run leaves the form near where it found it.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kComboPopup = "##Combo_";

std::vector<std::string> comboOptions(Driver& d) {
    std::vector<std::string> out;
    for (const Item& it : d.items().items()) {
        if (it.window.find(kComboPopup) != std::string::npos && it.labelled && it.reachable() && !it.shown().empty() &&
            !it.disabled) {
            out.push_back(it.label);
        }
    }
    return out;
}

bool comboOpen(Driver& d) {
    for (const std::string& p : d.openPopups()) {
        if (p.find(kComboPopup) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> comboInside(Driver& d) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (int i = 0; i < g->OpenPopupStack.Size; ++i) {
        ImGuiWindow* w = g->OpenPopupStack[i].Window;
        if (w == nullptr || std::string(w->Name).find(kComboPopup) == std::string::npos) {
            continue;
        }
        if (w->Pos.y + w->Size.y > d.windowHeight() + 0.5f || w->Pos.x + w->Size.x > d.windowWidth() + 0.5f) {
            return fmt::format("the list runs past the window's edge ({:.0f},{:.0f} {:.0f}x{:.0f})", w->Pos.x, w->Pos.y,
                               w->Size.x, w->Size.y);
        }
        return std::nullopt;
    }
    return std::string("no combo list is open");
}

struct Combo {
    std::string id;        // test id suffix
    std::string window;    // the panel
    std::string combo;     // "##asset-kind"
    std::string workspace; // switcher label
    std::string key;
    std::vector<std::string> before; // segments to click first (e.g. "Custom")
    std::string tab;                 // the panel's dock tab, when it shares a dock node with another (e.g. "Assets")
};

void comboTest(std::vector<TestDef>& out, const Combo& c) {
    T t("dropdowns." + c.id, "dropdowns", fmt::format("The {} dropdown in {}", c.combo, c.workspace));
    t.screen(c.workspace).component(c.combo).expect(
        "a click opens the list inside the window with at least two options; a click on the second chooses it and closes "
        "the list; Escape closes it without choosing; the first option is chosen last");
    t.step("project", needProject, 20.0);
    t.step("go to " + c.workspace, [c](Driver& d) { return goToWorkspace(d, c.workspace, c.key); });
    if (!c.tab.empty()) {
        t.step("show the " + c.tab + " panel", [c](Driver& d) {
            if (d.present(byId(c.window, c.combo))) {
                return StepResult::done();
            }
            return clickDockTab(d, c.tab, c.window);
        });
        t.frames("settle", 5);
    }
    for (const auto& b : c.before) {
        // Only while the combo is not shown yet: a second click on a folding header would fold it away again.
        t.step(b, [c, b](Driver& d) {
            if (d.phase() == 0 && d.present(byId(c.window, c.combo))) {
                return StepResult::done();
            }
            return d.click(exactly(c.window, b));
        });
    }
    t.click("open", byId(c.window, c.combo))
        .waitFor("open", comboOpen, "the list to open", 3.0)
        .check("inside the window", comboInside)
        .check("at least two options", [](Driver& d) -> std::optional<std::string> {
            const auto o = comboOptions(d);
            if (o.size() < 2) {
                return fmt::format("the list has {} option(s)", o.size());
            }
            d.vars["second"] = o[1];
            d.vars["first"] = o[0];
            return std::nullopt;
        })
        .capture("dropdowns-" + c.id)
        .step("choose the second", [](Driver& d) {
            Query q;
            q.window = kComboPopup;
            q.label = d.vars["second"];
            q.fullLabel = true;
            q.exact = true;
            return d.click(q);
        })
        .waitFor("closed", [](Driver& d) { return !comboOpen(d); }, "the list to close", 3.0)
        .click("open again", byId(c.window, c.combo))
        .waitFor("open", comboOpen, "the list to open", 3.0)
        .key("Escape", "Escape")
        .waitFor("closed by Escape", [](Driver& d) { return !comboOpen(d); }, "the list to close", 3.0)
        .click("open a third time", byId(c.window, c.combo))
        .waitFor("open", comboOpen, "the list to open", 3.0)
        .step("choose the first", [](Driver& d) {
            Query q;
            q.window = kComboPopup;
            q.label = d.vars["first"];
            q.fullLabel = true;
            q.exact = true;
            return d.click(q);
        })
        .waitFor("closed", [](Driver& d) { return !comboOpen(d); }, "the list to close", 3.0)
        .check("no error logged", noErrorsLogged);
    out.push_back(t.take());
}

} // namespace

void addDropdownTests(std::vector<TestDef>& out) {
    comboTest(out, {"asset-kind", "###inspect.assets", "##asset-kind", "Inspect", "inspect", {}, "Assets"});
    comboTest(out, {"render-tier", "###render.settings", "##tier", "Render", "render", {}});
    comboTest(out, {"render-camera", "###render.settings", "##camera", "Render", "render", {}});
    comboTest(out, {"render-codec", "###render.settings", "##codec", "Render", "render", {"Project encoding"}}); // folded since ADR-2672
}

} // namespace avgen::app::e2e
