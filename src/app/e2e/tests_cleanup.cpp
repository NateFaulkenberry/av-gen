// Studio E2E: the automatic clean-up of a project's old files (ADR-3385), on a made-up project of the test's own in the
// scratch home's Desktop, with the fake `claude`. Studio cleans up in a scripted run only while a test says so
// (Driver::cleanUpAfter).

#include "app/e2e/cleanup_fixture.hpp"
#include "app/e2e/tests_ub.hpp"

#include "assets/image.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_results_logic.hpp"

#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

namespace avgen::app::e2e {

namespace fs = std::filesystem;
namespace fixture = cleanup_fixture;
using ui::workspace::ResultCard;

namespace {

constexpr const char* kThread = "###create.thread";
constexpr double kNever = 1.0e6; // quiet seconds: the clean-up hears of the round and does not start

fs::path home() {
    const char* h = std::getenv("HOME");
    return fs::path(h != nullptr ? h : "/nonexistent");
}
fs::path folder(Driver& d) { return d.projectFile().parent_path(); }
double secondsNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// A made-up project, opened from Home. `change` adds what the test needs before it opens; "" when that went well.
void openMade(T& t, const std::string& name, std::function<std::string(const fs::path& folder)> change = {}) {
    t.step("Home",
           [](Driver& d) {
               if (d.projectOpen()) {
                   return StepResult::skip("a project is open: this test starts at Home");
               }
               return d.windowOpen(kHome) ? StepResult::done() : StepResult::running("waiting for Home");
           },
           20.0)
        .step("a project with three old rounds",
              [name, change](Driver& d) {
                  const char* repo = std::getenv("AVGEN_E2E_REPO");
                  if (repo == nullptr) {
                      return StepResult::skip("AVGEN_E2E_REPO is not set: run tools/studio-e2e/run.sh");
                  }
                  std::string why;
                  const fs::path file = fixture::make(repo, home() / "Desktop" / name, why);
                  if (why.empty() && change) {
                      why = change(file.parent_path());
                  }
                  d.vars["made"] = file.string();
                  d.answerNextDialog(file.string());
                  return why.empty() ? StepResult::done() : StepResult::fail(why);
              },
              30.0)
        .click("Open...", exactly(kHome, "Open..."))
        .waitFor("it is open",
                 [](Driver& d) {
                     std::error_code ec;
                     return d.projectOpen() && !d.opening() && fs::equivalent(d.projectFile(), d.vars["made"], ec);
                 },
                 "the project", 60.0)
        .frames("settle", 20);
}

void cleanUp(T& t, double quietSeconds) {
    t.step(quietSeconds >= kNever ? "the clean-up is on, and waits for the test" : fmt::format("the clean-up may start after {} quiet seconds", quietSeconds),
           [quietSeconds](Driver& d) {
               d.cleanUpAfter(quietSeconds);
               return StepResult::done();
           });
}

// One request, which changes the scene; Studio saves the project when it ends.
void playRound(T& t) {
    t.step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .frames("settle", 6)
        .type("the request", byId(kThread, "##message"), "Add a boulder and widen the view")
        .click("Send", exactly(kThread, "Send"))
        .waitFor("the agent's node is in the scene", [](Driver& d) { return d.sceneHasNode("e2e_boulder"); }, "the engine agent to add the boulder", 40.0)
        .waitFor("the request ended", [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; }, "the request to finish", 40.0)
        .waitFor("Studio saved it", [](Driver& d) { return !d.store().session.dirty() && !d.saving(); }, "the save after the request", 20.0)
        .step("note the moment", [](Driver& d) {
            d.setNum("savedAt", secondsNow());
            return StepResult::done();
        });
}

std::optional<std::string> untouched(Driver& d) {
    const int left = fixture::picturesLeft(folder(d));
    return left == fixture::kPictures && fs::exists(folder(d) / fixture::kClip)
               ? std::nullopt
               : std::optional<std::string>(fmt::format("{} of {} old pictures are left", left, fixture::kPictures));
}
bool cleaned(Driver& d) { return fixture::picturesLeft(folder(d)) == 0 && !d.cleaningUp(); }

// Whatever the test came to: no clean-up, no project, the made-up one gone.
void backHome(T& t) {
    t.cleanup("no clean-up", [](Driver& d) {
         d.cleanUpAfter(0.0);
         return StepResult::done();
     });
    projectBackHome(t);
    t.cleanup("the made-up project removed", [](Driver& d) {
        std::error_code ec;
        const fs::path made = fs::path(d.vars["made"]).parent_path();
        if (!d.projectOpen() && !made.empty() && made.parent_path() == home() / "Desktop") {
            fs::remove_all(made, ec);
        }
        d.store().clearNotifications();
        return StepResult::done();
    });
}

// The two cards the marked clip leaves, first moment first.
std::vector<ResultCard> momentCards(Driver& d) {
    std::vector<ResultCard> out;
    for (const int f : fixture::kMarks) {
        for (const ResultCard& c : ub::railCards(d.create()->results())) {
            if (c.title == fmt::format("walk, {:.2f} s", f / fixture::kClipFps)) {
                out.push_back(c);
            }
        }
    }
    return out;
}

std::optional<std::string> rightPictures(Driver& d) {
    const std::vector<ResultCard> cards = momentCards(d);
    if (cards.size() != fixture::kMarks.size()) {
        return fmt::format("{} cards for {} marked moments", cards.size(), fixture::kMarks.size());
    }
    for (std::size_t i = 0; i < cards.size(); ++i) {
        const auto picture = assets::loadImage(cards[i].image, true);
        if (!picture) {
            return "the picture of " + cards[i].title + " cannot be read: " + picture.error().message;
        }
        const int shown = picture->data[(std::size_t{picture->height} / 2 * picture->width + picture->width / 2) * 4];
        if (const int wanted = fixture::grey(fixture::kMarks[i]); std::abs(shown - wanted) > 6) {
            return fmt::format("{} shows another frame (grey {}, the marked frame is {})", cards[i].title, shown, wanted);
        }
        for (const int f : fixture::kMarks) {
            const std::string text = fmt::format("frame {}", f);
            int on = 0;
            for (const auto* n : d.create()->model().notes().live()) {
                on += n->text == text && ui::workspace::noteOnCard(*n, cards[i]) ? 1 : 0;
            }
            if (on != (f == fixture::kMarks[i] ? 1 : 0)) {
                return fmt::format("the note \"{}\" is {} on {}", text, on == 0 ? "not" : "also", cards[i].title);
            }
        }
    }
    return std::nullopt;
}

void showMoment(T& t, std::size_t i) {
    t.step(fmt::format("click the card of moment {}", i + 1),
           [i](Driver& d) {
               const auto cards = momentCards(d);
               return i < cards.size() ? ub::clickCard(d, cards[i].job) : StepResult::fail("there is no such card");
           },
           20.0)
        .waitFor("it is shown",
                 [i](Driver& d) {
                     const auto cards = momentCards(d);
                     return i < cards.size() && d.create()->viewer().state().a == cards[i].job;
                 },
                 "the viewer to show it", 5.0)
        .step("alone", ub::aloneStep)
        .frames("settle", 20)
        .capture(fmt::format("cleanup-moment-{}", i + 1));
}

// Holds the clean-up off with `keep` (called every frame) for four seconds in which it could have started, and says so
// when anything went.
void heldOff(T& t, const std::string& what, std::function<std::optional<std::string>(Driver&)> keep) {
    t.step("four seconds of " + what,
           [keep](Driver& d) {
               if (d.vars["heldFrom"].empty()) {
                   d.setNum("heldFrom", secondsNow());
                   d.cleanUpAfter(1.0);
               }
               std::optional<std::string> problem = keep(d);
               if (!problem) {
                   problem = untouched(d);
               }
               if (!problem && d.cleaningUp()) {
                   problem = "the clean-up started";
               }
               if (!problem && !d.cleanupDue()) {
                   problem = "no clean-up is due: there is nothing to hold off";
               }
               if (!problem && secondsNow() - d.num("heldFrom") < 4.0) {
                   return StepResult::running("holding");
               }
               d.vars["heldFrom"].clear();
               d.cleanUpAfter(kNever);
               return problem ? StepResult::fail(*problem) : StepResult::done();
           },
           20.0);
}

} // namespace

void addCleanupTests(std::vector<TestDef>& out) {
    {
        T t("cleanup.after-save", "cleanup", "The clean-up starts by itself ten quiet seconds after Studio's own save of a round");
        t.home().tag("cleanup").tag("last").tag("ai").screen("Create").component("clean-up").expect(
            "nothing goes before the round is saved or in the quiet seconds after it; then the old round's pictures go, and the "
            "person's own picture, the project and its longest clips stay");
        openMade(t, "E2E Clean-up");
        cleanUp(t, 10.0);
        playRound(t);
        t.check("nothing went before the save", untouched)
            .waitFor("the old pictures go", cleaned, "the clean-up", 40.0)
            .check("not at once",
                   [](Driver& d) -> std::optional<std::string> {
                       const double waited = secondsNow() - d.num("savedAt");
                       d.note(fmt::format("done {:.1f} s after the save", waited));
                       // The quiet begins when the request ends, a moment before the save.
                       return waited > 7.0 ? std::nullopt : std::optional<std::string>(fmt::format("only {:.1f} s after the save", waited));
                   })
            .check("what is the person's or in use stays",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* file : {fixture::kMine, "renders/clips/long.mp4", "renders/clips/longest.mp4", "audio-response-lab.json",
                                                "audio-response-lab.scene.json", ".avgen/studio/journal.jsonl"}) {
                           if (!fs::exists(folder(d) / file)) {
                               return std::string(file) + " is gone";
                           }
                       }
                       return d.store().session.dirty() ? std::optional<std::string>("the project says it is edited") : std::nullopt;
                   })
            .check("nothing left open", nothingOpen)
            .check("no error logged", noErrorsLogged);
        backHome(t);
        out.push_back(t.take());
    }
    {
        T t("cleanup.waits", "cleanup", "The clean-up holds off while a person types, scrolls, plays the film and watches a take");
        t.home().tag("cleanup").tag("last").tag("ai").tag("real-input").screen("Create, Show setup").component("clean-up").expect(
            "with a clean-up due and one quiet second asked for, four seconds of typing, of scrolling, of playback and of a take remove nothing; "
            "once nothing goes on the old pictures go");
        openMade(t, "E2E Clean-up Waits");
        // Three of these are the count-in, which is not played back: a take well longer than the four seconds it is watched
        // before Stop is pressed.
        recordTake(t, 18.0);
        t.key("Cmd+S", "Cmd+S").waitFor("saved", [](Driver& d) { return !d.store().session.dirty() && !d.saving(); }, "the save", 20.0);
        cleanUp(t, kNever);
        playRound(t);
        t.click("the message box", byId(kThread, "##message"));
        heldOff(t, "typing", [](Driver& d) -> std::optional<std::string> {
            if (d.typeText("a").finished()) {
                d.setPhase(0); // and the next
            }
            return std::nullopt;
        });
        t.check("the words are in the box",
                [](Driver& d) {
                    return d.create()->draft().size() > 20 ? std::nullopt : std::optional<std::string>("the typing did not arrive: \"" + d.create()->draft() + "\"");
                })
            .key("let go of the box", "Escape");
        heldOff(t, "scrolling", [](Driver& d) -> std::optional<std::string> {
            if (d.scroll(d.windowWidth() * 0.25f, d.windowHeight() * 0.4f, 1.0f).finished()) {
                d.setPhase(0);
            }
            return std::nullopt;
        });
        t.step("play", [](Driver& d) {
                d.setPlaying(true);
                return StepResult::done();
            })
            .waitFor("it plays", [](Driver& d) { return d.transportNow().playing; }, "playback", 5.0);
        heldOff(t, "playback", [](Driver& d) {
            return d.transportNow().playing ? std::nullopt : std::optional<std::string>("the film stopped");
        });
        t.step("stop", stopTransport);
        playTake(t);
        heldOff(t, "a take", [](Driver& d) {
            return d.takeNow().watching.empty() ? std::optional<std::string>("the take ended") : std::nullopt;
        });
        stopTake(t);
        t.waitFor("the project is back", [](Driver& d) { return fs::path(d.vars["made"]).filename() == d.projectFile().filename() && !d.store().session.dirty(); },
                  "the project as it was", 10.0)
            .check("nothing went", untouched);
        cleanUp(t, 1.0);
        t.waitFor("then the old pictures go", cleaned, "the clean-up that was due", 20.0)
            .check("the take stays",
                   [](Driver& d) {
                       return fs::exists(fs::path(d.vars["takeDir"]) / "take.json") ? std::nullopt : std::optional<std::string>("the take is gone");
                   })
            .check("no error logged", noErrorsLogged);
        takeCleanUp(t);
        backHome(t);
        out.push_back(t.take());
    }
    {
        T t("cleanup.marked-moments", "cleanup", "A marked clip that goes leaves one card for each marked moment, with its own note");
        t.home().tag("cleanup").tag("last").tag("ai").screen("Create").component("Results").expect(
            "the clip has one card before; after the clean-up two, named by their moments, each showing the frame that was marked "
            "and only the note made on it");
        openMade(t, "E2E Clean-up Marks");
        cleanUp(t, 1.0);
        t.step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .waitFor("the clip has its card", [](Driver& d) { return ub::cardOf(d, "walk.mp4") >= 0; }, "the results", 20.0)
            .check("one, and none for a moment",
                   [](Driver& d) { return momentCards(d).empty() ? std::nullopt : std::optional<std::string>("a moment has a card already"); });
        playRound(t);
        t.waitFor("the clip goes", [](Driver& d) { return !fs::exists(folder(d) / fixture::kClip) && cleaned(d); }, "the clean-up", 30.0)
            // The results are listed again every 15 seconds.
            .waitFor("the results are listed again", [](Driver& d) { return momentCards(d).size() >= fixture::kMarks.size(); }, "a card for each moment", 25.0)
            .check("each card shows its own frame and note", rightPictures);
        showMoment(t, 0);
        showMoment(t, 1);
        t.step("the viewer as it was", ub::restoreModeStep).check("no error logged", noErrorsLogged);
        backHome(t);
        out.push_back(t.take());
    }
    {
        T t("cleanup.textures", "cleanup", "Prepared textures are kept in the person's caches, not in the project");
        t.home().tag("cleanup").tag("last").screen("Inspect").component("viewport").expect(
            "a model with pictures leaves its prepared textures in the caches folder; one an older Studio left in the project moves "
            "there, and the project holds none");
        static constexpr const char* kOld = "0123456789abcdef0123456789abcdef.astc";
        static const auto cache = [] { return home() / "Library/Caches/avgen/textures"; };
        static const auto prepared = [] {
            int n = 0;
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(cache(), ec)) {
                n += e.path().extension() == ".astc" && e.path().filename() != kOld ? 1 : 0;
            }
            return n;
        };
        openMade(t, "E2E Clean-up Textures", [](const fs::path& project) -> std::string {
            fs::create_directories(project / ".avgen/gpu-textures");
            std::ofstream(project / ".avgen/gpu-textures" / kOld) << "a prepared texture";
            const std::string why = writeTexturedGlb(project / "assets/models/board.glb");
            std::ifstream in(project / "audio-response-lab.scene.json");
            nlohmann::json scene = nlohmann::json::parse(in, nullptr, false);
            in.close();
            if (!why.empty() || !scene.is_object()) {
                return why.empty() ? "the fixture's scene is not JSON" : why;
            }
            scene["nodes"].push_back({{"name", "e2e_board"}, {"kind", "gltf"}, {"asset", "assets/models/board.glb"}, {"position", {0.0, 0.0, 0.0}}});
            std::ofstream(project / "audio-response-lab.scene.json") << scene.dump();
            return {};
        });
        t.check("the board is in the scene", [](Driver& d) { return d.sceneHasNode("e2e_board") ? std::nullopt : std::optional<std::string>("it is not"); })
            .step("Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .waitFor("its textures are prepared", [](Driver&) { return prepared() >= 3; }, "three prepared textures in the caches folder", 40.0);
        cleanUp(t, 1.0);
        t.waitFor("the older Studio's texture moves there",
                  [](Driver& d) { return fs::exists(cache() / kOld) && !fs::exists(folder(d) / ".avgen/gpu-textures"); }, "the project's texture folder to go", 20.0)
            .check("nothing else went", untouched)
            .check("no error logged", noErrorsLogged);
        backHome(t);
        t.cleanup("the made-up texture removed", [](Driver&) {
            std::error_code ec;
            fs::remove(cache() / kOld, ec);
            return StepResult::done();
        });
        out.push_back(t.take());
    }
    {
        T t("cleanup.paused", "cleanup", "Settings says when a project's history cannot be read and its clean-up is paused");
        t.home().tag("cleanup").tag("last").screen("Settings").component("Clean-up").expect("one damaged line in the history: Settings says so under the switch, and nothing goes");
        openMade(t, "E2E Clean-up Paused", [](const fs::path& project) {
            fixture::journal(project, R"({"v":1,"type":"iterat)");
            fixture::journal(project, R"({"v":1,"type":"reviewset","enabled":false,"moments":[],"at":"2026-01-03T09:00:00Z"})");
            return std::string();
        });
        cleanUp(t, 1.0);
        t.waitFor("it is noticed", [](Driver& d) { return !d.cleanupPausedLine().empty(); }, "the first look at the project", 20.0)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Folders and files", exactly(kSettings, "Folders and files"))
            .frames("the page", 10)
            .check("the line",
                   [](Driver& d) {
                       return d.cleanupPausedLine() == "Clean-up is paused for this project: part of its history can't be read."
                                  ? std::nullopt
                                  : std::optional<std::string>("it says \"" + d.cleanupPausedLine() + "\"");
                   })
            .check("the switch is there", [](Driver& d) {
                return d.present(byId(kSettings, "##clean-up")) ? std::nullopt : std::optional<std::string>("no switch in sight");
            })
            .capture("cleanup-paused")
            .step("close Settings", closeSettingsWithButton)
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 5.0)
            .check("nothing went", untouched)
            .check("no error logged", noErrorsLogged);
        backHome(t);
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
