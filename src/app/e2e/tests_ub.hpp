#pragma once

// Helpers shared by the UI batch's E2E tests (tests_ui_batch.cpp, tests_ub_*.cpp): a clip rendered into the project, its card,
// and the files removed again.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::app::e2e::ub {

constexpr const char* kResults = "###create.results";

// The rail's cards in the order they are drawn (copies: the groups are rebuilt on every call).
inline std::vector<ui::workspace::ResultCard> railCards(const std::vector<ui::workspace::ResultGroup>& groups) {
    std::vector<ui::workspace::ResultCard> out;
    for (const auto& g : groups) {
        for (const auto& c : g.cards) {
            out.push_back(c);
        }
    }
    return out;
}

inline StepResult renderClip(Driver& d, const std::string& path) {
    std::string err;
    (void)d.callTool("render.start", {{"range", "0:1"},
                                      {"fps", 12},
                                      {"width", 256},
                                      {"height", 144},
                                      {"output", "video"},
                                      {"path", path},
                                      {"history", "seek"}},
                     &err);
    // The app's own review renders after an iteration fill the queue for a moment: wait for a place, never fail on that.
    if (err.find("queue is full") != std::string::npos) {
        return StepResult::running("waiting for a place in the render queue");
    }
    return err.empty() ? StepResult::done() : StepResult::fail("render.start refused: " + err);
}

// The same, as numbered images in a folder (the way an agent renders a clip to look at): `folder` under renders/.
inline StepResult renderSequence(Driver& d, const std::string& folder) {
    std::string err;
    (void)d.callTool("render.start", {{"range", "0:1"}, {"fps", 12}, {"width", 256}, {"height", 144}, {"output", "png"},
                                      {"path", "renders/" + folder}, {"history", "seek"}},
                     &err);
    // The app's own review renders after an iteration fill the queue for a moment: wait for a place, never fail on that.
    if (err.find("queue is full") != std::string::npos) {
        return StepResult::running("waiting for a place in the render queue");
    }
    return err.empty() ? StepResult::done() : StepResult::fail("render.start refused: " + err);
}

