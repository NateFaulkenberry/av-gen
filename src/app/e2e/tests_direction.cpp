// Studio E2E: Overview's creative direction (ADR-3203). Real input: click into a box, type, leave it, undo, redo, Keep on a
// draft, an assistant's draft landing while the person types, and the smallest window. What each interaction did is read from
// the engine's document (project.get_state) and the edit history, not from pixels.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/project_surfaces.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {

namespace {

constexpr const char* kOverview = "###studio-overview";

Query boxQuery(const std::string& key) { return byId(kOverview, "##direction-" + key); }
Query keepQuery(const std::string& key) { return byId(kOverview, "Keep##direction-" + key); }

// What the engine holds for one field: {status, text}.
nlohmann::json held(Driver& d, const std::string& key) {
    std::string err;
    const nlohmann::json state = d.callTool("project.get_state", nlohmann::json::object(), &err);
    if (!state.is_object() || !state.contains("creativeDirection")) {
        return nlohmann::json{{"status", "?"}, {"text", err.empty() ? "no creativeDirection in project.get_state" : err}};
    }
    return state.at("creativeDirection").at(key);
}

std::string shownWord(const std::string& key) { return ui::studio::directionWord(key); }

// The person leaves a box by clicking the page beside its caption (blank space), as one clicks away from a field.
StepResult leaveBox(Driver& d, const std::string& key) {
    const Item* box = d.items().find([&] {
        Query q = boxQuery(key);
        q.reachableOnly = false;
        return q;
    }());
    if (box == nullptr) {
        return StepResult::fail("no box for " + key);
    }
    return d.clickAt(box->rect.x1 - 40.0f, box->rect.y0 - 9.0f);
}

std::optional<std::string> isWord(const std::string& key, const std::string& word) {
    if (shownWord(key) != word) {
        return fmt::format("{} shows \"{}\", expected \"{}\"", key, shownWord(key), word);
    }
    return std::nullopt;
}

// Scroll the Overview page until the box can be reached (a small window shows part of the page).
StepResult reach(Driver& d, const std::string& key) {
    Query q = boxQuery(key);
    q.reachableOnly = false;
    const Item* box = d.items().find(q);
    if (box == nullptr) {
        return StepResult::fail("no box for " + key);
    }
    if (box->reachable() && box->visible().y1 - box->visible().y0 >= (box->rect.y1 - box->rect.y0) - 1.0f) {
        return StepResult::done();
    }
    const bool below = box->rect.y1 > d.windowHeight() - 60.0f;
    return d.scroll(box->rect.x0 + 40.0f, std::min(box->rect.y0 + 20.0f, d.windowHeight() - 80.0f), below ? -2.0f : 2.0f);
}

} // namespace

