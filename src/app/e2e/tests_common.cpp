#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <string_view>
#include <fstream>

namespace avgen::app::e2e {

namespace fs = std::filesystem;

const std::vector<WorkspaceName>& switcherWorkspaces() {
    static const std::vector<WorkspaceName> all{{"Overview", "overview", "1"}, {"Create", "create", "2"},
                                                {"Inspect", "inspect", "3"},   {"Render", "render", "4"},
                                                {"Advanced", "advanced", "5"}};
    return all;
}

StepResult needProject(Driver& d) {
    if (d.projectOpen()) {
        return StepResult::done();
    }
    // Give a project the command line opened a moment to arrive (session.info is polled).
    if (d.phase() < 240) {
        d.setPhase(d.phase() + 1);
        return StepResult::running("waiting for the --project to open");
    }
    return StepResult::skip("no project is open (this category runs with --project; see tools/studio-e2e/run.sh)");
}

StepResult goToWorkspace(Driver& d, const std::string& label, const std::string& key) {
    if (d.workspace() == key && d.phase() == 0) {
        return StepResult::done("already there");
    }
    return d.seq({
        [label](Driver& x) { return x.click(in(kProjectBar, label)); },
        [key](Driver& x) {
            return x.workspace() == key
                       ? StepResult::done()
                       : StepResult::running(fmt::format("waiting for the workspace to become {} (it is {})", key, x.workspace()));
        },
    });
}

StepResult openMenuItem(Driver& d, const std::string& menu, const std::string& item) {
    return d.seq({
        [menu](Driver& x) { return x.click(exactly(kMenuBar, menu)); },
        [item](Driver& x) { return x.click(in("##Menu_", item)); },
    });
}

std::optional<std::string> noErrorsLogged(Driver& d) {
    for (const std::string& l : d.logLines()) {
        if (l.rfind("[error]", 0) == 0 && l.find("studio-e2e:") == std::string::npos) {
            return "the application logged an error: " + l;
        }
    }
    return std::nullopt;
}

std::optional<std::string> nothingOpen(Driver& d) {
    const auto popups = d.openPopups();
    if (!popups.empty()) {
        std::string list;
        for (const auto& p : popups) {
            list += (list.empty() ? "" : ", ") + p;
        }
        return "unexpected popup(s) open: " + list;
    }
    return std::nullopt;
}

// The dock node a docked panel lives in. A panel that is a background tab may not hold its node pointer this frame, so
// its dock id is asked as well. `why` lists what matched, when nothing did.
ImGuiDockNode* panelDockNode(const std::string& panelWindow, ImGuiWindow** panelOut, std::string* why) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    std::string seen;
    for (ImGuiWindow* w : g->Windows) {
        // A docked panel carries ImGuiWindowFlags_ChildWindow (its host is the dock node's window), so a child is told
        // apart by its name instead: BeginChild names it "<parent>/<child>".
        if (!ui::e2e::windowMatches(w->Name, "", panelWindow) || std::string_view(w->Name).find('/') != std::string_view::npos) {
            continue;
        }
        ImGuiDockNode* node = w->DockNode != nullptr ? w->DockNode
                              : w->DockId != 0      ? ImGui::DockBuilderGetNode(w->DockId)
                                                    : nullptr;
        if (node != nullptr) {
            if (panelOut != nullptr) {
                *panelOut = w;
            }
            return node;
        }
        seen += fmt::format("{}\"{}\" (dock id {:08x}, active {})", seen.empty() ? "" : ", ", w->Name, w->DockId,
                            w->Active);
    }
    if (why != nullptr) {
        *why = seen.empty() ? std::string("no window matches") : seen;
    }
    return nullptr;
}

