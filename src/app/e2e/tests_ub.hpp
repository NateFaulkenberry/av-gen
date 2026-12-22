#pragma once

// Helpers shared by the UI batch's E2E tests (tests_ui_batch.cpp, tests_ub_*.cpp): a clip rendered into the project, its card,
// and the files removed again.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/workspace/create_workspace.hpp"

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
    return err.empty() ? StepResult::done() : StepResult::fail("render.start refused: " + err);
}

// The same, as numbered images in a folder (the way an agent renders a clip to look at): `folder` under renders/.
inline StepResult renderSequence(Driver& d, const std::string& folder) {
    std::string err;
    (void)d.callTool("render.start", {{"range", "0:1"}, {"fps", 12}, {"width", 256}, {"height", 144}, {"output", "png"},
                                      {"path", "renders/" + folder}, {"history", "seek"}},
                     &err);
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


// Leave Create's message box as found: empty, and not holding the keyboard (setDraft refocuses it after a send; Cmd+A and
// Backspace empty it, Escape lets go), so the tests after this one start clean.
inline T& tidyMessageBox(T& t) {
    return t.cleanup("click the message box", [](Driver& d) { return d.click(byId("###create.thread", "##message")); })
        .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
        .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
        .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); });
}

} // namespace avgen::app::e2e::ub