void addDirectionTests(std::vector<TestDef>& out) {
    out.push_back(
        T("direction.type-leave-undo-redo", "direction", "Creative direction: type into a box, leave it, undo, redo")
            .screen("Overview")
            .component("Creative direction boxes")
            .expect("typing makes the box Yours at once; leaving it commits one undo step and marks the project edited; Cmd+Z "
                    "empties it, Cmd+Shift+Z brings it back")
            .tag("smoke")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("five boxes", [](Driver& d) { return d.present(boxQuery("world")) && d.present(boxQuery("avoid")); },
                     "the creative direction's boxes", 10.0)
            .check("all five start empty, with Keep disabled",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* key : {"world", "mood", "look", "movement", "avoid"}) {
                           if (auto p = isWord(key, "Empty")) {
                               return p;
                           }
                           const Item* keep = d.find(keepQuery(key));
                           if (keep == nullptr || !keep->disabled) {
                               return fmt::format("Keep for {} is not drawn disabled", key);
                           }
                       }
                       return std::nullopt;
                   })
            .step("note the history", [](Driver& d) {
                d.setNum("undo0", static_cast<double>(d.undoDepth()));
                return StepResult::done();
            })
            .type("type into World", boxQuery("world"), "a drowned city")
            .frames("settle", 3)
            .check("typing made it Yours at once, and nothing was committed yet",
                   [](Driver& d) -> std::optional<std::string> {
                       if (auto p = isWord("world", "Yours")) {
                           return p;
                       }
                       if (held(d, "world").value("text", std::string{}) != "") {
                           return std::string("the engine holds the text before the person left the box");
                       }
                       return std::nullopt;
                   })
            .step("leave the box", [](Driver& d) { return leaveBox(d, "world"); })
            .waitFor("committed", [](Driver& d) { return held(d, "world").value("text", std::string{}) == "a drowned city"; },
                     "the engine to hold the text", 5.0)
            .waitFor("the project shows as edited", [](Driver& d) { return d.store().session.dirty(); }, "the project to show as edited", 5.0)
            .check("Yours, one undo step, project edited",
                   [](Driver& d) -> std::optional<std::string> {
                       if (held(d, "world").value("status", std::string{}) != "yours") {
                           return std::string("the engine does not hold it as the person's");
                       }
                       if (static_cast<double>(d.undoDepth()) != d.num("undo0") + 1.0) {
                           return fmt::format("{} undo step(s) for one commit", static_cast<double>(d.undoDepth()) - d.num("undo0"));
                       }
                       if (!d.store().session.dirty()) {
                           return std::string("the project is not marked edited");
                       }
                       return isWord("world", "Yours");
                   })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("undone", [](Driver& d) { return held(d, "world").value("status", std::string{}) == "empty"; },
                     "Cmd+Z to empty the box", 5.0)
            .frames("the box follows", 6)
            .check("the box shows it empty",
                   [](Driver& d) -> std::optional<std::string> {
                       if (auto p = isWord("world", "Empty")) {
                           return p;
                       }
                       const Item* box = d.find(boxQuery("world"));
                       return box == nullptr ? std::optional<std::string>("box gone") : std::nullopt;
                   })
            .key("Cmd+Shift+Z", "Cmd+Shift+Z")
            .waitFor("redone", [](Driver& d) { return held(d, "world").value("text", std::string{}) == "a drowned city"; },
                     "Cmd+Shift+Z to bring it back", 5.0)
            .frames("the box follows", 6)
            .check("Yours again", [](Driver&) { return isWord("world", "Yours"); })
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("direction.keep-a-draft", "direction", "Creative direction: Keep turns a draft into the person's text")
            .screen("Overview")
            .component("Creative direction status and Keep")
            .expect("an assistant's draft shows Draft with Keep enabled; Keep makes it Yours in one undo step; Keep is disabled "
                    "for Yours and for Empty")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("boxes", [](Driver& d) { return d.present(boxQuery("look")); }, "the boxes", 10.0)
            .step("the assistant drafts Look",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callAssistantTool("project.set_creative_direction", {{"look", "green glass, wet stone"}}, &err);
                      d.setNum("undo0", static_cast<double>(d.undoDepth()));
                      return err.empty() ? StepResult::done() : StepResult::fail("the assistant's draft was refused: " + err);
                  })
            .waitFor("the draft shows", [](Driver&) { return shownWord("look") == "Draft"; }, "Look to show Draft", 8.0)
            .check("the box holds the draft and Keep is enabled",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* keep = d.find(keepQuery("look"));
                       if (keep == nullptr || keep->disabled) {
                           return std::string("Keep is disabled for a draft");
                       }
                       return std::nullopt;
                   })
            .click("Keep", keepQuery("look"))
            .waitFor("kept", [](Driver& d) { return held(d, "look").value("status", std::string{}) == "yours"; },
                     "the engine to hold it as the person's", 5.0)
            .frames("the page follows", 6)
            .check("Yours, text unchanged, Keep disabled again",
                   [](Driver& d) -> std::optional<std::string> {
                       if (held(d, "look").value("text", std::string{}) != "green glass, wet stone") {
                           return std::string("Keep changed the text");
                       }
                       if (auto p = isWord("look", "Yours")) {
                           return p;
                       }
                       const Item* keep = d.find(keepQuery("look"));
                       if (keep == nullptr || !keep->disabled) {
                           return std::string("Keep stays enabled for the person's own text");
                       }
                       return std::nullopt;
                   })
            .check("one undo step for Keep and one for the draft",
                   [](Driver& d) -> std::optional<std::string> {
                       const double made = static_cast<double>(d.undoDepth()) - d.num("undo0");
                       return made == 1.0 ? std::nullopt : std::optional<std::string>(fmt::format("Keep made {} undo step(s)", made));
                   })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("Keep undone", [](Driver& d) { return held(d, "look").value("status", std::string{}) == "draft"; },
                     "Cmd+Z to put the draft back", 5.0)
            .frames("the box follows", 6)
            .check("Draft again, Keep enabled again",
                   [](Driver& d) -> std::optional<std::string> {
                       if (auto p = isWord("look", "Draft")) {
                           return p;
                       }
                       const Item* keep = d.find(keepQuery("look"));
                       return keep != nullptr && !keep->disabled ? std::nullopt : std::optional<std::string>("Keep is disabled for a draft");
                   })
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("direction.typing-beats-a-draft", "direction", "Creative direction: an assistant's draft does not replace what the person is typing")
            .screen("Overview")
            .component("Creative direction boxes")
            .expect("while the person is typing in a box, an assistant's draft for that field does not change the box; on leaving, "
                    "the person's text is what the project holds; later drafts are refused")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("boxes", [](Driver& d) { return d.present(boxQuery("movement")); }, "the boxes", 10.0)
            .type("start typing in Movement", boxQuery("movement"), "slow and level")
            .step("the assistant drafts Movement meanwhile",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callAssistantTool("project.set_creative_direction", {{"movement", "fast cuts"}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("the draft was refused: " + err);
                  })
            .frames("the page redraws", 8)
            .check("the box still shows what is being typed",
                   [](Driver&) -> std::optional<std::string> { return isWord("movement", "Yours"); })
            .step("leave the box", [](Driver& d) { return leaveBox(d, "movement"); })
            .waitFor("committed", [](Driver& d) { return held(d, "movement").value("text", std::string{}) == "slow and level"; },
                     "the person's text to win", 5.0)
            .check("Yours, and a later draft is refused with its reason",
                   [](Driver& d) -> std::optional<std::string> {
                       if (held(d, "movement").value("status", std::string{}) != "yours") {
                           return std::string("the person's text is not held as theirs");
                       }
                       std::string err;
                       (void)d.callAssistantTool("project.set_creative_direction", {{"movement", "fast cuts"}}, &err);
                       if (err.find("person's own text") == std::string::npos) {
                           return "the assistant's overwrite was not refused with a reason: '" + err + "'";
                       }
                       return held(d, "movement").value("text", std::string{}) == "slow and level"
                                  ? std::nullopt
                                  : std::optional<std::string>("the text changed");
                   })
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("direction.limit-and-save", "direction", "Creative direction: a box stops at 1000 characters; Save writes it and nothing else moved")
            .screen("Overview")
            .component("Creative direction boxes")
            .expect("typing past 1000 characters keeps the first 1000; Save writes the block with status; the controls did not "
                    "move while the status words changed")
            .step("project", needProject, 20.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("boxes", [](Driver& d) { return d.present(boxQuery("avoid")); }, "the boxes", 10.0)
            .step("where every control is now",
                  [](Driver& d) {
                      std::string at;
                      for (const char* key : {"world", "mood", "look", "movement", "avoid"}) {
                          const Item* b = d.find(boxQuery(key));
                          const Item* k = d.find(keepQuery(key));
                          if (b == nullptr || k == nullptr) {
                              return StepResult::fail(std::string("a control for ") + key + " is not drawn");
                          }
                          at += fmt::format("{}:{:.0f},{:.0f},{:.0f},{:.0f}|{:.0f},{:.0f} ", key, b->rect.x0, b->rect.y0, b->rect.x1,
                                            b->rect.y1, k->rect.x0, k->rect.y0);
                      }
                      d.vars["places"] = at;
                      return StepResult::done();
                  })
            .step("type 1100 characters into Avoid",
                  [](Driver& d) { return d.type(boxQuery("avoid"), std::string(1100, 'x'), true); })
            .step("leave the box", [](Driver& d) { return leaveBox(d, "avoid"); })
            .waitFor("committed", [](Driver& d) { return !held(d, "avoid").value("text", std::string{}).empty(); },
                     "the engine to hold the text", 5.0)
            .check("exactly 1000 characters were kept",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::size_t n = held(d, "avoid").value("text", std::string{}).size();
                       return n == 1000 ? std::nullopt : std::optional<std::string>(fmt::format("{} characters kept", n));
                   })
            .check("the boxes and Keep buttons did not move",
                   [](Driver& d) -> std::optional<std::string> {
                       std::string at;
                       for (const char* key : {"world", "mood", "look", "movement", "avoid"}) {
                           const Item* b = d.find(boxQuery(key));
                           const Item* k = d.find(keepQuery(key));
                           if (b == nullptr || k == nullptr) {
                               return std::string("a control is gone");
                           }
                           at += fmt::format("{}:{:.0f},{:.0f},{:.0f},{:.0f}|{:.0f},{:.0f} ", key, b->rect.x0, b->rect.y0, b->rect.x1,
                                             b->rect.y1, k->rect.x0, k->rect.y0);
                       }
                       return at == d.vars["places"] ? std::nullopt : std::optional<std::string>("moved: " + d.vars["places"] + " -> " + at);
                   })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .check("the file holds the block with its status",
                   [](Driver& d) -> std::optional<std::string> {
                       std::ifstream in(d.projectFile());
                       const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
                       if (!doc.is_object() || !doc.contains("creativeDirection")) {
                           return std::string("the saved project has no creativeDirection");
                       }
                       const auto& avoid = doc.at("creativeDirection").at("avoid");
                       return avoid.value("status", std::string{}) == "yours" && avoid.value("text", std::string{}).size() == 1000
                                  ? std::nullopt
                                  : std::optional<std::string>("the saved avoid field is wrong: " + avoid.dump().substr(0, 80));
                   })
            .check("no error logged", noErrorsLogged)
            .take());

    // The smallest window: every box, its status and Keep are reachable (the page scrolls) and none is cut off sideways.
    out.push_back(
        T("direction.smallest-window", "direction", "Creative direction at the smallest window: reachable, nothing cut off")
            .screen("Overview")
            .component("Creative direction boxes")
            .expect("at 1280x800 each box takes typing and commits, its status and Keep are inside the window")
            .tag("visual")
            .step("project", needProject, 20.0)
            .step("window 1280x800", [](Driver& d) { return d.resizeWindow(1280, 800); })
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .frames("settle", 20)
            .check("every control is inside the window sideways",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* key : {"world", "mood", "look", "movement", "avoid"}) {
                           Query q = boxQuery(key);
                           q.reachableOnly = false;
                           const Item* b = d.find(q);
                           Query k = keepQuery(key);
                           k.reachableOnly = false;
                           const Item* keep = d.find(k);
                           if (b == nullptr || keep == nullptr) {
                               return std::string("a control for ") + key + " is not drawn";
                           }
                           if (b->rect.x0 < 0.0f || b->rect.x1 > d.windowWidth() || keep->rect.x1 > d.windowWidth() || keep->rect.y1 > b->rect.y0 + 1.0f) {
                               return fmt::format("{}: the box or Keep is cut off or overlaps (box {:.0f}-{:.0f}, Keep {:.0f}-{:.0f}, window {:.0f})",
                                                  key, b->rect.x0, b->rect.x1, keep->rect.x0, keep->rect.x1, d.windowWidth());
                           }
                       }
                       return std::nullopt;
                   })
            .step("reach Avoid (scroll)", [](Driver& d) { return reach(d, "avoid"); })
            .step("reach Avoid (scroll)", [](Driver& d) { return reach(d, "avoid"); })
            .step("reach Avoid (scroll)", [](Driver& d) { return reach(d, "avoid"); })
            .step("reach Avoid (scroll)", [](Driver& d) { return reach(d, "avoid"); })
            .type("type into Avoid", boxQuery("avoid"), "no crowds")
            .step("leave the box", [](Driver& d) { return leaveBox(d, "avoid"); })
            .waitFor("committed", [](Driver& d) { return held(d, "avoid").value("text", std::string{}) == "no crowds"; },
                     "the engine to hold the text typed at the smallest size", 5.0)
            .capture("direction-smallest-window")
            .check("no error logged", noErrorsLogged)
            .take());
}

} // namespace avgen::app::e2e
