// Studio E2E: project workflows, as a person runs them from Home (spec category J). Create a project in a folder the OS
// dialog "chose", edit it, save, close, find it in Recent, reopen it; names Studio must refuse; a name already taken;
// the unsaved-changes question's three answers. Every step checks the project on disk or the session, not the pixels.
//
// These run in the Home process, in order; each leaves Studio at Home with no project open.

#include <imgui_internal.h>
#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include "app/application.hpp"
#include "audio/audio_file.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/shell/status_logic.hpp"
#include "ui/studio/project_surfaces.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {

namespace fs = std::filesystem;

namespace {

constexpr const char* kAsk = "Question##studio-ask";
constexpr const char* kProblem = "Problem##studio-failure";
constexpr const char* kShowName = "E2E Show";
constexpr const char* kCreateThread = "###create.thread"; // Create's conversation, and the composer under it

constexpr const char* kBannerStrip = "##studio-banner-strip";
constexpr const char* kOverviewPage = "###studio-overview";

constexpr const char* kSettingsWindow = "Settings###studio-settings-window";

// What settings.json in this run's own preferences folder says about autosave: "true", "false" or "<absent>".
std::string savedAutosave() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(fs::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.contains("studio") || !doc["studio"].contains("autosave")) {
        return "<absent>";
    }
    return doc["studio"]["autosave"].get<bool>() ? "true" : "false";
}

bool iterationRunning(Driver& d) {
    return d.create() != nullptr && d.create()->model().composerFacts(false).taskRunning;
}

// Projects go in the scratch HOME's Desktop: inside the folders Studio may always write, so these tests do not depend
// on the open-grant defect (regress.open-outside-desktop covers that).
fs::path projectsFolder() {
    const char* home = std::getenv("HOME");
    return fs::path(home != nullptr ? home : "/nonexistent") / "Desktop" / "E2E Projects";
}

StepResult atHome(Driver& d) {
    if (d.projectOpen()) {
        return StepResult::skip("a project is open: this test starts at Home");
    }
    if (!d.windowOpen(kHome)) {
        return StepResult::running("waiting for Home");
    }
    return StepResult::done();
}

// New project..., a name, a folder through Choose... (the OS dialog answered), An empty world.
void fillNewProject(T& t, const std::string& name) {
    t.click("New project...", exactly(kHome, "New project..."))
        .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
        .type("name", byId(kNewProject, "##name"), name)
        .step("the folder (the OS dialog's answer)",
              [](Driver& d) {
                  std::error_code ec;
                  fs::create_directories(projectsFolder(), ec);
                  d.answerNextDialog(projectsFolder().string());
                  return StepResult::done();
              })
        .click("Choose... (location)", byId(kNewProject, "Choose...##location"))
        .frames("the answer arrives", 4)
        .click("An empty world", exactly(kNewProject, "An empty world"));
}

std::optional<std::string> fileHas(const fs::path& file, const std::string& what) {
    std::ifstream in(file);
    if (!in) {
        return fmt::format("{} is not on disk", file.string());
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.find(what) == std::string::npos) {
        return fmt::format("{} does not contain {}", file.filename().string(), what);
    }
    return std::nullopt;
}

// A toast with these words was raised.
bool toasted(Driver& d, std::string_view words) {
    const auto& notes = d.store().notifications.history;
    return std::any_of(notes.begin(), notes.end(), [&](const auto& n) {
        return n.toast && n.title.find(words) != std::string::npos;
    });
}

// A package in the scratch projects folder, as someone was sent one; "package" is where it is.
StepResult makePackage(Driver& d, const std::string& name) {
    const fs::path folder = projectsFolder() / (name + ".avgen");
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    std::ofstream(folder / "Tide.scene.json")
        << nlohmann::json{{"format", "avgen-scene"}, {"version", 1}, {"name", "Tide"}, {"camera", {{"fov", 50.0}}},
                          {"nodes", nlohmann::json::array()}}.dump();
    std::ofstream(folder / "Tide.json")
        << nlohmann::json{{"format", "avgen-project"}, {"version", 1},
                          {"assets", {{"scene", {{"kind", "composition"}, {"path", "Tide.scene.json"}}}}}}.dump();
    d.vars["package"] = folder.string();
    return StepResult::done();
}

// ADR-3500: a package that another person made: it wants a scene of this Mac's, has an effect with a loop that has no
// bound (refused before it is ever run), and wants to send.
StepResult makeArrived(Driver& d, const std::string& name) {
    const fs::path folder = projectsFolder() / (name + ".avgen");
    const fs::path outside = projectsFolder().parent_path() / "E2E Scenes";
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder / "shaders", ec);
    fs::create_directories(outside, ec);
    std::ofstream(outside / "Harbour.scene.json")
        << nlohmann::json{{"format", "avgen-scene"}, {"version", 1}, {"name", "Harbour"}, {"camera", {{"fov", 50.0}}},
                          {"nodes", nlohmann::json::array()}}.dump();
    std::ofstream(folder / "shaders" / "ripple.wgsl")
        << "/*{\n\"INPUTS\": []}*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n    var n = 0;\n"
           "    loop { n = n + 1; if (n > 0) { break; } }\n    return vec4<f32>(uv, f32(n), 1.0);\n}\n";
    std::ofstream(folder / "Harbour.json")
        << nlohmann::json{{"format", "avgen-project"}, {"version", 4}, {"arrived", {{"from", "elsewhere"}, {"id", "e2e-harbour"}}},
                          {"assets", {{"scene", {{"kind", "composition"}, {"path", "../../E2E Scenes/Harbour.scene.json"}}}}},
                          {"shaders", nlohmann::json::array({{{"path", "shaders/ripple.wgsl"}, {"stage", "post"}}})},
                          {"control", {{"osc", {{"feedback", true}, {"feedbackHost", "127.0.0.1"}, {"feedbackPort", 9}}}}}}.dump();
    d.vars["package"] = folder.string();
    return StepResult::done();
}

// How many of them are still off, and "" when it is as many as `want`.
std::optional<std::string> stillOff(Driver& d, std::size_t want) {
    const auto left = d.engine()->leftOut();
    std::string names;
    for (const auto& l : left) {
        names += " " + l.kind + ":" + l.name;
    }
    return left.size() == want ? std::nullopt : std::optional<std::string>(fmt::format("{} are off, not {}:{}", left.size(), want, names));
}

// Renamed under Studio, as Finder does it.
StepResult renamePackage(Driver& d, const std::string& name) {
    const fs::path to = projectsFolder() / (name + ".avgen");
    std::error_code ec;
    fs::remove_all(to, ec);
    fs::rename(d.vars["package"], to, ec);
    if (ec) {
        return StepResult::fail("the package could not be renamed: " + ec.message());
    }
    d.vars["package"] = to.string();
    return StepResult::done();
}

// The job that renders while its package is renamed; empty when it cannot be asked.
nlohmann::json movedJob(Driver& d) {
    std::string err;
    nlohmann::json job = d.callTool("job.status", {{"id", d.vars["movedJob"]}}, &err);
    return err.empty() ? job : nlohmann::json::object();
}

bool followsPackage(Driver& d) {
    std::error_code ec;
    return fs::equivalent(d.projectFile().parent_path(), d.vars["package"], ec) &&
           d.projectFile().parent_path().filename() == fs::path(d.vars["package"]).filename();
}

const ui::kit::FlowDrawnWord* resultLink(Driver& d, const std::string& name) {
    const std::string job = d.create() == nullptr ? std::string{} : ub::jobOf(d, name);
    if (job.empty()) {
        return nullptr;
    }
    for (const auto& w : d.create()->drawnLinks()) {
        if (!w.gone && w.link == job) {
            return &w;
        }
    }
    return nullptr;
}

bool resultsLinked(Driver& d) {
    return resultLink(d, "package-still.png") != nullptr && resultLink(d, "package-clip.mp4") != nullptr;
}

StepResult clickResultLink(Driver& d, const std::string& name) {
    if (d.phase() == 0) {
        const auto* w = resultLink(d, name);
        if (w == nullptr) {
            return StepResult::running("no link to " + name);
        }
        d.setNum("_linkX", (w->x0 + w->x1) * 0.5);
        d.setNum("_linkY", (w->y0 + w->y1) * 0.5);
    }
    return d.clickAt(static_cast<float>(d.num("_linkX")), static_cast<float>(d.num("_linkY")));
}

StepResult closeProject(Driver& d) { return openMenuItem(d, "File", "Close Project"); }

// The window's own close button: Escape does not close Settings.

// Whatever happened, the next Home test starts at Home: close a project this one left open, without saving.
void backHome(T& t) {
    t.cleanup("close the project if one is open",
              [](Driver& d) {
                  if (d.phase() == 0 && !d.projectOpen()) {
                      return StepResult::done();
                  }
                  return closeProject(d);
              })
        .cleanup("let it ask", [](Driver& d) { return d.wait(6); })
        .cleanup("Don't Save if asked",
                 [](Driver& d) {
                     if (d.phase() == 0 && !d.present(exactly(kAsk, "Don't save"))) {
                         return StepResult::done();
                     }
                     return d.click(exactly(kAsk, "Don't save"));
                 })
        .cleanup("Home", [](Driver& d) { return d.wait(10); });
}

} // namespace

void projectBackHome(T& t) { backHome(t); }