StepResult clickDockTab(Driver& d, const std::string& tab, const std::string& panelWindow) {
    // A dock tab is drawn by the dock node's tab bar and reports no label to the hooks; its place is the tab bar's.
    if (d.phase() == 0) {
        ImGuiWindow* panel = nullptr;
        std::string why;
        ImGuiDockNode* node = panelDockNode(panelWindow, &panel, &why);
        if (node == nullptr || node->TabBar == nullptr) {
            return StepResult::fail(fmt::format("no \"{}\" tab to click (the panel is not docked in a tab bar: {})", tab,
                                                node == nullptr ? why : std::string("its node has no tab bar")));
        }
        ImGuiTabBar* bar = node->TabBar;
        for (const ImGuiTabItem& t : bar->Tabs) {
            if (t.Window == panel) {
                d.setNum("_tabX", bar->BarRect.Min.x + t.Offset + t.Width * 0.5f);
                d.setNum("_tabY", (bar->BarRect.Min.y + bar->BarRect.Max.y) * 0.5f);
                return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
            }
        }
        return StepResult::fail(fmt::format("the \"{}\" panel has no tab in its dock node", tab));
    }
    return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
}

// A tab inside a panel (Modulation's Routes, Sources and Presets; MIDI's Devices) reports no label to the hooks, as a dock tab
// does not: its place is its tab bar's, found by the tab's name.
StepResult clickInnerTab(Driver& d, const char* name) {
    if (d.phase() == 0) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        for (int i = 0; i < g->TabBars.GetMapSize(); ++i) {
            ImGuiTabBar* bar = g->TabBars.TryGetMapData(i);
            if (bar == nullptr) {
                continue;
            }
            for (ImGuiTabItem& t : bar->Tabs) {
                const char* shown = ImGui::TabBarGetTabName(bar, &t);
                if (shown != nullptr && std::string(shown) == name) {
                    d.setNum("_tabX", bar->BarRect.Min.x + t.Offset + t.Width * 0.5f);
                    d.setNum("_tabY", (bar->BarRect.Min.y + bar->BarRect.Max.y) * 0.5f);
                    return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
                }
            }
        }
        return StepResult::fail(std::string("no tab called ") + name + " in any tab bar");
    }
    return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
}

StepResult dragDockTopEdge(Driver& d, const std::string& panelWindow, float dy) {
    if (d.phase() == 0) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        std::string why;
        ImGuiDockNode* node = panelDockNode(panelWindow, nullptr, &why);
        if (node == nullptr) {
            return StepResult::fail(fmt::format("{} is not a docked panel: {}", panelWindow, why));
        }
        // The splitter is the gap between this node and the one above it, in the middle of its width.
        const float gap = std::max(g->Style.DockingSeparatorSize, 1.0f);
        d.setNum("_dragX", node->Pos.x + node->Size.x * 0.5f);
        d.setNum("_dragY", node->Pos.y - gap * 0.5f);
    }
    const float x = static_cast<float>(d.num("_dragX"));
    const float y = static_cast<float>(d.num("_dragY"));
    return d.drag(x, y, x, y + dy, 12);
}

StepResult dragDockRightEdge(Driver& d, const std::string& panelWindow, float dx) {
    if (d.phase() == 0) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        std::string why;
        ImGuiDockNode* node = panelDockNode(panelWindow, nullptr, &why);
        if (node == nullptr) {
            return StepResult::fail(fmt::format("{} is not a docked panel: {}", panelWindow, why));
        }
        // The splitter is the gap between this node and its right-hand neighbour, in the middle of its height.
        const float gap = std::max(g->Style.DockingSeparatorSize, 1.0f);
        d.setNum("_dragX", node->Pos.x + node->Size.x + gap * 0.5f);
        d.setNum("_dragY", node->Pos.y + node->Size.y * 0.5f);
        d.setNum("_dragW0", node->Size.x);
    }
    const float x = static_cast<float>(d.num("_dragX"));
    const float y = static_cast<float>(d.num("_dragY"));
    return d.drag(x, y, x + dx, y, 12);
}

// ---- inventory: every labelled control on each screen, written out (the coverage list's source) ----

