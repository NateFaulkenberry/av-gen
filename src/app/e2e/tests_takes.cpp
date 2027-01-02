// Studio E2E: recording a performance and watching it back (ADR-3335..3340), with the keys and buttons a person uses.
// The sound is Studio's generated test signal and the MIDI is injected: no device is opened, and nothing of the
// machine's settings or rig is written. Each test removes the take it made from the run's own copy of the project.

#include "app/e2e/tests_common.hpp"

#include "app/engine.hpp"
#include "audio/audio_input.hpp"
#include "control/midi_learn.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>

namespace avgen::app::e2e {

namespace fs = std::filesystem;

namespace {

constexpr const char* kPerform = "###perform.body";
constexpr const char* kRecordButton = "###perform.record";
constexpr const char* kPlaying = "###take.playing";
constexpr const char* kList = "##Popup_"; // Takes over Perform
constexpr const char* kSetup = "###setup.body";

Query byPartOfId(std::string window, std::string part) {
    Query q = in(std::move(window), std::move(part));
    q.fullLabel = true;
    return q;
}

std::string textOf(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

StepResult answerRides(Driver& d) {
    return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
}

StepResult leaveShow(Driver& d) {
    return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
}

std::string inputName(Driver& d) {
    return d.engine()->hasLiveInput() ? d.engine()->audioInput()->deviceName() : std::string();
}

void liveInput(T& t) {
    t.step("the generated test signal as this machine's input", [](Driver& d) {
        const std::string why = d.openSyntheticInput();
        return why.empty() ? StepResult::done() : StepResult::fail(why);
    });
}

void goLive(T& t) {
    t.step("go live", goLiveFromAnywhere)
        .waitFor("Perform", [](Driver& d) { return d.workspace() == "perform"; }, "the show", 20.0)
        .frames("the show runs", 20);
}

// The performance has begun (the count-in is over) and has run for `seconds`. The take's folder is kept for the cleanup.
void waitRecording(T& t, double seconds) {
    t.waitFor(
         "recording",
         [seconds](Driver& d) {
             const Driver::TakeNow now = d.takeNow();
             return now.recording && now.countIn <= 0.0 && now.seconds >= seconds;
         },
         "the recording", seconds + 20.0)
        .step("note the take", [](Driver& d) {
            const Driver::TakeNow now = d.takeNow();
            d.vars["takeDir"] = now.directory.string();
            d.vars["take"] = now.directory.filename().string();
            return StepResult::done(d.vars["take"]);
        });
}

std::optional<std::string> kept(Driver& d) {
    if (d.takeNow().recording) {
        return std::string("still recording");
    }
    const fs::path dir = d.vars["takeDir"];
    for (const char* file : {"take.json", "events.log", "audio.wav"}) {
        std::error_code ec;
        if (!fs::is_regular_file(dir / file, ec) || fs::file_size(dir / file, ec) == 0) {
            return fmt::format("the take has no {}", file);
        }
    }
    return std::nullopt;
}

void leave(T& t) {
    t.step("leave", leaveShow)
        .step("answer the question", answerRides)
        .waitFor("out of Perform", [](Driver& d) { return d.workspace() != "perform"; }, "the workspace", 10.0)
        .step("stop the film", stopTransport);
}

// Whatever the test came to: nothing playing or recording, no show, no input, and the take it made gone.
void cleanUp(T& t) {
    t.cleanup("stop a take that is playing",
              [](Driver& d) { return d.takeNow().watching.empty() ? StepResult::done() : d.key("Escape"); })
        .cleanup("leave the show", leaveShow)
        .cleanup("answer the question", answerRides)
        .cleanup("stop the film", stopTransport)
        .cleanup("no input, no autosave, no take",
                 [](Driver& d) {
                     d.closeSyntheticInput();
                     d.autosaveEvery(0.0);
                     const fs::path dir = d.vars["takeDir"];
                     std::error_code ec;
                     if (!dir.empty() && dir.parent_path().filename() == "takes") {
                         fs::remove_all(dir, ec);
                     }
                     d.store().clearNotifications();
                     return StepResult::done();
                 });
}

// A take of `seconds`, made with the shortcut, and Perform left.
void makeTake(T& t, double seconds) {
    t.step("project", needProject, 20.0);
    liveInput(t);
    goLive(t);
    t.key("record", "Cmd+Shift+R");
    waitRecording(t, seconds);
    t.key("stop", "Cmd+Shift+R").waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0);
    t.check("the take was kept", kept);
    leave(t);
}

void openShowSetup(T& t) {
    t.click("the Perform menu", byPartOfId(kProjectBar, "##perform-menu"))
        .frames("open", 4)
        .click("Show setup", in("##Popup_", "Show setup"))
        .frames("settle", 20);
}

StepResult clickTake(Driver& d, const std::string& action) {
    return d.click(byPartOfId(kSetup, "###take." + action + "." + d.vars["take"]));
}

void play(T& t) {
    t.step("Play", [](Driver& d) { return clickTake(d, "play"); })
        .waitFor("the take is playing", [](Driver& d) { return !d.takeNow().watching.empty(); }, "playback", 10.0);
}

void waitStopped(T& t, const std::string& what) {
    t.waitFor(what, [](Driver& d) { return d.takeNow().watching.empty(); }, "playback to stop", 5.0).frames("settle", 10);
}

void openTakes(T& t) {
    t.click("Takes", byPartOfId(kPerform, "###perform.takes"))
        .frames("open", 10)
        .check("the take is listed", [](Driver& d) -> std::optional<std::string> {
            return d.present(byPartOfId(kList, "###take.play." + d.vars["take"]))
                       ? std::nullopt
                       : std::optional<std::string>("the list has no " + d.vars["take"]);
        });
}

void showUntouched(T& t, const std::string& when) {
    t.check("the list closed " + when, nothingOpen)
        .check("the show went on " + when, [](Driver& d) -> std::optional<std::string> {
            if (d.workspace() != "perform" || !d.store().show.performanceMode) {
                return std::string("Perform was left");
            }
            if (inputName(d) != d.vars["input"]) {
                return "the input is \"" + inputName(d) + "\", it was \"" + d.vars["input"] + "\"";
            }
            if (std::string(d.engine()->isPlaying() ? "yes" : "no") != d.vars["playing"]) {
                return std::string("the film started or stopped");
            }
            return std::nullopt;
        });
}

} // namespace

void recordTake(T& t, double seconds) { makeTake(t, seconds); }
void playTake(T& t) {
    openShowSetup(t);
    play(t);
}
void stopTake(T& t) {
    t.click("Stop", byPartOfId(kPlaying, "###take.stop"));
    waitStopped(t, "stopped");
}
void takeCleanUp(T& t) { cleanUp(t); }

void addTakeTests(std::vector<TestDef>& out) {
    {
        T t("takes.record-button", "takes", "A plain press of Record starts a take and a plain press of Stop keeps it");
        t.screen("Perform").component("Record, Stop").tag("real-input").expect(
            "outside Perform Cmd+Shift+R does nothing; in Perform one click records, one click stops, and the take "
            "folder has its state, events and sound");
        t.step("project", needProject, 20.0)
            .key("the shortcut outside Perform", "Cmd+Shift+R")
            .frames("settle", 10)
            .check("nothing records outside Perform", [](Driver& d) -> std::optional<std::string> {
                return d.takeNow().recording ? std::optional<std::string>("recording started outside Perform")
                                             : std::nullopt;
            });
        liveInput(t);
        goLive(t);
        t.click("Record", byPartOfId(kPerform, kRecordButton));
        waitRecording(t, 2.0);
        t.capture("takes-recording")
            .click("Stop", byPartOfId(kPerform, kRecordButton))
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0)
            .check("the take was kept", kept)
            .check("the show is still on", [](Driver& d) -> std::optional<std::string> {
                return d.workspace() == "perform" ? std::nullopt : std::optional<std::string>("stopping left Perform");
            });
        leave(t);
        t.check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.record-key", "takes", "Cmd+Shift+R starts and stops a take with plain presses");
        t.screen("Perform").component("Cmd+Shift+R").tag("real-input").expect(
            "one press records and is let go without ending it; a second press stops and keeps the take");
        t.step("project", needProject, 20.0);
        liveInput(t);
        goLive(t);
        t.key("record", "Cmd+Shift+R");
        waitRecording(t, 2.0);
        t.key("stop", "Cmd+Shift+R")
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0)
            .check("the take was kept", kept);
        leave(t);
        t.check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.stop-on-leaving", "takes", "Leaving Perform stops the recording and keeps the take");
        t.screen("Perform").component("Leave Perform while recording").tag("real-input").expect(
            "with a take recording, Leave Perform ends it and the take folder is complete");
        t.step("project", needProject, 20.0);
        liveInput(t);
        goLive(t);
        t.key("record", "Cmd+Shift+R");
        waitRecording(t, 2.0);
        leave(t);
        t.frames("settle", 10).check("stopped and kept", kept).check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.mapped-record", "takes", "A key mapped to Record starts and stops a take, one press each");
        t.screen("Perform").component("a MIDI mapping to Record").tag("real-input").expect(
            "note on records, letting go changes nothing, the next note on stops and keeps the take");
        t.step("project", needProject, 20.0)
            .step("note 42 of this project is Record",
                  [](Driver& d) {
                      control::MidiBinding record;
                      record.scope = control::MidiScope::Project;
                      record.kind = control::MidiBindKind::Note;
                      record.number = 42;
                      record.target.action = control::MidiAction::RecordToggle;
                      d.vars["mapping"] = control::commitMidiLearn(d.engine()->control().map(), d.engine()->midiSceneKey(),
                                                                   record, control::MidiLearnCommit::Add);
                      d.engine()->control().mappingsChanged();
                      return StepResult::done(d.vars["mapping"]);
                  });
        const auto noteOn = [](Driver& d) {
            d.engine()->control().injectMidi(std::array<std::uint8_t, 3>{0x90, 42, 100});
            return StepResult::done();
        };
        const auto noteOff = [](Driver& d) {
            d.engine()->control().injectMidi(std::array<std::uint8_t, 3>{0x80, 42, 0});
            return StepResult::done();
        };
        liveInput(t);
        goLive(t);
        t.step("press", noteOn);
        waitRecording(t, 1.0);
        t.step("let go", noteOff)
            .frames("settle", 20)
            .check("still recording", [](Driver& d) -> std::optional<std::string> {
                return d.takeNow().recording ? std::nullopt : std::optional<std::string>("letting go stopped the take");
            })
            .step("press again", noteOn)
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0)
            .step("let go again", noteOff)
            .check("the take was kept", kept);
        leave(t);
        t.check("no error logged", noErrorsLogged);
        t.cleanup("the mapping", [](Driver& d) {
            if (d.engine() != nullptr && !d.vars["mapping"].empty()) {
                (void)control::removeMidiMapping(d.engine()->control().map(), d.vars["mapping"]);
                d.engine()->control().mappingsChanged();
            }
            return StepResult::done();
        });
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.play-stops", "takes", "A take played from the list stops with Stop, Escape and Space");
        t.screen("Show setup, then the picture").component("Play, Stop, Escape, Space").tag("real-input").expect(
            "Play opens the Playing strip over the picture; other shortcuts do nothing; Stop, Escape and Space each end "
            "it");
        makeTake(t, 8.0);
        openShowSetup(t);
        play(t);
        t.frames("it plays", 20)
            .check("the strip is up", [](Driver& d) -> std::optional<std::string> {
                return d.present(byPartOfId(kPlaying, "###take.stop")) ? std::nullopt
                                                                      : std::optional<std::string>("no Stop to press");
            })
            .capture("takes-playing")
            .key("another shortcut", "Cmd+2")
            .frames("settle", 10)
            .check("still playing, on the same page", [](Driver& d) -> std::optional<std::string> {
                if (d.takeNow().watching.empty()) {
                    return std::string("a shortcut ended the playback");
                }
                return d.workspace() == "advanced" ? std::nullopt
                                                   : std::optional<std::string>("a shortcut moved to " + d.workspace());
            })
            .click("Stop", byPartOfId(kPlaying, "###take.stop"));
        waitStopped(t, "Stop stopped it");
        openShowSetup(t);
        play(t);
        t.frames("it plays", 20).key("Escape", "Escape");
        waitStopped(t, "Escape stopped it");
        openShowSetup(t);
        play(t);
        t.frames("it plays", 20).key("Space", "Space");
        waitStopped(t, "Space stopped it");
        t.check("nothing left open", nothingOpen).check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.play-closes-input", "takes", "The live input is closed while a take plays and comes back after it");
        t.screen("Show setup, then the picture").component("live input").tag("real-input").expect(
            "with an input open, Play closes it; after Stop it is open again");
        makeTake(t, 5.0);
        openShowSetup(t);
        t.check("an input is open", [](Driver& d) -> std::optional<std::string> {
            return d.engine()->hasLiveInput() ? std::nullopt : std::optional<std::string>("no input to close");
        });
        play(t);
        t.frames("it plays", 20)
            // A take with sound is heard through the same input path, so what is open must be the recording.
            .check("closed while the take plays", [](Driver& d) -> std::optional<std::string> {
                const std::string open = inputName(d);
                return open == "Recorded take"
                           ? std::nullopt
                           : std::optional<std::string>("while the take plays the input is \"" + open + "\"");
            })
            .click("Stop", byPartOfId(kPlaying, "###take.stop"));
        waitStopped(t, "stopped");
        t.check("open again", [](Driver& d) -> std::optional<std::string> {
            const std::string open = inputName(d);
            return !open.empty() && open != "Recorded take"
                       ? std::nullopt
                       : std::optional<std::string>("the input did not come back: \"" + open + "\"");
        });
        t.check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.play-keeps-undo", "takes", "Watching a take leaves the undo history and the edit as they were");
        t.screen("Show setup, then the picture").component("undo").tag("real-input").expect(
            "an edit made after recording is still there after the take has played, with the same history, and Cmd+Z "
            "takes it back");
        makeTake(t, 4.0);
        t.step("an edit after the take",
               [](Driver& d) {
                   const params::IParameter* fov = d.engine()->params().find("camera/fov");
                   if (fov == nullptr) {
                       return StepResult::skip("the project has no camera/fov");
                   }
                   d.setNum("fovBefore", fov->baseComponent(0));
                   d.setNum("depthBefore", static_cast<double>(d.undoDepth()));
                   std::string err;
                   (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 33.5}}, &err);
                   return err.empty() ? StepResult::done() : StepResult::fail(err);
               })
            .frames("settle", 10)
            .step("note the history", [](Driver& d) {
                if (static_cast<double>(d.undoDepth()) <= d.num("depthBefore")) {
                    return StepResult::fail("the edit made no history entry");
                }
                d.setNum("depth", static_cast<double>(d.undoDepth()));
                d.vars["label"] = d.undoLabel();
                return StepResult::done(d.vars["label"]);
            });
        openShowSetup(t);
        play(t);
        t.check("a tool's edit is refused while it plays",
                [](Driver& d) -> std::optional<std::string> {
                    std::string err;
                    (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 71.0}}, &err);
                    return err.empty() ? std::optional<std::string>("parameter.set was accepted during playback")
                                       : std::nullopt;
                })
            .frames("it plays", 40)
            .click("Stop", byPartOfId(kPlaying, "###take.stop"));
        waitStopped(t, "stopped");
        t.check("the edit and the history are as they were",
                [](Driver& d) -> std::optional<std::string> {
                    const float fov = d.engine()->params().find("camera/fov")->baseComponent(0);
                    if (std::abs(fov - 33.5f) > 1e-3f) {
                        return fmt::format("camera/fov is {} after the take, the edit was 33.5", fov);
                    }
                    if (static_cast<double>(d.undoDepth()) != d.num("depth") || d.undoLabel() != d.vars["label"]) {
                        return fmt::format("the history is {} deep (\"{}\"), it was {} (\"{}\")", d.undoDepth(),
                                           d.undoLabel(), d.num("depth"), d.vars["label"]);
                    }
                    return std::nullopt;
                })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("the edit is taken back",
                     [](Driver& d) {
                         return std::abs(d.engine()->params().find("camera/fov")->baseComponent(0) -
                                         static_cast<float>(d.num("fovBefore"))) < 1e-3f;
                     },
                     "undo", 5.0)
            .check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.play-autosave", "takes", "Autosave writes nothing while a take plays and the person's edit after it");
        t.screen("Show setup, then the picture").component("autosave").tag("real-input").expect(
            "with an edit unsaved and autosave due, the project's file is not touched while the take plays; after it "
            "the file has the edit, not the take's state");
        makeTake(t, 8.0);
        // A person's Studio autosaves from its first frame. A scripted run starts it only when asked, and it takes what
        // it first sees as already written: it must be watching before the edit is made.
        t.step("autosave watching",
               [](Driver& d) {
                   d.autosaveEvery(3600.0);
                   return StepResult::done();
               })
            .frames("it has looked", 10)
            .step("an unsaved edit",
               [](Driver& d) {
                   std::string err;
                   (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 43.625}}, &err);
                   return err.empty() ? StepResult::done() : StepResult::fail(err);
               })
            .waitFor("unsaved", [](Driver& d) { return d.store().session.dirty(); }, "the project to say it is edited",
                     5.0);
        openShowSetup(t);
        play(t);
        t.step("autosave every second",
               [](Driver& d) {
                   d.vars["file"] = textOf(d.projectFile());
                   d.autosaveEvery(1.0);
                   d.setNum("frames", 0);
                   return StepResult::done();
               })
            .frames("four seconds of it", 240)
            .check("still playing, and the file untouched",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.takeNow().watching.empty()) {
                           return std::string("the take ended before the check");
                       }
                       return textOf(d.projectFile()) == d.vars["file"]
                                  ? std::nullopt
                                  : std::optional<std::string>("the project was written while a take played");
                   })
            .click("Stop", byPartOfId(kPlaying, "###take.stop"));
        waitStopped(t, "stopped");
        // Autosave waits for a quiet moment: nothing playing.
        t.step(
             "the edit is written",
             [](Driver& d) {
                 (void)stopTransport(d);
                 return textOf(d.projectFile()).find("43.625") != std::string::npos
                            ? StepResult::done()
                            : StepResult::running("waiting for autosave");
             },
             90.0)
            .check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.render-chosen", "takes", "Render... on a take opens Render with that take chosen");
        t.screen("Show setup, Render").component("Render...").tag("real-input").expect(
            "the Render page opens with the take chosen; choosing the project goes back to the project. Nothing "
            "is rendered");
        makeTake(t, 3.0);
        openShowSetup(t);
        t.step("Render...", [](Driver& d) { return clickTake(d, "render"); })
            .waitFor("the Render page", [](Driver& d) { return d.workspace() == "render"; }, "Render", 10.0)
            .frames("settle", 20)
            .check("the take is chosen", [](Driver& d) -> std::optional<std::string> {
                if (d.renderTake() != d.vars["take"]) {
                    return "the Render page has take \"" + d.renderTake() + "\", not " + d.vars["take"];
                }
                return d.present(byId("###render.body", "##takeoffset"))
                           ? std::nullopt
                           : std::optional<std::string>("no Sound offset of a take in sight");
            })
            .capture("takes-render")
            .click("Render", byId("###render.body", "##what"))
            .frames("open", 5)
            .click("The project", exactly("##Combo_", "The project"))
            .frames("settle", 10)
            .check("no take chosen", [](Driver& d) -> std::optional<std::string> {
                return d.renderTake().empty() ? std::nullopt : std::optional<std::string>("the take is still chosen");
            })
            .check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
    {
        T t("takes.list-in-perform", "takes", "Takes in Perform opens and closes over a running show and leaves it alone");
        t.screen("Perform").component("Takes").tag("real-input").expect(
            "straight after Stop the new take is in the list; Escape, a click outside and starting to record each close "
            "only the list; the show, the film and the input go on; Render... then leaves Perform with the take chosen");
        t.step("project", needProject, 20.0);
        liveInput(t);
        goLive(t);
        t.key("record", "Cmd+Shift+R");
        waitRecording(t, 2.0);
        t.key("stop", "Cmd+Shift+R")
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0)
            .check("the take was kept", kept)
            .step("note the show", [](Driver& d) {
                d.vars["input"] = inputName(d);
                d.vars["playing"] = d.engine()->isPlaying() ? "yes" : "no";
                return StepResult::done(d.vars["input"] + ", playing " + d.vars["playing"]);
            });
        openTakes(t);
        t.capture("takes-in-perform").key("Escape", "Escape").frames("settle", 10);
        showUntouched(t, "after Escape");
        openTakes(t);
        // At the button's place, not on the item: ImGui gives nothing under an open popup a hover.
        t.step("outside the list", [](Driver& d) {
             const auto* i = d.items().find(byPartOfId(kPerform, "Leave Perform"));
             return i == nullptr ? StepResult::fail("there is no Leave Perform")
                                 : d.clickAt((i->rect.x0 + i->rect.x1) * 0.5f, (i->rect.y0 + i->rect.y1) * 0.5f);
         }).frames("settle", 10);
        showUntouched(t, "after a click on Leave Perform, outside the list");
        openTakes(t);
        t.key("record with the list open", "Cmd+Shift+R")
            .waitFor("recording", [](Driver& d) { return d.takeNow().recording; }, "the recording", 10.0)
            .step("note the second take", [](Driver& d) {
                d.vars["secondDir"] = d.takeNow().directory.string();
                return StepResult::done();
            })
            .frames("settle", 10)
            .check("the list closed", nothingOpen)
            .key("stop again", "Cmd+Shift+R")
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0);
        openTakes(t);
        t.step("Render...", [](Driver& d) { return d.click(byPartOfId(kList, "###take.render." + d.vars["take"])); })
            .frames("settle", 10)
            .step("answer the question", answerRides)
            .waitFor("the Render page", [](Driver& d) { return d.workspace() == "render"; }, "Render", 10.0)
            .frames("settle", 10)
            .check("the take is chosen", [](Driver& d) -> std::optional<std::string> {
                return d.renderTake() == d.vars["take"]
                           ? std::nullopt
                           : std::optional<std::string>("the Render page has take \"" + d.renderTake() + "\"");
            })
            .check("the show is over", [](Driver& d) -> std::optional<std::string> {
                return d.store().show.performanceMode ? std::optional<std::string>("still live") : std::nullopt;
            })
            .check("nothing left open", nothingOpen)
            .check("no error logged", noErrorsLogged);
        cleanUp(t);
        t.cleanup("the second take", [](Driver& d) {
            const fs::path dir = d.vars["secondDir"];
            std::error_code ec;
            if (!dir.empty() && dir.parent_path().filename() == "takes" && !d.takeNow().recording) {
                fs::remove_all(dir, ec);
            }
            return StepResult::done();
        });
        out.push_back(t.take());
    }
    {
        T t("takes.play-from-perform", "takes", "Play in Perform's list leaves Perform and plays the take");
        t.screen("Perform, then the picture").component("Takes, Play").tag("real-input").expect(
            "Play ends the show as Leave Perform does, then the take plays over the picture; Stop ends it");
        t.step("project", needProject, 20.0);
        liveInput(t);
        goLive(t);
        t.key("record", "Cmd+Shift+R");
        waitRecording(t, 5.0);
        t.key("stop", "Cmd+Shift+R")
            .waitFor("stopped", [](Driver& d) { return !d.takeNow().recording; }, "the take", 10.0)
            .check("the take was kept", kept);
        openTakes(t);
        t.step("Play", [](Driver& d) { return d.click(byPartOfId(kList, "###take.play." + d.vars["take"])); })
            .frames("settle", 5)
            .step("answer the question",
                  [](Driver& d) { return d.takeNow().watching.empty() ? answerRides(d) : StepResult::done("no question"); })
            .waitFor("the take is playing", [](Driver& d) { return !d.takeNow().watching.empty(); }, "playback", 10.0)
            .check("on the picture, the show over", [](Driver& d) -> std::optional<std::string> {
                return d.workspace() == "advanced" && !d.store().show.performanceMode
                           ? std::nullopt
                           : std::optional<std::string>("in " + d.workspace());
            })
            .click("Stop", byPartOfId(kPlaying, "###take.stop"));
        waitStopped(t, "stopped");
        t.check("nothing left open", nothingOpen).check("no error logged", noErrorsLogged);
        cleanUp(t);
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