void addProjectTests(std::vector<TestDef>& out) {
    {
        T t("project.create-save-reopen", "project", "New project: create, edit, save, close, reopen from Recent");
        t.home()
            .screen("Home, New Project, Overview")
            .component("New Project sheet, Save, Close Project, Recent")
            .expect("the project is written where chosen; an edit is dirty until Cmd+S writes it; Close returns Home; "
                    "the project is in Recent and opens again with the edit")
            .tag("smoke")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, kShowName);
        t.check("Create is enabled",
                 [](Driver& d) -> std::optional<std::string> {
                     const Item* c = d.find(exactly(kNewProject, "Create"));
                     if (c == nullptr) {
                         return std::string("no Create button on the sheet");
                     }
                     if (c->disabled) {
                         return std::string("Create is disabled with a name and a folder chosen");
                     }
                     return std::nullopt;
                 })
            .click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (d.windowOpen(kProblem)) {
                          return StepResult::fail("a Problem sheet came up instead of the new project");
                      }
                      return d.projectOpen() ? StepResult::done(d.projectFile().string())
                                             : StepResult::running("waiting for the new project");
                  },
                  30.0)
            .check("written where chosen",
                   [](Driver& d) -> std::optional<std::string> {
                       const fs::path want = projectsFolder() / (std::string(kShowName) + ".avgen") / (std::string(kShowName) + ".json");
                       std::error_code ec;
                       if (!fs::exists(want, ec)) {
                           return fmt::format("no {} on disk (the session says {})", want.string(),
                                              d.projectFile().string());
                       }
                       if (fs::weakly_canonical(d.projectFile(), ec) != fs::weakly_canonical(want, ec)) {
                           return fmt::format("the open project is {}, not {}", d.projectFile().string(), want.string());
                       }
                       d.vars["file"] = want.string();
                       return std::nullopt;
                   })
            .check("not dirty when new", [](Driver& d) -> std::optional<std::string> {
                if (d.store().session.dirty()) {
                    return std::string("a project just created says it has unsaved changes");
                }
                return std::nullopt;
            })
            .step("an edit (field of view 41.25, through the engine)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 41.25}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0)
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .check("the edit is on disk", [](Driver& d) { return fileHas(d.vars["file"], "41.25"); })
            .step("File > Close Project", closeProject)
            .waitFor("Home", [](Driver& d) { return !d.projectOpen() && d.windowOpen(kHome); }, "Home", 10.0)
            .check("no question (it was saved)", [](Driver& d) -> std::optional<std::string> {
                if (d.windowOpen(kAsk)) {
                    return std::string("closing a saved project asked about unsaved changes");
                }
                return std::nullopt;
            })
            .capture("project-home-recent")
            .click("reopen from Recent (the newest row)", byId(kHome, "##recent"))
            .waitFor("open again", [](Driver& d) { return d.projectOpen(); }, "the project to open from Recent", 30.0)
            .check("the same project, with the edit",
                   [](Driver& d) -> std::optional<std::string> {
                       std::error_code ec;
                       if (fs::weakly_canonical(d.projectFile(), ec) != fs::weakly_canonical(d.vars["file"], ec)) {
                           return fmt::format("Recent opened {}, not {}", d.projectFile().string(), d.vars["file"]);
                       }
                       std::string err;
                       const auto v = d.callTool("parameter.get", {{"paths", nlohmann::json::array({"camera/fov"})}}, &err);
                       const std::string s = v.dump();
                       if (s.find("41.25") == std::string::npos) {
                           return fmt::format("after reopening, camera/fov reads {} (saved 41.25){}", s,
                                              err.empty() ? "" : " -- " + err);
                       }
                       return std::nullopt;
                   })
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0);
        backHome(t);
        out.push_back(t.take());

    {
        T t("project.open-from-finder", "project", "A package double clicked in Finder opens, and a second double click changes nothing");
        t.home()
            .screen("Home, Overview")
            .component("the open request from macOS")
            .expect("the project in the package opens under the package's name; the same package again leaves the open project "
                    "and its unsaved edit as they are")
            .step("Home", atHome, 20.0)
            .step("a package renamed in Finder", [](Driver& d) { return makePackage(d, "Reef"); })
            .step("double click", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
            .check("the project inside, by the package's name",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.projectFile().filename() != "Tide.json") {
                           return "the open project is " + d.projectFile().string();
                       }
                       if (const std::string title = ui::shell::projectTitle(d.store().session, false); title != "Reef") {
                           return "the project is called " + title;
                       }
                       return std::nullopt;
                   })
            .step("an edit",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 41.25}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0)
            .step("double click again", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .frames("nothing happens", 20)
            .check("the edit is still there and nothing was asked", [](Driver& d) -> std::optional<std::string> {
                if (d.windowOpen(kAsk)) {
                    return std::string("the open project was asked about its unsaved changes");
                }
                return d.store().session.dirty() ? std::nullopt : std::optional<std::string>("the edit is gone");
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.from-someone-else", "project", "A package from someone else: what it wants is off, and Allow turns it on");
        t.home()
            .screen("Home, Create, Overview")
            .component("the line under the top bar, Needs attention")
            .expect("the line says three things are off; Review goes to them; the sending, allowed, is on; Dismiss takes the line "
                    "away and allows nothing; what was allowed is not asked again")
            .step("Home", atHome, 20.0)
            .step("a package that was sent", [](Driver& d) { return makeArrived(d, "Night Harbour"); })
            .step("double click", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .waitFor("the line", [](Driver& d) { return d.present(exactly(kBannerStrip, "Review")); }, "Review under the top bar", 5.0)
            .check("three are off", [](Driver& d) { return stillOff(d, 3); })
            .capture("arrived-line")
            .click("Review", exactly(kBannerStrip, "Review"))
            .waitFor("Overview", [](Driver& d) { return d.workspace() == "overview"; }, "Overview", 5.0)
            .waitFor("three Allow", [](Driver& d) { return d.present(exactly(kOverviewPage, "Allow", 2)); }, "three Allow buttons", 5.0)
            .frames("settle", 20)
            .capture("arrived-rows")
            .click("Dismiss", exactly(kBannerStrip, "Dismiss"))
            .frames("it goes", 5)
            .check("the line is gone, the rows are not", [](Driver& d) -> std::optional<std::string> {
                if (d.present(exactly(kBannerStrip, "Dismiss"))) {
                    return std::string("the line is still there");
                }
                return stillOff(d, 3);
            })
            .click("Allow the sending", exactly(kOverviewPage, "Allow", 2))
            .frames("it is put in place", 10)
            .check("the file and the effect are still off", [](Driver& d) { return stillOff(d, 2); })
            .click("Allow the scene", exactly(kOverviewPage, "Allow", 0))
            .frames("it is put in place", 30)
            .check("only the effect is off", [](Driver& d) -> std::optional<std::string> {
                const auto left = d.engine()->leftOut();
                return left.size() == 1 && left[0].kind == "shader" ? std::nullopt
                                                                    : std::optional<std::string>(stillOff(d, 1).value_or("the effect is not what is left"));
            })
            .capture("arrived-one-left")
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0)
            .step("double click again", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
            .check("what was allowed still is", [](Driver& d) { return stillOff(d, 1); });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.renamed-while-open", "project", "A package renamed in Finder while it is open: Studio goes on with it, also during a render");
        t.home()
            .screen("Home, Overview")
            .component("the open project's place")
            .expect("the title is the new name, one message says so, the unsaved edit is still there and a save goes into the renamed "
                    "package; frames being rendered during a second rename all end up in it; nothing is made under an old name")
            .step("Home", atHome, 20.0)
            .step("a package", [](Driver& d) { return makePackage(d, "E2E Before"); })
            .step("double click", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
            .step("an edit",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 44.5}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0)
            .step("renamed in Finder", [](Driver& d) { return renamePackage(d, "E2E After"); })
            .waitFor("Studio follows", followsPackage, "the project open from the renamed package", 10.0)
            .check("the new name, one message, the edit still there",
                   [](Driver& d) -> std::optional<std::string> {
                       if (const std::string title = ui::shell::projectTitle(d.store().session, false); title != "E2E After") {
                           return "the project is called " + title;
                       }
                       const auto& notes = d.store().notifications.history;
                       const auto said = std::count_if(notes.begin(), notes.end(), [](const auto& n) {
                           return n.title.find("now called E2E After") != std::string::npos;
                       });
                       if (said != 1) {
                           return fmt::format("the message was given {} times", said);
                       }
                       return d.store().session.dirty() ? std::nullopt : std::optional<std::string>("the edit is gone");
                   })
            .capture("project-renamed")
            .key("save", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty() && !d.saving(); }, "the save to end", 15.0)
            .check("the save is in the renamed package and nowhere else",
                   [](Driver& d) -> std::optional<std::string> {
                       if (fs::exists(projectsFolder() / "E2E Before.avgen")) {
                           return std::string("a folder of the old name is there again");
                       }
                       return fileHas(fs::path(d.vars["package"]) / "Tide.json", "44.5");
                   })
            .step("four seconds of frames",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.start",
                                                {{"range", "0:4"}, {"fps", 12}, {"width", 320}, {"height", 180}, {"output", "png"},
                                                 {"path", "renders/moved"}, {"history", "seek"}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.start refused: " + err);
                      }
                      d.vars["movedJob"] = r.value("job", std::string{});
                      return StepResult::done();
                  },
                  30.0)
            .waitFor("it has begun",
                     [](Driver& d) {
                         return movedJob(d).value("framesDone", 0) > 0;
                     },
                     "the first frame", 60.0)
            .step("renamed again", [](Driver& d) { return renamePackage(d, "E2E Later"); })
            .waitFor("the render ends",
                     [](Driver& d) {
                         return movedJob(d).value("state", "") == "succeeded";
                     },
                     "the render to succeed", 90.0)
            .waitFor("Studio follows again", followsPackage, "the project open from the package renamed twice", 10.0)
            .check("every frame is in the package", [](Driver& d) -> std::optional<std::string> {
                std::error_code ec;
                int frames = 0;
                for (const auto& e : fs::directory_iterator(fs::path(d.vars["package"]) / "renders" / "moved", ec)) {
                    frames += e.path().extension() == ".png" ? 1 : 0;
                }
                if (frames != 48) {
                    return fmt::format("{} frames of 48 are in the package", frames);
                }
                return fs::exists(projectsFolder() / "E2E After.avgen") ? std::optional<std::string>("a folder of the old name is there again")
                                                                        : std::nullopt;
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.assistant-results-in-package", "project", "The assistant makes a still and a clip in a package, and their names in the chat lead to them");
        t.home()
            .screen("Create")
            .component("the assistant's renders, the names in its answer")
            .expect("both files are in the package's renders folder and in Results; a click on a name shows that result, also "
                    "after the package was renamed")
            .step("Home", atHome, 20.0)
            .step("a package", [](Driver& d) { return makePackage(d, "E2E Results"); })
            .step("double click", [](Driver& d) { return d.openFromFinder(d.vars["package"]); })
            .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the message", byId(kCreateThread, "##message"), "PACKAGE-RESULTS make a still and a clip")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("the answer",
                     [](Driver& d) {
                         const auto rows = d.create()->threadRows();
                         return !iterationRunning(d) && std::any_of(rows.begin(), rows.end(), [](const auto& r) {
                             return r.text.find("Both are ready") != std::string::npos;
                         });
                     },
                     "the closing message", 120.0)
            .check("both files are in the package",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* name : {"package-still.png", "package-clip.mp4"}) {
                           if (!fs::exists(fs::path(d.vars["package"]) / "renders" / name)) {
                               return std::string(name) + " is not in the package";
                           }
                       }
                       return std::nullopt;
                   })
            .waitFor("Results has both and the chat links them", resultsLinked, "two results and two links", 40.0)
            .capture("package-results")
            .step("click the still's name", [](Driver& d) { return clickResultLink(d, "package-still.png"); })
            .waitFor("the still is shown", [](Driver& d) { return d.create()->viewer().state().a == ub::jobOf(d, "package-still.png"); },
                     "the still in the viewer", 10.0)
            .step("renamed in Finder", [](Driver& d) { return renamePackage(d, "E2E Results Later"); })
            .waitFor("Studio follows", followsPackage, "the project open from the renamed package", 10.0)
            .waitFor("the names still lead there", resultsLinked, "two results and two links", 40.0)
            .step("click the clip's name", [](Driver& d) { return clickResultLink(d, "package-clip.mp4"); })
            .waitFor("the clip is shown", [](Driver& d) { return d.create()->viewer().state().a == ub::jobOf(d, "package-clip.mp4"); },
                     "the clip in the viewer", 10.0);
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.new-with-stems", "project", "New project: several audio files, one main track, the rest stems");
        t.home()
            .screen("Home, New Project, Overview")
            .component("New Project sheet: audio list")
            .expect("picking several files lists them with Remove; the one named like a full mix is the main track and the "
                    "person can change it; Create makes a project whose track is the main file and whose stems are the "
                    "others, the same stems Import stem would add")
            .step("Home", atHome, 20.0)
            .step("four short tones in the scratch Desktop",
                  [](Driver& d) {
                      const fs::path dir = projectsFolder().parent_path() / "E2E Stems";
                      std::error_code ec;
                      fs::create_directories(dir, ec);
                      std::string joined;
                      for (const char* name : {"kick.wav", "tide mix.wav", "bass.wav", "snare.wav"}) {
                          std::vector<float> samples(24000);
                          for (std::size_t i = 0; i < samples.size(); ++i) {
                              samples[i] = 0.3f * std::sin(0.05f * static_cast<float>(i));
                          }
                          if (!audio::AudioFile::fromInterleaved(samples, 1, 24000).writeWav(dir / name).has_value()) {
                              return StepResult::fail(std::string("could not write ") + name);
                          }
                          joined += (joined.empty() ? "" : "\n") + (dir / name).string();
                      }
                      d.vars["picked"] = joined;
                      return StepResult::done();
                  });
        fillNewProject(t, "E2E Stems Show");
        t.step("the audio files (the OS dialog's answer)",
               [](Driver& d) {
                   d.answerNextDialog(d.vars["picked"]);
                   return StepResult::done();
               })
            .click("Add...", byId(kNewProject, "Add...##music"))
            .frames("the answer arrives", 4)
            .check("all four are listed",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* name : {"kick.wav", "tide mix.wav", "bass.wav", "snare.wav"}) {
                           if (d.find(exactly(kNewProject, name)) == nullptr) {
                               return std::string(name) + " is not listed on the sheet; there: " + d.items().near(kNewProject);
                           }
                       }
                       // The "Main track" caption is plain text and ImGui's RadioButton reports no checked state to the
                       // item registry, so which file is the main track is proved after Create: the stems that land
                       // exclude the file chosen.
                       return std::nullopt;
                   })
            .click("make bass.wav the main track", exactly(kNewProject, "bass.wav"))
            .click("Remove snare.wav", withIndex(exactly(kNewProject, "Remove"), 3))
            .frames("it goes", 3)
            .check("snare is gone, the others stay",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.find(exactly(kNewProject, "snare.wav")) != nullptr) {
                           return std::string("snare.wav is still listed after Remove");
                       }
                       for (const char* name : {"kick.wav", "tide mix.wav", "bass.wav"}) {
                           if (d.find(exactly(kNewProject, name)) == nullptr) {
                               return std::string(name) + " went with it";
                           }
                       }
                       return std::nullopt;
                   })
            .click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (d.windowOpen(kProblem)) {
                          return StepResult::fail("a Problem sheet came up instead of the new project");
                      }
                      return d.projectOpen() ? StepResult::done() : StepResult::running("waiting for the new project");
                  },
                  30.0)
            .step("the stems are in",
                  [](Driver& d) {
                      std::string err;
                      const auto v = d.callTool("audio.list_stems", nlohmann::json::object(), &err);
                      if (!err.empty()) {
                          return StepResult::fail("audio.list_stems refused: " + err);
                      }
                      const auto stems = v.contains("stems") ? v.at("stems") : nlohmann::json::array();
                      if (stems.size() < 2) {
                          return StepResult::running("waiting for the stems");
                      }
                      if (stems.size() != 2) {
                          return StepResult::fail("expected two stems, got " + stems.dump());
                      }
                      std::string keys;
                      for (const auto& st : stems) {
                          keys += st.value("key", std::string{}) + "/" + st.value("role", std::string{}) + " ";
                      }
                      if (keys != "kick/other tide_mix/other ") {
                          return StepResult::fail("the stems are " + keys + ", not kick and tide_mix with the default role");
                      }
                      return StepResult::done(keys);
                  },
                  20.0)
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .check("the saved project has bass.wav as the track and the two stems",
                   [](Driver& d) -> std::optional<std::string> {
                       std::ifstream in(d.projectFile());
                       const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
                       if (!doc.is_object() || !doc.contains("assets")) {
                           return std::string("the project file has no assets");
                       }
                       const auto& assets = doc.at("assets");
                       // assets.audio is a file reference ({path, sha256, size}), not a bare string.
                       std::string track;
                       if (assets.contains("audio")) {
                           const auto& a = assets.at("audio");
                           track = a.is_string() ? a.get<std::string>() : a.value("path", std::string{});
                       }
                       if (track.find("bass") == std::string::npos) {
                           return "the project's track is '" + track + "', not bass.wav";
                       }
                       const std::size_t n = assets.contains("stems") ? assets.at("stems").size() : 0;
                       if (n != 2) {
                           return fmt::format("{} stems saved, expected 2", n);
                       }
                       return std::nullopt;
                   })
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0);
        backHome(t);
        out.push_back(t.take());
    }

    }

    // ADR-3203: the creative direction is typed on Overview, saved with the project and there when it is opened again.
    {
        T t("project.direction-reopen", "project", "Creative direction: typed on Overview, saved, closed, reopened from Recent");
        t.home()
            .screen("Home, New Project, Overview")
            .component("Creative direction boxes")
            .expect("a new project starts with empty boxes; text typed into one and an assistant's draft in another are in the "
                    "saved file with their status, and the project opens again with both, Yours and Draft")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "E2E Direction");
        const auto box = [](const char* key) { return byId("###studio-overview", std::string("##direction-") + key); };
        const auto word = [](const char* key) { return ui::studio::directionWord(key); };
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) { return d.projectOpen() ? StepResult::done() : StepResult::running("waiting for the new project"); },
                  30.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("boxes", [box](Driver& d) { return d.present(box("world")) && d.present(box("look")); }, "the boxes", 10.0)
            .check("a new project starts empty",
                   [word](Driver&) -> std::optional<std::string> {
                       for (const char* key : {"world", "mood", "look", "movement", "avoid"}) {
                           if (word(key) != "Empty") {
                               return std::string(key) + " is not empty in a new project";
                           }
                       }
                       return std::nullopt;
                   })
            .type("type into World", box("world"), "a drowned city")
            .click("leave the box (click the Look box)", box("look"))
            .step("an assistant's draft for Mood",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callAssistantTool("project.set_creative_direction", {{"mood", "wistful, then hopeful"}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("the draft was refused: " + err);
                  })
            .waitFor("both show", [word](Driver&) { return word("world") == "Yours" && word("mood") == "Draft"; },
                     "World Yours and Mood Draft", 8.0)
            .key("Escape", "Escape")
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .check("the file holds both with their status",
                   [](Driver& d) -> std::optional<std::string> {
                       std::ifstream in(d.projectFile());
                       const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
                       if (!doc.is_object() || !doc.contains("creativeDirection")) {
                           return std::string("no creativeDirection in the saved project");
                       }
                       const auto& block = doc.at("creativeDirection");
                       if (block.at("world").value("status", std::string{}) != "yours" ||
                           block.at("mood").value("status", std::string{}) != "draft" || block.contains("look")) {
                           return "the saved block is wrong: " + block.dump();
                       }
                       return std::nullopt;
                   })
            .step("File > Close Project", closeProject)
            .waitFor("Home", [](Driver& d) { return !d.projectOpen() && d.windowOpen(kHome); }, "Home", 10.0)
            .click("reopen from Recent (the newest row)", byId(kHome, "##recent"))
            .waitFor("open again", [](Driver& d) { return d.projectOpen(); }, "the project to open from Recent", 30.0)
            .step("go to Overview", [](Driver& d) { return goToWorkspace(d, "Overview", "overview"); })
            .waitFor("the boxes show it", [word](Driver&) { return word("world") == "Yours" && word("mood") == "Draft"; },
                     "World Yours and Mood Draft after reopening", 10.0)
            .check("Keep is enabled for the draft only",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto keep = [&](const char* key) { return d.find(byId("###studio-overview", std::string("Keep##direction-") + key)); };
                       if (keep("mood") == nullptr || keep("mood")->disabled) {
                           return std::string("Keep is disabled for the reopened draft");
                       }
                       if (keep("world") == nullptr || !keep("world")->disabled) {
                           return std::string("Keep is enabled for the person's text");
                       }
                       return std::nullopt;
                   })
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0);
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.name-taken", "project", "New Project with a name already used in that folder asks for another");
        t.home()
            .screen("Home, New Project")
            .component("New Project sheet, name collision")
            .expect("Create with a taken name does not overwrite the existing project; Studio says the name is taken")
            .tag("last")
            .step("Home", atHome, 20.0)
            .step("the earlier project is there",
                  [](Driver& d) {
                      const fs::path f = projectsFolder() / (std::string(kShowName) + ".avgen") / (std::string(kShowName) + ".json");
                      std::error_code ec;
                      if (!fs::exists(f, ec)) {
                          return StepResult::skip("needs project.create-save-reopen's project");
                      }
                      d.vars["file"] = f.string();
                      d.setNum("mtime", static_cast<double>(fs::last_write_time(f, ec).time_since_epoch().count()));
                      return StepResult::done();
                  });
        fillNewProject(t, kShowName);
        t.click("Create", exactly(kNewProject, "Create"))
            .frames("Studio answers", 20)
            .step("Studio says the name is taken",
                  [](Driver& d) {
                      if (d.projectOpen()) {
                          return StepResult::fail("Studio opened a project for a name that is taken");
                      }
                      if (d.windowOpen(kAsk) || d.windowOpen(kNewProject) || d.windowOpen(kProblem)) {
                          return StepResult::done();
                      }
                      return StepResult::running("waiting for a question, the sheet or a problem");
                  },
                  10.0)
            .capture("project-name-taken")
            .check("the existing project is untouched",
                   [](Driver& d) -> std::optional<std::string> {
                       std::error_code ec;
                       const double now = static_cast<double>(
                           fs::last_write_time(d.vars["file"], ec).time_since_epoch().count());
                       if (now != d.num("mtime")) {
                           return std::string("the existing project's file was rewritten");
                       }
                       return std::nullopt;
                   })
            .step("back out (Cancel / Escape until Home)",
                  [](Driver& d) {
                      if (!d.anyModal()) {
                          return StepResult::done();
                      }
                      if (d.present(exactly("", "Cancel"))) {
                          return d.click(exactly("", "Cancel"));
                      }
                      return d.key("Escape");
                  })
            .waitFor("nothing up", [](Driver& d) { return !d.anyModal(); }, "the dialogs to close", 5.0);
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.invalid-names", "project", "New Project refuses names it cannot use, and says why");
        t.home()
            .screen("Home, New Project")
            .component("New Project sheet, name field, Create gate")
            .expect("Create stays disabled for an empty name, a leading dot, / \\ :, and over 120 characters")
            .tag("inputs")
            .step("Home", atHome, 20.0)
            .click("New project...", exactly(kHome, "New project..."))
            .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
            .step("a folder",
                  [](Driver& d) {
                      std::error_code ec;
                      fs::create_directories(projectsFolder(), ec);
                      d.answerNextDialog(projectsFolder().string());
                      return StepResult::done();
                  })
            .click("Choose... (location)", byId(kNewProject, "Choose...##location"));
        const std::vector<std::pair<std::string, std::string>> bad{
            {"empty", ""},          {"spaces", "   "},   {"leading dot", ".hidden"},
            {"slash", "a/b"},       {"colon", "a:b"},    {"backslash", "a\\b"},
            {"too long", std::string(130, 'x')},
        };
        for (const auto& [what, name] : bad) {
            t.type("name: " + what, byId(kNewProject, "##name"), name)
                .frames("gate", 2)
                .check("Create is disabled for " + what, [what](Driver& d) -> std::optional<std::string> {
                    const Item* c = d.find(exactly(kNewProject, "Create"));
                    if (c == nullptr) {
                        return std::string("no Create button");
                    }
                    if (!c->disabled) {
                        return fmt::format("Create is enabled for a name that is {}", what);
                    }
                    return std::nullopt;
                });
        }
        t.type("a good name", byId(kNewProject, "##name"), "Fine Name")
            .frames("gate", 2)
            .check("Create is enabled for a good name", [](Driver& d) -> std::optional<std::string> {
                const Item* c = d.find(exactly(kNewProject, "Create"));
                if (c == nullptr || c->disabled) {
                    return std::string("Create is not enabled for \"Fine Name\" with a folder chosen");
                }
                return std::nullopt;
            })
            .click("Cancel", exactly(kNewProject, "Cancel"))
            .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
            .check("nothing was created", [](Driver& d) -> std::optional<std::string> {
                std::error_code ec;
                if (fs::exists(projectsFolder() / "Fine Name", ec)) {
                    return std::string("Cancel still created \"Fine Name\"");
                }
                return std::nullopt;
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        // The unsaved-changes question's other answers (Cancel is dialogs.unsaved-prompt).
        T t("project.unsaved-dont-save", "project", "Close with unsaved changes: Don't Save closes without writing");
        t.home()
            .screen("Unsaved changes")
            .component("Close Project, unsaved-changes dialog")
            .expect("Don't Save closes the project and leaves the file on disk as it was")
            .tag("last")
            .step("Home", atHome, 20.0)
            .step("the earlier project is there",
                  [](Driver& d) {
                      const fs::path f = projectsFolder() / (std::string(kShowName) + ".avgen") / (std::string(kShowName) + ".json");
                      std::error_code ec;
                      if (!fs::exists(f, ec)) {
                          return StepResult::skip("needs project.create-save-reopen's project");
                      }
                      d.vars["file"] = f.string();
                      return StepResult::done();
                  })
            .click("open it from Recent (the newest row)", byId(kHome, "##recent"))
            .waitFor("open", [](Driver& d) { return d.projectOpen(); }, "the project to open", 30.0)
            .step("an edit (field of view 52.75)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 52.75}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the edit to show", 5.0)
            .step("File > Close Project", closeProject)
            .waitFor("the question", [](Driver& d) { return d.windowOpen(kAsk); }, "the unsaved-changes question", 5.0)
            .click("Don't Save", exactly(kAsk, "Don't save"))
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .check("the file was not written", [](Driver& d) -> std::optional<std::string> {
                if (!fileHas(d.vars["file"], "52.75")) {
                    return std::string("Don't Save wrote the edit to disk");
                }
                return std::nullopt;
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.unsaved-save", "project", "Close with unsaved changes: Save writes, then closes");
        t.home()
            .screen("Unsaved changes")
            .component("Close Project, unsaved-changes dialog")
            .expect("Save writes the edit to the project's file and closes it")
            .tag("last")
            .step("Home", atHome, 20.0)
            .step("the earlier project is there",
                  [](Driver& d) {
                      const fs::path f = projectsFolder() / (std::string(kShowName) + ".avgen") / (std::string(kShowName) + ".json");
                      std::error_code ec;
                      if (!fs::exists(f, ec)) {
                          return StepResult::skip("needs project.create-save-reopen's project");
                      }
                      d.vars["file"] = f.string();
                      return StepResult::done();
                  })
            .click("open it from Recent (the newest row)", byId(kHome, "##recent"))
            .waitFor("open", [](Driver& d) { return d.projectOpen(); }, "the project to open", 30.0)
            .step("an edit (field of view 63.5)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 63.5}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the edit to show", 5.0)
            .key("Cmd+Shift+W (Close Project)", "Cmd+Shift+W")
            .waitFor("the question", [](Driver& d) { return d.windowOpen(kAsk); }, "the unsaved-changes question", 5.0)
            .click("Save", exactly(kAsk, "Save"))
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to save and close", 15.0)
            .check("the edit is on disk", [](Driver& d) { return fileHas(d.vars["file"], "63.5"); });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.speed-check-holds-the-picture", "project",
            "The canvas holds still while the speed is measured, and moves again when the person looks around");
        t.home()
            .screen("Create, Inspect, status bar")
            .component("the viewport, the status bar, the engine agent's speed measurement")
            .expect("while a measurement runs, the world is not drawn and the status bar says \"Paused while measuring "
                    "speed\"; it draws again when the run ends; scrolling over the viewport during a run draws again at "
                    "once and the run counts as shared")
            .tag("real-input")
            .tag("ai")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Speed Check");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      return d.projectOpen() ? StepResult::done(d.projectFile().string())
                                             : StepResult::running("waiting for the new project");
                  },
                  30.0)
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kCreateThread, "##message"), "Measure how fast the scene runs")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("measuring", [](Driver& d) { return d.speedRunning(); }, "the measurement to start", 30.0)
            .step("Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("the viewport arrives", 10)
            .step("note the pictures drawn", [](Driver& d) {
                d.vars["drawn"] = std::to_string(d.worldFramesDrawn());
                return StepResult::done();
            })
            .frames("a while", 60)
            .check("the picture is held", [](Driver& d) -> std::optional<std::string> {
                if (!d.speedRunning()) {
                    return std::string("the measurement ended before the check could be made");
                }
                if (!d.worldPausedForSpeed() || std::to_string(d.worldFramesDrawn()) != d.vars["drawn"]) {
                    return "the world was drawn during the measurement: " + d.vars["drawn"] + " then " +
                           std::to_string(d.worldFramesDrawn());
                }
                return std::nullopt;
            })
            .capture("speed-check-paused")
            .waitFor("the request ended", [](Driver& d) { return !d.speedRunning() && !iterationRunning(d); },
                     "the measurement to finish", 150.0)
            .check("it did not have to share", [](Driver& d) -> std::optional<std::string> {
                return d.lastSpeedRunShared() ? std::optional<std::string>("the held run says it shared the GPU")
                                              : std::nullopt;
            })
            .waitFor("the picture moves again",
                     [](Driver& d) { return std::to_string(d.worldFramesDrawn()) != d.vars["drawn"]; },
                     "the world to be drawn after the measurement", 5.0)
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request again", byId(kCreateThread, "##message"), "Measure how fast the scene runs")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("measuring", [](Driver& d) { return d.speedRunning(); }, "the second measurement to start", 30.0)
            .step("Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("the viewport arrives", 10)
            .check("held before the person looks around", [](Driver& d) -> std::optional<std::string> {
                return d.worldPausedForSpeed() ? std::nullopt
                                               : std::optional<std::string>("the world is not held in Inspect");
            })
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("scroll to zoom", [](Driver& d) {
                d.vars["drawn"] = std::to_string(d.worldFramesDrawn());
                const auto c = d.canvasCentre();
                return d.scroll(c[0], c[1], 2.0f);
            })
            .frames("a few frames", 10)
            .check("the picture is drawn again", [](Driver& d) -> std::optional<std::string> {
                if (!d.speedRunning()) {
                    return std::string("the measurement ended before the check could be made");
                }
                if (d.worldPausedForSpeed() || std::to_string(d.worldFramesDrawn()) == d.vars["drawn"]) {
                    return std::string("the camera moved and the world is still held");
                }
                return std::nullopt;
            })
            .waitFor("the measurement ended", [](Driver& d) { return !d.speedRunning(); }, "it to finish", 150.0)
            .check("it says it shared", [](Driver& d) -> std::optional<std::string> {
                return d.lastSpeedRunShared() ? std::nullopt
                                              : std::optional<std::string>("a run that was drawn over says it was alone");
            })
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .waitFor("the request ended", [](Driver& d) { return !iterationRunning(d); }, "the request to finish", 30.0)
            .cleanup("the notifications cleared", [](Driver& d) {
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.speed-check-lets-go-for-an-output", "project",
            "Opening an output while the speed is measured draws the picture again at once");
        t.home()
            .screen("Show setup, status bar")
            .component("Start projection, the viewport, the engine agent's speed measurement")
            .expect("while a measurement holds the picture, opening the projection draws the world again, the status "
                    "line goes, and the run counts as shared")
            .tag("real-input")
            .tag("ai")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Speed Output");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      return d.projectOpen() ? StepResult::done(d.projectFile().string())
                                             : StepResult::running("waiting for the new project");
                  },
                  30.0)
            .step("one screen, windowed", [](Driver& d) {
                d.chooseWindowedProjection();
                return StepResult::done();
            })
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kCreateThread, "##message"), "Measure how fast the scene runs")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("measuring", [](Driver& d) { return d.speedRunning(); }, "the measurement to start", 30.0)
            .step("Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("the viewport arrives", 10)
            .check("the picture is held", [](Driver& d) -> std::optional<std::string> {
                if (!d.speedRunning()) {
                    return std::string("the measurement ended before the check could be made");
                }
                return d.worldPausedForSpeed() ? std::nullopt
                                               : std::optional<std::string>("the world is not held before the output opens");
            })
            // "Add output" in Advanced is locked while an agent works; the projection is the output a person can open.
            .click("the Perform menu", [] { Query q = in(kProjectBar, "##perform-menu"); q.fullLabel = true; return q; }())
            .frames("open", 4)
            .click("Show setup", in("##Popup_", "Show setup"))
            .frames("settle", 8)
            .step("note the pictures drawn", [](Driver& d) {
                d.vars["drawn"] = std::to_string(d.worldFramesDrawn());
                return StepResult::done();
            })
            .click("Start projection", in("###setup.body", "Start projection"))
            .frames("the window opens", 20)
            .check("the picture is drawn again", [](Driver& d) -> std::optional<std::string> {
                if (!d.speedRunning()) {
                    return std::string("the measurement ended before the check could be made");
                }
                if (!d.projecting()) {
                    return std::string("the projection did not open");
                }
                if (d.worldPausedForSpeed() || std::to_string(d.worldFramesDrawn()) == d.vars["drawn"]) {
                    return "an output is open and the world is still held: " + d.vars["drawn"] + " then " +
                           std::to_string(d.worldFramesDrawn());
                }
                return std::nullopt;
            })
            .click("Stop projection", in("###setup.body", "Stop projection"))
            .waitFor("the measurement ended", [](Driver& d) { return !d.speedRunning(); }, "it to finish", 150.0)
            .check("it says it shared", [](Driver& d) -> std::optional<std::string> {
                return d.lastSpeedRunShared() ? std::nullopt
                                              : std::optional<std::string>("a run that was drawn over says it was alone");
            })
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .waitFor("the request ended", [](Driver& d) { return !iterationRunning(d); }, "the request to finish", 30.0)
            .cleanup("the notifications cleared", [](Driver& d) {
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.save-off-frame", "project",
            "Cmd+S keeps Studio drawing and says Saving... until the files are written; closing waits for it");
        t.home()
            .screen("status bar, Close Project")
            .component("Cmd+S, the status bar, Close Project, the problem sheet")
            .expect("while a save is being written the status says Saving..., the project is still unsaved and Studio "
                    "keeps drawing; a second Cmd+S and Close Project wait for it and no question is asked; a save "
                    "that fails stops the close, says why and leaves the file as it was")
            .tag("real-input")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Off Frame Save");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (!d.projectOpen()) {
                          return StepResult::running("waiting for the new project");
                      }
                      d.vars["file"] = d.projectFile().string();
                      return StepResult::done();
                  },
                  30.0)
            .step("an edit (field of view 63.5)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 63.5}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the edit to show", 5.0)
            .step("hold the write", [](Driver& d) {
                d.holdSaves();
                return StepResult::done();
            })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saving", [](Driver& d) { return d.saving(); }, "the save to be written off the frame", 5.0)
            .frames("Studio goes on", 30)
            .check("not yet saved", [](Driver& d) -> std::optional<std::string> {
                if (!d.saving() || !d.store().session.dirty()) {
                    return std::string("the project says it is saved before the files are written");
                }
                if (!fileHas(d.vars["file"], "63.5")) {
                    return std::string("the file was written while the write was held");
                }
                return std::nullopt;
            })
            .capture("save-off-frame-saving")
            .step("the write ends", [](Driver& d) {
                d.releaseSaves();
                return StepResult::done();
            })
            .waitFor("saved", [](Driver& d) { return !d.saving() && !d.store().session.dirty(); },
                     "the project to say it is saved", 10.0)
            .check("on disk", [](Driver& d) { return fileHas(d.vars["file"], "63.5"); })
            .step("an edit (field of view 47.5)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 47.5}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the edit to show", 5.0)
            .step("hold a write that will fail", [](Driver& d) {
                d.holdSaves("the disk is full");
                return StepResult::done();
            })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saving", [](Driver& d) { return d.saving(); }, "the save to start", 5.0)
            .key("Cmd+Shift+W (Close Project)", "Cmd+Shift+W")
            .frames("Studio goes on", 20)
            .step("the write fails", [](Driver& d) {
                d.releaseSaves();
                return StepResult::done();
            })
            .waitFor("why", [](Driver& d) { return d.windowOpen(kProblem); }, "Studio to say why", 10.0)
            .check("nothing closed, nothing lost", [](Driver& d) -> std::optional<std::string> {
                if (!d.projectOpen() || !d.store().session.dirty()) {
                    return std::string("a failed save closed the project or said it was saved");
                }
                if (!fileHas(d.vars["file"], "47.5")) {
                    return std::string("the failed save changed the file");
                }
                return std::nullopt;
            })
            .click("Close", exactly(kProblem, "Close"))
            .frames("settle", 6)
            .step("hold the write", [](Driver& d) {
                d.holdSaves();
                return StepResult::done();
            })
            .key("Cmd+S", "Cmd+S")
            .waitFor("saving", [](Driver& d) { return d.saving(); }, "the save to start", 5.0)
            .key("Cmd+Shift+W (Close Project)", "Cmd+Shift+W")
            .frames("Studio goes on", 20)
            .check("waiting, without a question", [](Driver& d) -> std::optional<std::string> {
                if (!d.projectOpen() || d.windowOpen(kAsk) || !d.saving()) {
                    return std::string("the close did not wait for the save");
                }
                return std::nullopt;
            })
            .step("the write ends", [](Driver& d) {
                d.releaseSaves();
                return StepResult::done();
            })
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close by itself", 10.0)
            .check("on disk", [](Driver& d) { return fileHas(d.vars["file"], "47.5"); })
            .cleanup("nothing held, notifications cleared", [](Driver& d) {
                d.releaseSaves();
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.agent-edits-unsaved", "project",
            "A Create request's edits make the project unsaved while the request runs");
        t.home()
            .screen("Create")
            .component("the project's unsaved flag, the engine agent")
            .expect("the engine agent adds a node and, a few seconds later, sets the field of view during a Create request; "
                    "once the node is in the scene and before the request ends, the project says it has unsaved changes")
            .tag("real-input")
            .tag("ai")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Agent Dirty");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      return d.projectOpen() ? StepResult::done(d.projectFile().string())
                                             : StepResult::running("waiting for the new project");
                  },
                  30.0)
            .check("not dirty when new", [](Driver& d) -> std::optional<std::string> {
                return d.store().session.dirty() ? std::optional<std::string>("a project just created says it has unsaved changes")
                                                 : std::nullopt;
            })
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kCreateThread, "##message"), "Add a boulder and widen the view")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("the agent's node is in the scene", [](Driver& d) { return d.sceneHasNode("e2e_boulder"); },
                     "the engine agent to add the boulder", 30.0)
            .check("the request is still running", [](Driver& d) -> std::optional<std::string> {
                return iterationRunning(d) ? std::nullopt
                                           : std::optional<std::string>("the request ended before the check could be made");
            })
            .waitFor("the project says it is edited", [](Driver& d) { return d.store().session.dirty(); },
                     "the agent's edit to mark the project unsaved", 3.0)
            .waitFor("the request ended", [](Driver& d) { return !iterationRunning(d); }, "the request to finish", 30.0)
            .cleanup("the notifications cleared", [](Driver& d) {
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.autosave-after-iteration", "project",
            "A Create iteration that edits ends with the project saved, and its undo history intact");
        t.home()
            .screen("Create, status bar")
            .component("the project's file, the unsaved flag, the engine agent, Edit > Undo, Close Project")
            .expect("the engine agent edits during a Create request; when it ends the project is written to its file with "
                    "the edit and says it has no unsaved changes, with no Save As dialog; Cmd+Z takes the request back "
                    "(so the history survived the save) and the project is unsaved again, so closing asks")
            .tag("real-input")
            .tag("ai")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Autosave Show");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (!d.projectOpen()) {
                          return StepResult::running("waiting for the new project");
                      }
                      d.vars["file"] = d.projectFile().string();
                      return StepResult::done();
                  },
                  30.0)
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("note the dialogs so far", [](Driver& d) {
                d.vars["dialogs"] = std::to_string(d.dialogsAsked());
                return StepResult::done();
            })
            .type("the request", byId(kCreateThread, "##message"), "Add a boulder and widen the view")
            .click("Send", exactly(kCreateThread, "Send"))
            .waitFor("the agent's node is in the scene", [](Driver& d) { return d.sceneHasNode("e2e_boulder"); },
                     "the engine agent to add the boulder", 30.0)
            .waitFor("the request ended", [](Driver& d) { return !iterationRunning(d); }, "the request to finish", 30.0)
            .waitFor("the edit is on disk", [](Driver& d) { return !fileHas(d.vars["file"], "41.25").has_value(); },
                     "the project to be saved when the request ended", 20.0)
            .waitFor("not unsaved", [](Driver& d) { return !d.store().session.dirty(); },
                     "the project to say it is saved", 10.0)
            .check("no question and no dialog came up", [](Driver& d) -> std::optional<std::string> {
                if (d.windowOpen(kAsk) || d.windowOpen(kProblem)) {
                    return std::string("a question or a problem sheet came up while the project saved itself");
                }
                if (std::to_string(d.dialogsAsked()) != d.vars["dialogs"]) {
                    return std::string("a file dialog was asked for");
                }
                return std::nullopt;
            })
            .check("the history survived the save", [](Driver& d) -> std::optional<std::string> {
                return d.undoDepth() >= 1 ? std::nullopt : std::optional<std::string>("the undo history is empty after the save");
            })
            .step("Edit > Undo", [](Driver& d) { return openMenuItem(d, "Edit", "Undo"); })
            .waitFor("the project is unsaved again", [](Driver& d) { return d.store().session.dirty(); },
                     "the undo to leave the project different from the file", 5.0)
            .step("File > Close Project", closeProject)
            .waitFor("the question", [](Driver& d) { return d.windowOpen(kAsk); }, "the unsaved-changes question", 5.0)
            .click("Don't Save", exactly(kAsk, "Don't save"))
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .cleanup("the notifications cleared", [](Driver& d) {
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.autosave-with-cursor-in-message", "project",
            "A half-typed message with the cursor in it does not hold autosave back, and is left as it was");
        t.home()
            .screen("Create")
            .component("the message box, the project's file")
            .expect("with an edit unsaved, half a message in the box and the cursor left in the middle of it, nothing "
                    "held and no request running, the project's file is written once the interval is up; the text, the "
                    "cursor and the keyboard stay as they were")
            .tag("real-input")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Autosave Cursor");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (!d.projectOpen()) {
                          return StepResult::running("waiting for the new project");
                      }
                      d.vars["file"] = d.projectFile().string();
                      return StepResult::done();
                  },
                  30.0)
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            // A person's autosave follows the project from the moment it opens; one that first looks after the edit takes
            // it as already written.
            .step("autosave on before the edit", [](Driver& d) {
                d.autosaveEvery(3600.0);
                return StepResult::done();
            })
            .frames("autosave follows the project", 5)
            .step("an edit (field of view 41.25, through the engine)",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 41.25}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0)
            .type("half a message", byId(kCreateThread, "##message"), "half a thought")
            .key("Left", "Left")
            .key("Left", "Left")
            .key("Left", "Left")
            .step("autosave every second", [](Driver& d) {
                d.autosaveEvery(1.0);
                return StepResult::done();
            })
            .waitFor("the edit is on disk, with the cursor still in the box",
                     [](Driver& d) { return !fileHas(d.vars["file"], "41.25").has_value(); },
                     "the project itself to be saved", 20.0)
            .step("autosave off", [](Driver& d) {
                d.autosaveEvery(0.0);
                return StepResult::done();
            })
            .check("the text is as it was", [](Driver& d) -> std::optional<std::string> {
                if (d.create() == nullptr || d.create()->draft() != "half a thought") {
                    return std::string("the half-typed message changed");
                }
                return std::nullopt;
            })
            .step("type where the cursor was left", [](Driver& d) { return d.typeText("X"); })
            .check("the keyboard and the cursor stayed", [](Driver& d) -> std::optional<std::string> {
                if (d.create()->draft() != "half a thouXght") {
                    return fmt::format("typing after the save gave \"{}\"", d.create()->draft());
                }
                return std::nullopt;
            })
            .step("File > Close Project", closeProject)
            .waitFor("the question or Home",
                     [](Driver& d) { return d.windowOpen(kAsk) || !d.projectOpen(); }, "the project to close", 10.0)
            .step("Don't Save, if asked", [](Driver& d) {
                return d.windowOpen(kAsk) ? d.click(exactly(kAsk, "Don't save")) : StepResult::done();
            })
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .cleanup("autosave off and the notifications cleared", [](Driver& d) {
                d.autosaveEvery(0.0);
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.autosave-settings", "project", "Autosave is on by default and its switch and interval are kept");
        t.home()
            .screen("Settings > General")
            .component("Save automatically, Every")
            .expect("Settings shows the switch, on, and the interval; clicking the switch saves it as off and the "
                    "interval stays on screen; clicking again saves it as on")
            .tag("real-input")
            .step("Home", atHome, 20.0)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettingsWindow); }, "Settings", 3.0)
            .check("the interval is there",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.present(byId(kSettingsWindow, "##autosave-minutes"))
                                  ? std::nullopt
                                  : std::optional<std::string>("no interval field");
                   })
            .click("Save automatically", byId(kSettingsWindow, "##save-automatically"))
            .waitFor("saved as off", [](Driver&) { return savedAutosave() == "false"; }, "settings.json", 10.0)
            .check("the interval is still there",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.present(byId(kSettingsWindow, "##autosave-minutes"))
                                  ? std::nullopt
                                  : std::optional<std::string>("the interval field was hidden");
                   })
            .click("Save automatically again", byId(kSettingsWindow, "##save-automatically"))
            .waitFor("saved as on", [](Driver&) { return savedAutosave() == "true"; }, "settings.json", 10.0)
            .step("close Settings", closeSettingsWithButton)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettingsWindow); }, "Settings to close",
                     5.0);
        backHome(t);
        out.push_back(t.take());
    }

    {
        // A killed app cannot be staged inside one run: the copy a request wrote is put back after the run that wrote it
        // has removed it, which is what a kill leaves. The kill itself is covered by the unit tests.
        T t("project.autosave-recovery", "project",
            "Work copied during a request is offered at the next open and comes back unsaved");
        t.home()
            .screen("Create; the question on open")
            .component("the recovery copy, Open the Recovered Version")
            .expect("while a request runs only the recovery copy is written; with that copy left beside the project, "
                    "opening asks which to open, and the recovered one has the agent's node and is unsaved")
            .tag("real-input")
            .tag("ai")
            .tag("last")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Recovery Show");
        t.click("Create", exactly(kNewProject, "Create"))
            .step("the project opens",
                  [](Driver& d) {
                      if (!d.projectOpen()) {
                          return StepResult::running("waiting for the new project");
                      }
                      d.vars["file"] = d.projectFile().string();
                      d.autosaveEvery(0.01);
                      return StepResult::done();
                  },
                  30.0)
            .step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the request", byId(kCreateThread, "##message"), "Add a boulder and widen the view")
            .click("Send", exactly(kCreateThread, "Send"))
            .step("the copy is written while the request runs",
                  [](Driver& d) {
                      const fs::path file = d.vars["file"];
                      const fs::path copy = file.parent_path() / (file.stem().string() + ".recovery.json");
                      if (fileHas(copy, "e2e_boulder")) {
                          return StepResult::running("waiting for the recovery copy");
                      }
                      std::error_code ec;
                      fs::copy_file(copy, copy.string() + ".kept", fs::copy_options::overwrite_existing, ec);
                      return ec ? StepResult::fail(ec.message()) : StepResult::done();
                  },
                  30.0)
            .waitFor("the request ended", [](Driver& d) { return !iterationRunning(d); }, "the request to finish", 30.0)
            .step("autosave off", [](Driver& d) {
                d.autosaveEvery(0.0);
                return StepResult::done();
            })
            .step("File > Close Project", closeProject)
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .step("leave the copy as a killed run would",
                  [](Driver& d) {
                      const fs::path file = d.vars["file"];
                      const fs::path copy = file.parent_path() / (file.stem().string() + ".recovery.json");
                      std::error_code ec;
                      fs::rename(copy.string() + ".kept", copy, ec);
                      fs::last_write_time(copy, fs::file_time_type::clock::now() + std::chrono::seconds(2), ec);
                      return ec ? StepResult::fail(ec.message()) : StepResult::done();
                  })
            .click("open it from Recent (the newest row)", byId(kHome, "##recent"))
            .waitFor("the question", [](Driver& d) { return d.windowOpen(kAsk); }, "which version to open", 10.0)
            .click("Open the recovered version", exactly(kAsk, "Open the recovered version"))
            .waitFor("the node is back and the project is unsaved",
                     [](Driver& d) {
                         return d.projectOpen() && d.sceneHasNode("e2e_boulder") && d.store().session.dirty();
                     },
                     "the recovered scene", 30.0)
            .step("File > Close Project", closeProject)
            .waitFor("the question again", [](Driver& d) { return d.windowOpen(kAsk); }, "the unsaved question", 5.0)
            .click("Don't Save", exactly(kAsk, "Don't save"))
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .cleanup("autosave off and the notifications cleared", [](Driver& d) {
                d.autosaveEvery(0.0);
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        T t("project.save-during-import", "project",
            "Cmd+S while a new project is still importing its music says that nothing was saved");
        t.home()
            .screen("Home > New project...")
            .component("Save, toasts")
            .expect("pressing Cmd+S while a long song is being imported and analysed raises a toast naming what is busy")
            .tag("real-input")
            .step("Home", atHome, 20.0);
        fillNewProject(t, "Import Show");
        t.step("a long song (the OS dialog's answer)",
               [](Driver& d) {
                   std::error_code ec;
                   const fs::path file = projectsFolder() / "long take.wav";
                   fs::create_directories(file.parent_path(), ec);
                   std::vector<float> samples(static_cast<std::size_t>(48000) * 600 * 2);
                   for (std::size_t i = 0; i < samples.size(); ++i) {
                       samples[i] = 0.2f * static_cast<float>((i * 2654435761u) % 1000) / 1000.0f - 0.1f;
                   }
                   if (!audio::AudioFile::fromInterleaved(samples, 2, 48000).writeWav(file).has_value()) {
                       return StepResult::fail("could not write the file");
                   }
                   d.answerNextDialog(file.string());
                   return StepResult::done();
               },
               60.0)
            .click("Add...", byId(kNewProject, "Add...##music"))
            .frames("the answer arrives", 4)
            .click("Create", exactly(kNewProject, "Create"))
            .key("Cmd+S", "Cmd+S")
            .waitFor("it says why",
                     [](Driver& d) {
                         return toasted(d, "Not saved: Studio is still creating a project. Try again when it finishes.");
                     },
                     "the toast", 10.0)
            .step("the project is made and saved",
                  [](Driver& d) {
                      return d.projectOpen() && !d.store().session.dirty()
                                 ? StepResult::done()
                                 : StepResult::running("waiting for the new project");
                  },
                  120.0)
            .cleanup("the notifications cleared", [](Driver& d) {
                d.store().clearNotifications();
                return StepResult::done();
            });
        backHome(t);
        out.push_back(t.take());
    }

    {
        // ADR-3072: opening a big project keeps Studio drawing. The project is made big enough here that its first open
        // takes seconds (a two-minute song, four two-minute stems and a sonic block, analysed cold): before the
        // background open, those seconds were one frame that never came; now they are frames, with the stage named.
        T t("project.open-keeps-drawing", "project",
            "Opening a big project keeps Studio drawing, and says what it is doing");
        t.home()
            .screen("Home, Open...")
            .component("Opening surface")
            .expect("while a big project opens, frames keep coming (the window is not frozen) and the Opening surface "
                    "names a preparing stage; then the project opens")
            .step("Home", atHome, 20.0)
            .step("a big project of its own",
                  [](Driver& d) {
                      const char* repo = std::getenv("AVGEN_E2E_REPO");
                      if (repo == nullptr || *repo == 0) {
                          return StepResult::skip("AVGEN_E2E_REPO is not set (tools/studio-e2e/run.sh sets it)");
                      }
                      const fs::path from = fs::path(repo) / "examples" / "audio-response-lab";
                      const fs::path to = projectsFolder() / "Big Show";
                      std::error_code ec;
                      fs::remove_all(to, ec);
                      fs::create_directories(to, ec);
                      for (const char* f : {"audio-response-lab.json", "audio-response-lab.scene.json"}) {
                          fs::copy_file(from / f, to / f, fs::copy_options::overwrite_existing, ec);
                          if (ec) {
                              return StepResult::fail("could not copy the fixture: " + ec.message());
                          }
                      }
                      // Two minutes of audio: noise under a click on every beat, a different seed per file, so each
                      // stem is its own analysis.
                      constexpr std::uint32_t kRate = 48000;
                      constexpr std::size_t kFrames = static_cast<std::size_t>(kRate) * 120;
                      const auto write = [&](const fs::path& file, std::uint32_t channels, std::uint64_t seed) {
                          std::vector<float> samples(kFrames * channels);
                          std::uint64_t x = seed * 0x9E3779B97F4A7C15ull + 1;
                          for (std::size_t i = 0; i < kFrames; ++i) {
                              x ^= x << 13;
                              x ^= x >> 7;
                              x ^= x << 17;
                              const float noise =
                                  static_cast<float>(static_cast<double>(x >> 11) * 0x1.0p-53) * 2.0f - 1.0f;
                              const float sinceBeat = static_cast<float>(i % (kRate / 2)) / static_cast<float>(kRate);
                              const float click = sinceBeat < 0.02f ? 0.8f * (1.0f - sinceBeat / 0.02f) : 0.0f;
                              for (std::uint32_t c = 0; c < channels; ++c) {
                                  samples[i * channels + c] = 0.1f * noise + click;
                              }
                          }
                          return audio::AudioFile::fromInterleaved(samples, channels, kRate).writeWav(file).has_value();
                      };
                      if (!write(to / "song.wav", 2, 1)) {
                          return StepResult::fail("could not write the song");
                      }
                      nlohmann::json stems = nlohmann::json::array();
                      for (int k = 1; k <= 4; ++k) {
                          const std::string name = fmt::format("stem{}.wav", k);
                          if (!write(to / name, 1, static_cast<std::uint64_t>(k) + 1)) {
                              return StepResult::fail("could not write " + name);
                          }
                          stems.push_back({{"file", name}, {"key", fmt::format("stem{}", k)}});
                      }
                      std::ifstream in(to / "audio-response-lab.json");
                      nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
                      in.close();
                      if (!doc.is_object()) {
                          return StepResult::fail("the fixture project is not JSON");
                      }
                      doc["assets"]["audio"] = "song.wav";
                      doc["assets"].erase("audioClips");
                      doc["assets"]["stems"] = stems;
                      if (!doc.contains("sonic")) {
                          doc["sonic"] = nlohmann::json::object();
                      }
                      const fs::path project = to / "Big Show.json";
                      std::ofstream(project) << doc.dump(2);
                      fs::remove(to / "audio-response-lab.json", ec);
                      d.vars["big"] = project.string();
                      d.setNum("openFrames", 0);
                      d.setNum("preparingFrames", 0);
                      d.setNum("worstGapMs", 0);
                      d.setNum("lastPreparingMs", -1);
                      d.vars["stage"] = "";
                      d.answerNextDialog(project.string());
                      return StepResult::done();
                  },
                  60.0)
            .click("Open...", exactly(kHome, "Open..."))
            .step("Studio keeps drawing while it opens",
                  [](Driver& d) {
                      using Clock = std::chrono::steady_clock;
                      const double nowMs =
                          std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
                      if (!d.projectOpen()) {
                          // One call of this step is one frame presented.
                          d.setNum("openFrames", d.num("openFrames") + 1);
                          const std::string stage = d.openingStage();
                          if (d.opening() && stage.starts_with("Preparing")) {
                              d.setNum("preparingFrames", d.num("preparingFrames") + 1);
                              d.vars["stage"] = stage;
                              if (d.num("lastPreparingMs") >= 0) {
                                  d.setNum("worstGapMs",
                                           std::max(d.num("worstGapMs"), nowMs - d.num("lastPreparingMs")));
                              }
                              d.setNum("lastPreparingMs", nowMs);
                          } else {
                              d.setNum("lastPreparingMs", -1);
                          }
                          return StepResult::running("waiting for the project to open");
                      }
                      d.note(fmt::format("{} frame(s) drawn while it opened, {} of them naming a preparing stage "
                                         "(last: '{}'); longest gap between those frames {:.0f} ms",
                                         d.num("openFrames"), d.num("preparingFrames"), d.vars["stage"],
                                         d.num("worstGapMs")));
                      if (d.num("preparingFrames") < 10) {
                          return StepResult::fail(fmt::format(
                              "only {} frame(s) were drawn while the project prepared ({} while it opened): the window "
                              "froze for the open instead of drawing while it loaded",
                              d.num("preparingFrames"), d.num("openFrames")));
                      }
                      if (d.num("worstGapMs") > 1000.0) {
                          return StepResult::fail(fmt::format("a {:.0f} ms gap between frames while it prepared: the "
                                                              "window stalled during the background open",
                                                              d.num("worstGapMs")));
                      }
                      return StepResult::done();
                  },
                  120.0)
            .check("the big project is the one open", [](Driver& d) -> std::optional<std::string> {
                if (d.projectFile().filename() != "Big Show.json") {
                    return "the open project is '" + d.projectFile().string() + "', not Big Show.json";
                }
                return std::nullopt;
            });
        backHome(t);
        out.push_back(t.take());
    }
    {
        constexpr const char* kSaveAs = "Save as a Project##studio";
        T t("project.save-as-elsewhere", "project",
            "Save As into another folder takes the files the scene names; with one missing it says so and Save keeps the work");
        t.home()
            .screen("Home, Save as a Project, Problem")
            .component("File > Save Project As")
            .expect("the copy has the file the scene names and Studio works in it; with that file gone Save As names it and "
                    "makes no folder, and Cmd+S still saves")
            .step("Home", atHome, 20.0)
            .step("a project whose scene, in a folder of its own, names a file in another",
                  [](Driver& d) {
                      const fs::path dir = projectsFolder() / "Far Scene";
                      std::error_code ec;
                      for (const char* old : {"Far Scene", "Far Copy.avgen", "Far Copy Two.avgen"}) {
                          fs::remove_all(projectsFolder() / old, ec);
                      }
                      fs::create_directories(dir / "scenes", ec);
                      fs::create_directories(dir / "entities", ec);
                      using nlohmann::json;
                      std::ofstream(dir / "entities" / "craft.profile.json") << R"({"format": "avgen-entity-profile", "seed": 7})";
                      std::ofstream(dir / "scenes" / "far.scene.json")
                          << json{{"format", "avgen-scene"},
                                  {"version", 1},
                                  {"nodes", json::array({json{{"name", "craft"}, {"kind", "group"}}})},
                                  {"entities", json::array({json{{"name", "craft"},
                                                                 {"node", "craft"},
                                                                 {"profile", "../entities/craft.profile.json"}}})}}
                                 .dump(2);
                      std::ofstream(dir / "Far Scene.json")
                          << json{{"format", "avgen-project"},
                                  {"version", 1},
                                  {"assets", {{"scene", {{"kind", "composition"}, {"path", "scenes/far.scene.json"}}}}}}
                                 .dump(2);
                      d.answerNextDialog((dir / "Far Scene.json").string());
                      return StepResult::done();
                  })
            .click("Open...", exactly(kHome, "Open..."))
            .waitFor("open", [](Driver& d) { return d.projectOpen(); }, "the project to open", 30.0);
        const auto saveAs = [&](const std::string& name) {
            t.key("Cmd+Shift+S", "Cmd+Shift+S")
                .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kSaveAs); }, "Save as a Project", 3.0)
                .type("name", byId(kSaveAs, "##save-as-name"), name)
                .step("the folder (the OS dialog's answer)",
                      [](Driver& d) {
                          d.answerNextDialog(projectsFolder().string());
                          return StepResult::done();
                      })
                .click("Choose... (location)", byId(kSaveAs, "Choose...##location"))
                .frames("the answer arrives", 4)
                .click("Save", exactly(kSaveAs, "Save"));
        };
        saveAs("Far Copy");
        t.step("Studio is in the copy",
               [](Driver& d) {
                   if (d.windowOpen(kProblem)) {
                       return StepResult::fail("Save As was refused: " + d.problemText());
                   }
                   return d.projectFile().filename() == "Far Copy.json" ? StepResult::done()
                                                                        : StepResult::running("waiting for the copy");
               },
               20.0)
            .check("the copy has the file, and the first project is as it was", [](Driver&) -> std::optional<std::string> {
                std::error_code ec;
                if (!fs::is_regular_file(projectsFolder() / "Far Copy.avgen" / "entities" / "craft.profile.json", ec)) {
                    return std::string("entities/craft.profile.json is not in the copy");
                }
                if (fs::exists(projectsFolder() / "Far Scene" / "Far Scene.scene.json", ec)) {
                    return std::string("Save As wrote a scene into the first project");
                }
                return std::nullopt;
            })
            .step("that file goes missing, and an edit",
                  [](Driver& d) {
                      std::error_code ec;
                      fs::remove(projectsFolder() / "Far Copy.avgen" / "entities" / "craft.profile.json", ec);
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 41.25}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0);
        saveAs("Far Copy Two");
        t.waitFor("the Problem sheet", [](Driver& d) { return d.windowOpen(kProblem); }, "Studio to say why", 20.0)
            .frames("it settles", 6)
            .capture("project-save-as-refused")
            .check("it names the file, says nothing changed and that Save works", [](Driver& d) -> std::optional<std::string> {
                const std::string text = d.problemText();
                for (const char* part : {"craft.profile.json", "nothing was changed", "Save still works"}) {
                    if (text.find(part) == std::string::npos) {
                        return fmt::format("the sheet does not say \"{}\": {}", part, text);
                    }
                }
                std::error_code ec;
                if (fs::exists(projectsFolder() / "Far Copy Two.avgen", ec)) {
                    return std::string("the refused copy left a folder behind");
                }
                if (d.projectFile().filename() != "Far Copy.json" || !d.store().session.dirty()) {
                    return std::string("the open project changed");
                }
                return std::nullopt;
            })
            .click("Close", exactly(kProblem, "Close"))
            .frames("it closes", 6)
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .check("the edit is on disk", [](Driver& d) { return fileHas(d.projectFile(), "41.25"); })
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0);
        backHome(t);
        out.push_back(t.take());
    }
    {
        // ADR-3413: the sheet, the second process and the notification, by real clicks. The fault this looks for: a copy that has
        // the work around the project in it, or a session that changed by making one.
        constexpr const char* kExport = "Export for Sharing##studio";
        const auto copyAt = [] { return projectsFolder() / "Shore to share.avgen"; };
        T t("project.export-for-sharing", "project",
            "Export for Sharing makes a copy with the edit that is not saved and without the work files, and the project stays open");
        t.home()
            .screen("Home, Export for Sharing")
            .component("File > Export for Sharing")
            .expect("the boxes are off; the copy has the edit, not the chat; Studio still has the project open and edited; the same name again "
                    "asks before it replaces")
            .step("Home", atHome, 20.0)
            .step("a project with work files around it",
                  [copyAt](Driver& d) {
                      const fs::path dir = projectsFolder() / "Shore";
                      std::error_code ec;
                      fs::remove_all(dir, ec);
                      fs::remove_all(copyAt(), ec);
                      fs::create_directories(dir / "art" / "tmp", ec);
                      fs::create_directories(dir / "renders", ec);
                      std::ofstream(dir / "art" / "tmp" / "work.txt") << "work";
                      std::ofstream(dir / "renders" / "shore.mp4") << "a video";
                      using nlohmann::json;
                      std::ofstream(dir / "Shore.scene.json")
                          << json{{"format", "avgen-scene"}, {"version", 1}, {"nodes", json::array({json{{"name", "rock"}, {"kind", "group"}}})}}.dump();
                      std::ofstream(dir / "Shore.json")
                          << json{{"format", "avgen-project"}, {"version", 1},
                                  {"assets", {{"scene", {{"kind", "composition"}, {"path", "Shore.scene.json"}}}}}}
                                 .dump();
                      d.answerNextDialog((dir / "Shore.json").string());
                      return StepResult::done();
                  })
            .click("Open...", exactly(kHome, "Open..."))
            .waitFor("open", [](Driver& d) { return d.projectOpen(); }, "the project to open", 30.0)
            .step("an edit that is not saved",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 43.75}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("parameter.set refused: " + err);
                  })
            .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited", 5.0);
        const auto openSheet = [&] {
            t.click("File", exactly(kMenuBar, "File"))
                .click("Export for Sharing...", in("##Menu_", "Export for Sharing..."))
                .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kExport); }, "Export for Sharing", 3.0)
                .type("name", byId(kExport, "##export-name"), "Shore to share")
                .step("the folder (the OS dialog's answer)",
                      [](Driver& d) {
                          d.answerNextDialog(projectsFolder().string());
                          return StepResult::done();
                      })
                .click("Choose... (location)", byId(kExport, "Choose...##location"))
                .frames("the answer arrives", 30)
                .capture("project-export-for-sharing");
        };
        const auto ended = [&] {
            t.waitFor("the notification", [](Driver& d) {
                 const auto& notes = d.store().notifications.history;
                 return !notes.empty() && notes.back().title == "Exported Shore to share" && !notes.back().read;
             }, "Studio to say that the copy is there", 60.0);
        };
        openSheet();
        t.click("Export", exactly(kExport, "Export"))
            .waitFor("the sheet closes", [](Driver& d) { return !d.windowOpen(kExport); }, "the sheet to close", 5.0);
        ended();
        t.check("the copy has the edit and no work files, and the project is as it was", [copyAt](Driver& d) -> std::optional<std::string> {
             std::error_code ec;
             if (auto missing = fileHas(copyAt() / "Shore to share.json", "43.75")) {
                 return missing;
             }
             for (const char* not_ : {"art", "renders", "takes"}) {
                 if (fs::exists(copyAt() / not_, ec)) {
                     return std::string("the copy has ") + not_;
                 }
             }
             if (d.projectFile().filename() != "Shore.json" || !d.store().session.dirty()) {
                 return std::string("the open project changed");
             }
             std::ofstream(copyAt() / "marker.txt") << "the first copy";
             return std::nullopt;
         });
        openSheet();
        t.click("Finished videos", exactly(kExport, "Finished videos"))
            .click("Export", exactly(kExport, "Export"))
            .frames("it asks", 4)
            .check("nothing was replaced yet", [copyAt](Driver& d) -> std::optional<std::string> {
                std::error_code ec;
                return d.windowOpen(kExport) && fs::exists(copyAt() / "marker.txt", ec) ? std::nullopt
                                                                                       : std::optional<std::string>("it did not ask first");
            })
            .capture("project-export-replace")
            .click("Replace", exactly(kExport, "Replace"))
            .waitFor("the new copy", [copyAt](Driver&) {
                std::error_code ec;
                return fs::exists(copyAt() / "renders" / "shore.mp4", ec) && !fs::exists(copyAt() / "marker.txt", ec);
            }, "the second copy in the first one's place", 60.0)
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "Save to finish", 10.0)
            .step("close", closeProject)
            .waitFor("Home again", [](Driver& d) { return !d.projectOpen(); }, "Home", 10.0);
        backHome(t);
        out.push_back(t.take());
    }

    {
        // Self-contained: it opens a project of its own (a copy of the Audio Response Lab example in this test's own
        // folder) so it does not need project.create-save-reopen's project or the order the tests run in, and a missing
        // row some other test left in Recent cannot be the one it removes (it counts the Remove buttons).
        T t("project.missing-recent", "project", "A Recent project whose file is gone says so, and Find it and Remove work");
        t.home()
            .screen("Home > Recent")
            .component("Recent list, missing file")
            .expect("a recent project that was moved away shows as missing with Find it... and Remove; Remove takes it off "
                    "the list")
            .tag("edge")
            .tag("last")
            .step("Home", atHome, 20.0)
            .step("a project of its own to open",
                  [](Driver& d) {
                      const char* repo = std::getenv("AVGEN_E2E_REPO");
                      if (repo == nullptr || *repo == 0) {
                          return StepResult::skip("AVGEN_E2E_REPO is not set (tools/studio-e2e/run.sh sets it)");
                      }
                      const fs::path from = fs::path(repo) / "examples" / "audio-response-lab";
                      const fs::path to = d.scratch() / "Missing Row" / "Soon Gone";
                      std::error_code ec;
                      fs::remove_all(d.scratch() / "Missing Row", ec);
                      fs::create_directories(to, ec);
                      for (const char* f : {"audio-response-lab.json", "audio-response-lab.scene.json"}) {
                          fs::copy_file(from / f, to / f, fs::copy_options::overwrite_existing, ec);
                          if (ec) {
                              return StepResult::fail("could not copy the fixture: " + ec.message());
                          }
                      }
                      d.vars["dir"] = to.string();
                      d.answerNextDialog((to / "audio-response-lab.json").string());
                      return StepResult::done();
                  })
            .click("Open...", exactly(kHome, "Open..."))
            .waitFor("open", [](Driver& d) { return d.projectOpen(); }, "the project to open", 30.0)
            .step("File > Close Project", closeProject)
            .waitFor("Home", [](Driver& d) { return !d.projectOpen() && d.windowOpen(kHome); }, "Home", 10.0)
            .step("how many rows are missing now, then move the project away",
                  [](Driver& d) {
                      d.setNum("missingBefore", static_cast<double>(d.items().findAll(exactly(kHome, "Remove")).size()));
                      std::error_code ec;
                      fs::rename(d.vars["dir"], d.vars["dir"] + " (moved)", ec);
                      return ec ? StepResult::fail("could not move it: " + ec.message()) : StepResult::done();
                  })
            .waitFor("Home notices", // it looks every two seconds, without waiting for the disk
                     [](Driver& d) { return static_cast<double>(d.items().findAll(exactly(kHome, "Remove")).size()) > d.num("missingBefore"); },
                     "the card to be marked missing", 8.0)
            .capture("project-missing-recent")
            .check("Home marks it missing (Find it... and Remove)", [](Driver& d) -> std::optional<std::string> {
                const auto removes = d.items().findAll(exactly(kHome, "Remove")).size();
                if (static_cast<double>(removes) != d.num("missingBefore") + 1.0 || !d.present(exactly(kHome, "Find it..."))) {
                    return fmt::format("{} Remove button(s) after the move, {} before: the moved project's row is not marked "
                                       "missing with Find it... / Remove",
                                       removes, d.num("missingBefore"));
                }
                return std::nullopt;
            })
            .click("Remove it from Recent", exactly(kHome, "Remove"))
            .frames("Home redraws", 6)
            .check("gone from Recent", [](Driver& d) -> std::optional<std::string> {
                const auto removes = d.items().findAll(exactly(kHome, "Remove")).size();
                if (static_cast<double>(removes) != d.num("missingBefore")) {
                    return fmt::format("{} Remove button(s) after Remove, expected {}: it left the missing project in Recent",
                                       removes, d.num("missingBefore"));
                }
                if (d.projectOpen()) {
                    return std::string("Remove opened a project");
                }
                return std::nullopt;
            })
            .step("put it back (for the folder's sake)",
                  [](Driver& d) {
                      std::error_code ec;
                      fs::rename(d.vars["dir"] + " (moved)", d.vars["dir"], ec);
                      return StepResult::done();
                  });
        backHome(t);
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