// The index of the card whose clip file ends with `name`, or -1.
inline int cardOf(Driver& d, const std::string& name) {
    const auto cards = railCards(d.create()->results());
    for (std::size_t i = 0; i < cards.size(); ++i) {
        const auto ends = [&](const std::string& f) { return f.size() >= name.size() && f.compare(f.size() - name.size(), name.size(), name) == 0; };
        if (ends(cards[i].video) || ends(cards[i].image)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline std::string jobOf(Driver& d, const std::string& name) {
    const int i = cardOf(d, name);
    return i < 0 ? std::string{} : railCards(d.create()->results())[static_cast<std::size_t>(i)].job;
}

inline void removeRenders(Driver& d, const std::vector<std::string>& names) {
    std::error_code ec;
    for (const std::string& n : names) {
        std::filesystem::remove_all(d.projectFile().parent_path() / "renders" / n, ec);
        std::filesystem::remove(d.projectFile().parent_path() / "renders" / (n + ".avgen-render.json"), ec);
    }
}


// The rail's own window (the "cards" child of Create's Results), or null.
inline ImGuiWindow* railWindow() {
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        const std::string_view n = w->Name;
        if (w->WasActive && n.find("create.results") != std::string_view::npos && n.find("/cards") != std::string_view::npos) {
            return w;
        }
    }
    return nullptr;
}

// Click the rail's card of `job`, as a person does: scroll the rail until the card shows (it begins at the top and moves a page at
// a time), then press on it. The card is found by its id (the rail pushes the job, then the card's button), so no other card
// can be taken for it, however the rail is scrolled or wrapped.
inline StepResult clickCard(Driver& d, const std::string& job) {
    if (d.phase() != 0) {
        return d.clickAt(static_cast<float>(d.num("_cardX")), static_cast<float>(d.num("_cardY")));
    }
    ImGuiWindow* w = railWindow();
    if (w == nullptr || job.empty()) {
        return StepResult::running("no rail yet");
    }
    const ImGuiID id = ImHashStr("##card", 0, ImHashStr(job.c_str(), 0, w->ID));
    for (const Item& it : d.items().items()) {
        if (it.id == id && it.reachable() && it.visible().h() >= 40.0f && it.visible().w() >= it.rect.w() - 1.0f) {
            d.vars["_scan"].clear();
            d.setNum("_cardX", (it.visible().x0 + it.visible().x1) * 0.5);
            d.setNum("_cardY", (it.visible().y0 + it.visible().y1) * 0.5);
            return d.clickAt(static_cast<float>(d.num("_cardX")), static_cast<float>(d.num("_cardY")));
        }
    }
    if (d.vars["_scan"] != job) {
        d.vars["_scan"] = job;
        ImGui::SetScrollY(w, 0.0f);
        ImGui::SetScrollX(w, 0.0f);
    } else {
        ImGui::SetScrollY(w, std::clamp(w->Scroll.y + w->InnerRect.GetHeight() * 0.7f, 0.0f, std::max(w->ScrollMax.y, 0.0f)));
    }
    return StepResult::running("scrolling the rail to the card");
}

// The viewer shows one result alone while a test pins notes on its picture: with a pair on show (the viewer's default once an
// iteration has stills) a mark would land on whichever pane is under the pointer. The mode the person had is put back after.
inline const char* modeLabel(int mode) {
    static const char* labels[] = {"Single", "Wipe", "Side", "Flip"};
    return labels[std::clamp(mode, 0, 3)];
}
inline StepResult aloneStep(Driver& d) {
    const int mode = static_cast<int>(d.create()->viewer().state().mode);
    if (d.phase() == 0) {
        if (d.vars.find("_mode0") == d.vars.end()) {
            d.vars["_mode0"] = std::to_string(mode);
        }
        if (mode == 0) {
            return StepResult::done();
        }
    }
    return d.click(exactly(kResults, "Single"));
}
inline StepResult restoreModeStep(Driver& d) {
    const auto it = d.vars.find("_mode0");
    if (it == d.vars.end() || std::stoi(it->second) == static_cast<int>(d.create()->viewer().state().mode)) {
        return StepResult::done();
    }
    return d.click(exactly(kResults, modeLabel(std::stoi(it->second))));
}

// Make sure the clip `name` is the viewer's A and loaded: the viewer goes back to its default pair when the results are listed
// again after a scene probe, so a test that works on a clip for a while checks before each step that needs it.
inline T& showClip(T& t, const std::string& name) {
    return t.step("make sure " + name + " is shown",
                  [name](Driver& d) {
                      if (d.phase() == 0 && d.create()->viewer().state().a == jobOf(d, name)) {
                          return StepResult::done();
                      }
                      return clickCard(d, jobOf(d, name));
                  })
        .waitFor("it is loaded",
                 [name](Driver& d) {
                     auto* c = d.create()->viewer().clip();
                     return d.create()->viewer().state().a == jobOf(d, name) && c != nullptr && c->frames() == 12 && c->settled();
                 },
                 "the clip shown and loaded", 30.0)
        .step("show it alone", aloneStep);
}

// Take away the notes this test made (those on the clips `names`), and only those: other tests' notes are theirs.
inline void removeNotesOn(Driver& d, const std::vector<std::string>& names) {
    std::vector<std::string> ids;
    for (const std::string& name : names) {
        const std::string job = jobOf(d, name);
        for (const auto* n : d.create()->model().notes().live()) {
            if (!job.empty() && n->outputJob == job) {
                ids.push_back(n->id);
            }
        }
    }
    for (const std::string& id : ids) {
        d.create()->model().record(d.create()->model().notes().remove(id));
    }
}

// Leave Create's message box as found: empty, and not holding the keyboard (setDraft refocuses it after a send; Cmd+A and
// Backspace empty it, Escape lets go), so the tests after this one start clean.
inline T& tidyMessageBox(T& t) {
    return t.cleanup("click the message box", [](Driver& d) { return d.click(byId("###create.thread", "##message")); })
        .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
        .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
        .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); });
}

} // namespace avgen::app::e2e::ub