namespace {
StepResult dumpItems(Driver& d, const std::string& screen) {
    std::error_code ec;
    fs::create_directories(d.outDir() / "inventory", ec);
    std::ofstream out(d.outDir() / "inventory" / (screen + ".tsv"));
    out << "window\tlabel\tid\tdisabled\tcheckable\topenable\tinputable\tx0\ty0\tx1\ty1\treachable\n";
    std::size_t n = 0;
    for (const Item& it : d.items().items()) {
        if (!it.labelled) {
            continue;
        }
        out << it.window << '\t' << it.label << '\t' << fmt::format("{:08x}", it.id) << '\t' << it.disabled << '\t'
            << it.checkable << '\t' << it.openable << '\t' << it.inputable << '\t' << it.rect.x0 << '\t' << it.rect.y0
            << '\t' << it.rect.x1 << '\t' << it.rect.y1 << '\t' << it.reachable() << '\n';
        ++n;
    }
    return StepResult::done(fmt::format("{} labelled items", n));
}
} // namespace

void addInventoryTests(std::vector<TestDef>& out) {
    out.push_back(T("inventory.home", "inventory", "every labelled control on Home")
                      .home()
                      .screen("Home")
                      .tag("inventory")
                      .step("dump", [](Driver& d) {
                          if (d.projectOpen()) {
                              return StepResult::skip("a project is open; Home is not shown");
                          }
                          return dumpItems(d, "home");
                      })
                      .take());
    for (const WorkspaceName& w : switcherWorkspaces()) {
        const std::string label = w.label;
        const std::string key = w.key;
        out.push_back(T("inventory." + key, "inventory", "every labelled control in " + label)
                          .screen(label)
                          .tag("inventory")
                          .step("project", needProject, 20.0)
                          .step("go to " + label, [label, key](Driver& d) { return goToWorkspace(d, label, key); })
                          .frames("settle", 20)
                          .step("dump", [key](Driver& d) { return dumpItems(d, key); })
                          .capture("inventory-" + key)
                          .take());
    }
    // The menus, each opened in turn.
    for (const char* menu : {"File", "Edit", "Camera", "View", "Help"}) {
        const std::string m = menu;
        out.push_back(T("inventory.menu-" + m, "inventory", "every item in the " + m + " menu")
                          .step("project", needProject, 20.0)
                          .screen("Menu bar")
                          .tag("inventory")
                          .click("open " + m, exactly(kMenuBar, m))
                          .step("dump", [m](Driver& d) { return dumpItems(d, "menu-" + m); })
                          .key("close", "Escape")
                          .take());
    }
}

std::vector<TestDef> allTests() {
    std::vector<TestDef> out;
    addStartupTests(out);
    addNavTests(out);
    addMenuTests(out);
    addDialogTests(out);
    addInventoryTests(out);
    addRegressTests(out);
    addPlayingTests(out);
    addProjectTests(out);
    addDirectionTests(out); // ADR-3203
    addApprovedTests(out); // ADR-3371
    addLayoutTests(out);
    addOverlayTests(out);
    addSceneTests(out);
    addRenderTests(out);
    addDropdownTests(out);
    addAssetTests(out);
    addInputTests(out);
    addEdgeTests(out);
    addInspectTests(out);
    addPerformTests(out);
    addTakeTests(out);
    addTimelineTests(out);
    addModulationTests(out);
    addFileAccessTests(out);
    addArtTests(out);
    addDesignerTests(out);
    addPainterTests(out);
    addFilmedTakesTests(out);
    addUiBatchTests(out);
    addUiBatchThreadTests(out);
    addUiBatchTransportTests(out);
    addUiBatchSpinnerTests(out);
    addUiBatchGotoTests(out);
    addUiBatchSentTests(out);
    addUiBatchPencilTests(out);
    addUiBatchStopTests(out);
    addCleanupTests(out);
    // Tests tagged "last" change what the process shows (a project opened at Home): they run after the rest.
    std::stable_partition(out.begin(), out.end(), [](const TestDef& t) {
        return std::find(t.tags.begin(), t.tags.end(), "last") == t.tags.end();
    });
    return out;
}

} // namespace avgen::app::e2e
