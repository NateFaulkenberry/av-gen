// ADR-2272/2274: Studio's project flows, driven step by step with scripted answers. No Session, no window.

#include "ui/studio/project_assets.hpp"
#include "ui/studio/project_flows.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include <deque>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

using namespace avgen::ui::studio;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

ExistsProbe existing(std::set<fs::path> paths) {
    return [paths = std::move(paths)](const fs::path& p) { return paths.contains(p.lexically_normal()); };
}
ExistsProbe nothingExists() {
    return [](const fs::path&) { return false; };
}

SessionFacts openProject(bool dirty = false) {
    SessionFacts s;
    s.projectOpen = true;
    s.dirty = dirty;
    s.projectName = "Old";
    return s;
}

const fs::path kLocation = "/home/someone/Desktop/Shows"; // wherever the person chose
const fs::path kTideFile = kLocation / "Tide Garden.avgen" / "Tide Garden.json";

} // namespace

TEST_CASE("Project names and where new projects go", "[studio][flows]") {
    CHECK(projectFileFor(kLocation, "  Tide Garden ") == kTideFile);
    CHECK(projectNameProblem("Tide Garden").empty());
    CHECK(projectNameProblem("   ") == "Give the project a name");
    CHECK_FALSE(projectNameProblem("a/b").empty());
    CHECK_FALSE(projectNameProblem("a:b").empty());
    CHECK_FALSE(projectNameProblem(".hidden").empty());
    CHECK_FALSE(projectNameProblem(std::string("tab\there")).empty());
    CHECK_FALSE(projectNameProblem(std::string(121, 'x')).empty());
}

TEST_CASE("New project: an empty world in its own folder, then the music", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.music = "/home/someone/Music/tide.wav";
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());

    FlowStep s = flow->start();
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.create");
    CHECK(s.call.arguments ==
          json{{"path", kTideFile.string()}, {"scene", "empty"}, {"ifExists", "refuse"}, {"ifDirty", "refuse"}});

    s = flow->onCall(CallOutcome::success(
        json{{"name", "Tide Garden"}, {"file", kTideFile.string()}, {"folder", kTideFile.parent_path().string()}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "asset.import_audio");
    CHECK(s.call.arguments == json{{"file", "/home/someone/Music/tide.wav"}});

    // Importing marks the project edited; the flow saves it so a project just created is not "unsaved".
    // ADR-3204: then the song is analysed once and the answer is stored, still before the first save.
    s = flow->onCall(CallOutcome::success(json{{"durationSeconds", 161.0}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.analyze_song");
    s = flow->onCall(CallOutcome::success(json{{"job", "job-1"}, {"state", "running"}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "job.status");
    CHECK(s.call.arguments == json{{"id", "job-1"}});
    s = flow->onCall(CallOutcome::success(json{{"id", "job-1"}, {"state", "running"}}));
    CHECK(s.call.tool.name == "job.status");
    s = flow->onCall(CallOutcome::success(json{{"id", "job-1"}, {"state", "succeeded"}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.use_analysis");
    s = flow->onCall(CallOutcome::success(json{{"applied", true}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.save");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.file == kTideFile);
    CHECK(s.done.folder == kTideFile.parent_path());
    CHECK(s.done.created);
    CHECK(s.done.notices.empty());
    CHECK_FALSE(s.done.initialPrompt.has_value());
}

TEST_CASE("New project: several audio files make the same project as adding the stems afterwards", "[studio][flows][stems]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.music = "/home/someone/Music/tide mix.wav";
    r.stems = {"/home/someone/Music/Kick Drum.wav", "/home/someone/Music/bass.wav", "/home/someone/Other/Kick Drum.wav"};
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());

    FlowStep s = flow->start();
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.create");
    s = flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "asset.import_audio");
    CHECK(s.call.arguments == json{{"file", "/home/someone/Music/tide mix.wav"}});

    // Each stem is the call Studio's Import stem makes: the file and a key from its name, the role left at its default.
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"/home/someone/Music/Kick Drum.wav", "kick_drum"},
        {"/home/someone/Music/bass.wav", "bass"},
        {"/home/someone/Other/Kick Drum.wav", "kick_drum_2"}};
    for (const auto& [file, key] : expected) {
        s = flow->onCall(CallOutcome::success(json{}));
        REQUIRE(s.kind == StepKind::Call);
        CHECK(s.call.tool.name == "audio.import_stem");
        CHECK(s.call.arguments == json{{"file", file}, {"key", key}});
    }
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.analyze_song");
    s = flow->onCall(CallOutcome::success(json{{"cached", true}, {"state", "done"}}));
    CHECK(s.call.tool.name == "audio.use_analysis");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.save");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.created);
    CHECK(s.done.notices.empty());
}

TEST_CASE("New project: a stem that does not import is a notice, the rest still go in", "[studio][flows][stems]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.music = "/x/mix.wav";
    r.stems = {"/x/bad.wav", "/x/good.wav"};
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
    (void)flow->start();
    (void)flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    FlowStep s = flow->onCall(CallOutcome::success(json{})); // the music
    REQUIRE(s.kind == StepKind::Call);
    s = flow->onCall(CallOutcome::failure("INVALID_ARGUMENTS", "decoded no frames"));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.arguments.at("key") == "good");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.analyze_song");
    s = flow->onCall(CallOutcome::success(json{{"cached", true}, {"state", "done"}})); // nothing left to wait for
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.use_analysis");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.save");
    s = flow->onCall(CallOutcome::success(json{}));
    REQUIRE(s.kind == StepKind::Done);
    REQUIRE(s.done.notices.size() == 1);
    CHECK_THAT(s.done.notices[0], ContainsSubstring("bad"));
}

TEST_CASE("New project: stems without a music file still go in after the project", "[studio][flows][stems]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.stems = {"/x/drums.wav"};
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
    (void)flow->start();
    FlowStep s = flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "audio.import_stem");
}

TEST_CASE("Which of several audio files is the project's track", "[studio][flows][stems]") {
    CHECK(defaultMainTrack({}) == -1);
    CHECK(defaultMainTrack({"/a/tide.wav"}) == 0);
    CHECK(defaultMainTrack({"/a/drums.wav", "/a/bass.wav"}) == 0);
    CHECK(defaultMainTrack({"/a/drums.wav", "/a/Tide Full Mix.wav", "/a/bass.wav"}) == 1);
    CHECK(stemKeysFor({"/a/Kick.wav", "/b/kick.flac", "/a/!!.wav"}) == std::vector<std::string>{"kick", "kick_2", "stem"});
}

TEST_CASE("New project: music that does not import leaves the project made, with a notice", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.music = "/x/broken.wav";
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
    (void)flow->start();
    (void)flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    const FlowStep s = flow->onCall(CallOutcome::failure("INVALID_ARGUMENTS", "decoded no frames"));
    REQUIRE(s.kind == StepKind::Done);
    REQUIRE(s.done.notices.size() == 1);
    CHECK_THAT(s.done.notices[0], ContainsSubstring("decoded no frames"));
}

TEST_CASE("New project: describe it now carries the description to Create", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.start = StartingPoint::Describe;
    r.description = "a tide pool garden at dusk";
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
    REQUIRE(flow->start().call.tool.name == "project.create");
    const FlowStep s = flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.initialPrompt == "a tide pool garden at dusk");
}

TEST_CASE("New project: the sheet's details are checked before anything is called", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "bad/name";
    r.location = kLocation;
    FlowStep s = makeNewProjectFlow(r, {}, nothingExists())->start();
    REQUIRE(s.kind == StepKind::Failed);
    CHECK(s.failure.kind == FailureKind::InvalidRequest);

    r.name = "Fine";
    r.location.clear();
    s = makeNewProjectFlow(r, {}, nothingExists())->start();
    REQUIRE(s.kind == StepKind::Failed);
}

TEST_CASE("New project: an existing project is offered, never overwritten", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    auto probe = existing({kTideFile, kTideFile.parent_path()});

    SECTION("Open it") {
        auto flow = makeNewProjectFlow(r, openProject(), probe);
        FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ProjectExists);
        CHECK(s.ask.choices.front() == Choice::OpenExisting);
        s = flow->onAnswer(Answer{Choice::OpenExisting, {}});
        REQUIRE(s.kind == StepKind::Call);
        CHECK(s.call.tool.name == "project.open");
        CHECK(s.call.arguments["path"] == kTideFile.string());
        s = flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
        REQUIRE(s.kind == StepKind::Done);
        CHECK(s.done.file == kTideFile);
        CHECK_FALSE(s.done.created); // it was opened, not made: it lands where it was left
    }
    SECTION("Choose another name: back to the sheet") {
        auto flow = makeNewProjectFlow(r, openProject(), probe);
        (void)flow->start();
        const FlowStep s = flow->onAnswer(Answer{Choice::ChooseAnotherName, {}});
        REQUIRE(s.kind == StepKind::Cancelled);
        CHECK(s.cancelReason == "chooseAnotherName");
    }
    SECTION("A folder of that name with no project in it is refused too") {
        auto flow = makeNewProjectFlow(r, openProject(), existing({kTideFile.parent_path()}));
        const FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.choices == std::vector<Choice>{Choice::ChooseAnotherName, Choice::Cancel});
    }
    SECTION("The engine's own CONFLICT on that file is the same question, without Open it") {
        auto flow = makeNewProjectFlow(r, {}, nothingExists());
        (void)flow->start();
        FlowStep s = flow->onCall(CallOutcome::failure("CONFLICT", "a project already exists",
                                                       "open it with project.open, or choose another path",
                                                       json{{"path", kTideFile.string()}}));
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ProjectExists);
        CHECK(s.ask.choices == std::vector<Choice>{Choice::ChooseAnotherName, Choice::Cancel});
        s = flow->onAnswer(Answer{Choice::ChooseAnotherName, {}});
        CHECK(s.cancelReason == "chooseAnotherName");
    }
    SECTION("Any other CONFLICT is a failure with its recovery") {
        auto flow = makeNewProjectFlow(r, {}, nothingExists());
        (void)flow->start();
        const fs::path scene = kTideFile.parent_path() / "Tide Garden.scene.json";
        const FlowStep s = flow->onCall(CallOutcome::failure("CONFLICT", "a scene already exists",
                                                             "choose another path", json{{"path", scene.string()}}));
        REQUIRE(s.kind == StepKind::Failed);
        CHECK(s.failure.kind == FailureKind::CreateFailed);
        CHECK(s.failure.error.detailPath() == scene.string());
    }
}

TEST_CASE("New project: unsaved work is offered a save first", "[studio][flows]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;

    SECTION("Save, then create") {
        auto flow = makeNewProjectFlow(r, openProject(true), nothingExists());
        FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::UnsavedChanges);
        CHECK_THAT(s.ask.body, ContainsSubstring("Save changes to Old before starting a new project?"));
        s = flow->onAnswer(Answer{Choice::Save, {}});
        REQUIRE(s.kind == StepKind::Call);
        CHECK(s.call.tool.name == "project.save");
        s = flow->onCall(CallOutcome::success());
        REQUIRE(s.kind == StepKind::Call);
        CHECK(s.call.tool.name == "project.create");
        CHECK(s.call.arguments["ifDirty"] == "refuse"); // saved, so a project that changed since is refused
    }
    SECTION("Don't save: the create says to discard, and only then") {
        auto flow = makeNewProjectFlow(r, openProject(true), nothingExists());
        (void)flow->start();
        const FlowStep s = flow->onAnswer(Answer{Choice::DontSave, {}});
        CHECK(s.call.tool.name == "project.create");
        CHECK(s.call.arguments["ifDirty"] == "discard");
    }
    SECTION("Cancel") {
        auto flow = makeNewProjectFlow(r, openProject(true), nothingExists());
        (void)flow->start();
        const FlowStep s = flow->onAnswer(Answer{Choice::Cancel, {}});
        CHECK(s.kind == StepKind::Cancelled);
        CHECK(s.cancelReason.empty());
    }
    SECTION("A save that fails abandons the whole flow") {
        auto flow = makeNewProjectFlow(r, openProject(true), nothingExists());
        (void)flow->start();
        (void)flow->onAnswer(Answer{Choice::Save, {}});
        const FlowStep s = flow->onCall(CallOutcome::failure("UNAVAILABLE", "disk full"));
        REQUIRE(s.kind == StepKind::Failed);
        CHECK(s.failure.kind == FailureKind::SaveFailed);
    }
}

TEST_CASE("Open: the close gate, then project.open; warnings carried for the degraded banner", "[studio][flows]") {
    const fs::path file = "/p/Neon/Neon.json";
    auto flow = makeOpenFlow(OpenRequest{file, false}, openProject(true));
    FlowStep s = flow->start();
    REQUIRE(s.kind == StepKind::Ask);
    CHECK_THAT(s.ask.body, ContainsSubstring("opening another project"));
    s = flow->onAnswer(Answer{Choice::DontSave, {}});
    REQUIRE(s.call.tool.name == "project.open");
    CHECK(s.call.arguments == json{{"path", file.string()}, {"ifDirty", "discard"}});
    s = flow->onCall(CallOutcome::success(
        json{{"file", file.string()},
             {"warnings", {"audio 'song.wav' not found"}},
             {"unresolved", json::array({{{"kind", "audio"}, {"path", "song.wav"}}})}}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.file == file);
    CHECK(s.done.warnings == std::vector<std::string>{"audio 'song.wav' not found"});
    CHECK(s.done.unresolved.size() == 1);
}

TEST_CASE("Open: a project from a newer version warns before anything is opened", "[studio][flows][going-back]") {
    OpenRequest request{"/p/tide/tide.json", false, {}, "0.3.150"};
    auto flow = makeOpenFlow(request, openProject(false));
    FlowStep s = flow->start();
    REQUIRE(s.kind == StepKind::Ask);
    CHECK(s.ask.kind == AskKind::NewerVersion);
    CHECK(s.ask.choices.front() == Choice::Cancel); // Return changes nothing
    CHECK_THAT(s.ask.body, ContainsSubstring("0.3.150"));
    CHECK(flow->onAnswer(Answer{Choice::Cancel, {}}).kind == StepKind::Cancelled);

    // After the question about unsaved work, and before the one about recovered work.
    request.recovery = "/p/tide/recovery.json";
    auto all = makeOpenFlow(request, openProject(true));
    s = all->start();
    CHECK(s.ask.kind == AskKind::UnsavedChanges);
    s = all->onAnswer(Answer{Choice::DontSave, {}});
    CHECK(s.ask.kind == AskKind::NewerVersion);
    s = all->onAnswer(Answer{Choice::OpenAnyway, {}});
    CHECK(s.ask.kind == AskKind::RecoveredCopy);
    s = all->onAnswer(Answer{Choice::OpenSaved, {}});
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.open");
}

TEST_CASE("Open: the recovered copy is offered after Save too, and only when there is one", "[studio][flows]") {
    const fs::path file = "/p/tide/tide.json";
    for (const char* copy : {"/p/tide/recovery.json", ""}) {
        auto flow = makeOpenFlow(OpenRequest{file, false, copy, {}}, openProject(true));
        FlowStep s = flow->start();
        REQUIRE(s.ask.kind == AskKind::UnsavedChanges);
        s = flow->onAnswer(Answer{Choice::Save, {}});
        REQUIRE(s.kind == StepKind::Call);
        REQUIRE(s.call.tool.name == "project.save");
        s = flow->onCall(CallOutcome::success(json::object()));
        if (*copy != '\0') {
            REQUIRE(s.kind == StepKind::Ask);
            CHECK(s.ask.kind == AskKind::RecoveredCopy);
            s = flow->onAnswer(Answer{Choice::OpenRecovered, {}});
        }
        REQUIRE(s.kind == StepKind::Call); // the project that was open is saved: this opens the other one
        REQUIRE(s.call.tool.name == "project.open");
        CHECK(s.call.arguments.at("path") == (*copy != '\0' ? std::string(copy) : file.string()));
    }
}

TEST_CASE("Open: a failure is the Open-failed sheet, with what to do", "[studio][flows]") {
    const fs::path file = "/p/broken/broken.json";
    auto flow = makeOpenFlow(OpenRequest{file, false}, openProject(false));
    REQUIRE(flow->start().call.tool.name == "project.open"); // clean: no question
    const FlowStep s = flow->onCall(CallOutcome::failure(
        "UNAVAILABLE", "'broken.json' is not valid JSON",
        "nothing changed: the project that was open is still open, unchanged",
        json{{"path", file.string()}, {"previousLost", false}}));
    REQUIRE(s.kind == StepKind::Failed);
    CHECK(s.failure.kind == FailureKind::OpenFailed);
    CHECK(s.failure.title == "Couldn't open broken");
    CHECK(s.failure.path == file);
    CHECK_FALSE(s.failure.previousLost);
    const std::string details = failureDetailsText(s.failure);
    CHECK_THAT(details, ContainsSubstring(file.string()));
    CHECK_THAT(details, ContainsSubstring("UNAVAILABLE: 'broken.json' is not valid JSON"));
    CHECK_THAT(details, ContainsSubstring("What to do: nothing changed"));

    // Check this project.
    auto check = makeCheckProjectFlow(file);
    FlowStep c = check->start();
    REQUIRE(c.call.tool.name == "project.validate");
    CHECK(c.call.arguments == json{{"path", file.string()}});
    c = check->onCall(CallOutcome::success(json{{"valid", false}, {"findings", json::array()}}));
    REQUIRE(c.kind == StepKind::Done);
    CHECK(c.done.findings["valid"] == false);
}

TEST_CASE("Open an example in place", "[studio][flows]") {
    auto flow = makeOpenFlow(OpenRequest{"/repo/examples/x/x.json", true}, SessionFacts{});
    (void)flow->start();
    const FlowStep s = flow->onCall(CallOutcome::success(json{{"file", "/repo/examples/x/x.json"}}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.example);
}

TEST_CASE("Close: the gate, then back to Home", "[studio][flows]") {
    auto flow = makeCloseFlow(openProject(false));
    FlowStep s = flow->start();
    REQUIRE(s.kind == StepKind::Call);
    CHECK(s.call.tool.name == "project.close");
    CHECK(s.call.arguments == json{{"ifDirty", "refuse"}});
    s = flow->onCall(CallOutcome::success(json{{"closed", true}}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.home);

    auto dirty = makeCloseFlow(openProject(true));
    s = dirty->start();
    REQUIRE(s.kind == StepKind::Ask);
    CHECK_THAT(s.ask.body, ContainsSubstring("before closing it"));
    CHECK(dirty->onAnswer(Answer{Choice::Cancel, {}}).kind == StepKind::Cancelled);
    auto discard = makeCloseFlow(openProject(true));
    (void)discard->start();
    s = discard->onAnswer(Answer{Choice::DontSave, {}});
    CHECK(s.call.arguments == json{{"ifDirty", "discard"}});
    s = discard->onCall(CallOutcome::failure("FAILED_PRECONDITION", "dirty", "save first"));
    REQUIRE(s.kind == StepKind::Failed);
    CHECK(s.failure.kind == FailureKind::CloseFailed);

    // With nothing open, Close is already Home.
    CHECK(makeCloseFlow(SessionFacts{})->start().kind == StepKind::Done);
}

TEST_CASE("Save: an example's first save asks; read-only offers a copy", "[studio][flows]") {
    SECTION("a plain save") {
        auto flow = makeSaveFlow(SaveRequest{}, nothingExists());
        REQUIRE(flow->start().call.tool.name == "project.save");
        CHECK(flow->onCall(CallOutcome::success()).kind == StepKind::Done);
    }
    SECTION("an example: save into it, asked every time") {
        auto flow = makeSaveFlow(SaveRequest{true, false}, nothingExists());
        FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ExampleFirstSave);
        CHECK(s.ask.choices.front() == Choice::SaveACopy); // the safe answer is the default
        s = flow->onAnswer(Answer{Choice::SaveIntoExample, {}});
        REQUIRE(s.call.tool.name == "project.save");
        s = flow->onCall(CallOutcome::success());
        REQUIRE(s.kind == StepKind::Done);
        // The answer is never remembered: the next save asks again.
        CHECK(makeSaveFlow(SaveRequest{true, false}, nothingExists())->start().kind == StepKind::Ask);
    }
    SECTION("an example: save a copy") {
        const fs::path copy = kLocation / "Mine.avgen" / "Mine.json";
        auto flow = makeSaveFlow(SaveRequest{true, false}, nothingExists());
        (void)flow->start();
        FlowStep s = flow->onAnswer(Answer{Choice::SaveACopy, copy});
        REQUIRE(s.call.tool.name == "project.save_as");
        CHECK(s.call.arguments == json{{"path", copy.string()}, {"ifExists", "refuse"}});
        s = flow->onCall(CallOutcome::success(json{{"file", copy.string()}}));
        REQUIRE(s.kind == StepKind::Done);
        CHECK(s.done.file == copy);
    }
    SECTION("a copy onto an existing project is refused before the call") {
        const fs::path copy = kLocation / "Mine.avgen" / "Mine.json";
        auto flow = makeSaveFlow(SaveRequest{true, false}, existing({copy, copy.parent_path()}));
        (void)flow->start();
        FlowStep s = flow->onAnswer(Answer{Choice::SaveACopy, copy});
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ProjectExists);
        s = flow->onAnswer(Answer{Choice::OpenExisting, {}});
        CHECK(s.kind == StepKind::Cancelled);
        CHECK(s.cancelReason == "chooseAnotherName");
    }
    SECTION("read-only") {
        auto flow = makeSaveFlow(SaveRequest{false, true}, nothingExists());
        FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ReadOnlySave);
        CHECK(s.ask.choices == std::vector<Choice>{Choice::SaveACopy, Choice::Cancel});
        CHECK(flow->onAnswer(Answer{Choice::Cancel, {}}).kind == StepKind::Cancelled);
    }
    SECTION("a refused save keeps the engine's recovery") {
        auto flow = makeSaveFlow(SaveRequest{}, nothingExists());
        (void)flow->start();
        const FlowStep s = flow->onCall(
            CallOutcome::failure("PERMISSION_DENIED", "outside the roots", "pick the folder in the dialog"));
        REQUIRE(s.kind == StepKind::Failed);
        CHECK(s.failure.error.recovery == "pick the folder in the dialog");
    }
}

TEST_CASE("Save As goes into a new project folder", "[studio][flows]") {
    auto flow = makeSaveAsFlow(kLocation, "Tide Garden", nothingExists());
    FlowStep s = flow->start();
    REQUIRE(s.call.tool.name == "project.save_as");
    CHECK(s.call.arguments == json{{"path", kTideFile.string()}, {"ifExists", "refuse"}});
    s = flow->onCall(CallOutcome::success());
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.file == kTideFile);
    CHECK(s.done.notices.empty());

    // Files that were missing before the save are named, once, by the file's own name.
    auto gaps = makeSaveAsFlow(kLocation, "Tide Garden", nothingExists());
    (void)gaps->start();
    s = gaps->onCall(CallOutcome::success(json{{"missing", {"/old/art/grain.png", "/old/sky.hdr"}}}));
    REQUIRE(s.kind == StepKind::Done);
    CHECK(s.done.notices == std::vector<std::string>{"Saved. These files were already missing: grain.png, sky.hdr"});

    auto taken = makeSaveAsFlow(kLocation, "Tide Garden", existing({kTideFile.parent_path()}));
    CHECK(taken->start().kind == StepKind::Ask);
}

TEST_CASE("Landing rules", "[studio][flows]") {
    CHECK(landingWorkspace({.created = true}) == "create");
    CHECK(landingWorkspace({.created = true, .manualOnly = true}) == "inspect");
    CHECK(landingWorkspace({}) == "overview");
    CHECK(landingWorkspace({.lastWorkspace = "inspect"}) == "inspect");
    CHECK(landingWorkspace({.manualOnly = true, .lastWorkspace = "create"}) == "overview");
    CHECK(landingWorkspace({.lastWorkspace = "inspect", .returningFrom = "render"}) == "render");
}

// ---- the runner over a port ----

namespace {

// A port that answers from scripts and records what it was asked.
struct ScriptedPort : ProjectPort {
    std::deque<CallOutcome> outcomes;
    std::deque<Answer> answers;
    std::vector<std::string> log;
    std::optional<FlowStep> last;
    bool deferred = false; // hold the continuation instead of answering at once (a later frame)
    std::function<void()> held;

    void call(const ToolCall& c, std::function<void(CallOutcome)> done) override {
        log.push_back("call " + std::string(c.tool.name));
        CallOutcome o = outcomes.empty() ? CallOutcome::success() : outcomes.front();
        if (!outcomes.empty()) {
            outcomes.pop_front();
        }
        if (deferred) {
            held = [done, o] { done(o); };
        } else {
            done(o);
        }
    }
    void ask(const Ask& a, std::function<void(Answer)> done) override {
        log.push_back(std::string("ask ") + askKindName(a.kind));
        Answer ans = answers.empty() ? Answer{} : answers.front();
        if (!answers.empty()) {
            answers.pop_front();
        }
        done(ans);
    }
    void finished(const FlowStep& step) override {
        log.push_back(std::string("finished ") + stepKindName(step.kind));
        last = step;
    }
};

} // namespace

TEST_CASE("The runner drives a flow over a port, one flow at a time", "[studio][flows]") {
    ScriptedPort port;
    FlowRunner runner(port);
    port.answers = {Answer{Choice::Save, {}}};
    REQUIRE(runner.run(makeCloseFlow(openProject(true))));
    CHECK(port.log == std::vector<std::string>{"ask unsavedChanges", "call project.save", "call project.close",
                                               "finished done"});
    CHECK_FALSE(runner.busy());
    REQUIRE(port.last.has_value());
    CHECK(port.last->done.home);

    // A second flow while one waits on a later frame is refused; the answer, when it comes, finishes the first.
    port.log.clear();
    port.deferred = true;
    REQUIRE(runner.run(makeOpenFlow(OpenRequest{"/p/a.json", false}, SessionFacts{})));
    CHECK(runner.busy());
    CHECK_FALSE(runner.run(makeOpenFlow(OpenRequest{"/p/b.json", false}, SessionFacts{})));
    REQUIRE(port.held);
    port.held();
    CHECK_FALSE(runner.busy());
    CHECK(port.log == std::vector<std::string>{"call project.open", "finished done"});
}

TEST_CASE("Import copies into the project and never opens", "[studio][flows][import]") {
    CHECK(importKindOf("a.GLB") == ImportKind::Model);
    CHECK(importKindOf("sky.hdr") == ImportKind::Environment);
    CHECK(importKindOf("t.jpeg") == ImportKind::Texture);
    CHECK(importKindOf("song.wav") == ImportKind::Audio);
    CHECK(importKindOf("p.json") == ImportKind::Project);
    CHECK(importKindOf("Tide.avgen") == ImportKind::Project);
    CHECK(importKindOf("clip.ogg") == ImportKind::Unsupported); // plan Q10: dropped
    CHECK(stemKeyFor("Kick Drum (dry).wav") == "kick_drum_dry");
    CHECK(stemKeyFor("---.wav") == "stem");

    SessionFacts session = openProject();

    SECTION("models, a project file and an unsupported file") {
        ImportRequest r;
        r.files = {"/x/ring.glb", "/x/other.json", "/x/clip.ogg"};
        auto flow = makeImportFlow(r, session);
        FlowStep s = flow->start();
        REQUIRE(s.call.tool.name == "asset.import");
        CHECK(s.call.arguments == json{{"file", "/x/ring.glb"}});
        s = flow->onCall(CallOutcome::success(json{{"id", "asset://project/models/ring.glb"}}));
        REQUIRE(s.kind == StepKind::Done);
        REQUIRE(s.done.imported.size() == 1);
        CHECK(s.done.imported[0]["as"] == "asset");
        REQUIRE(s.done.refused.size() == 2);
        CHECK_THAT(s.done.refused[0].error.recovery, ContainsSubstring("open it instead"));
    }
    SECTION("audio with no music yet becomes the music; the rest are stems") {
        session.hasAudio = false;
        ImportRequest r;
        r.files = {"/x/mix.wav", "/x/drums.wav", "/x/Drums.wav"};
        auto flow = makeImportFlow(r, session);
        FlowStep s = flow->start();
        REQUIRE(s.call.tool.name == "asset.import_audio");
        s = flow->onCall(CallOutcome::success());
        REQUIRE(s.call.tool.name == "audio.import_stem");
        CHECK(s.call.arguments["key"] == "drums");
        s = flow->onCall(CallOutcome::success());
        REQUIRE(s.call.tool.name == "audio.import_stem");
        CHECK(s.call.arguments["key"] == "drums_2");
        s = flow->onCall(CallOutcome::failure("CONFLICT", "key taken"));
        REQUIRE(s.kind == StepKind::Done);
        CHECK(s.done.imported.size() == 2);
        CHECK(s.done.refused.size() == 1);
    }
    SECTION("audio when the project has music: ask, stem by default") {
        session.hasAudio = true;
        ImportRequest r;
        r.files = {"/x/bass.wav"};
        auto flow = makeImportFlow(r, session);
        FlowStep s = flow->start();
        REQUIRE(s.kind == StepKind::Ask);
        CHECK(s.ask.kind == AskKind::ReplaceMusic);
        CHECK(s.ask.choices.front() == Choice::AsStem);
        s = flow->onAnswer(Answer{Choice::Replace, {}});
        CHECK(s.call.tool.name == "asset.import_audio");
    }
    SECTION("everything refused is a failure") {
        ImportRequest r;
        r.files = {"/x/ring.glb"};
        auto flow = makeImportFlow(r, session);
        (void)flow->start();
        const FlowStep s = flow->onCall(CallOutcome::failure("INVALID_ARGUMENTS", "not a model", "export as GLB"));
        REQUIRE(s.kind == StepKind::Failed);
        CHECK(s.failure.kind == FailureKind::ImportFailed);
        CHECK(s.failure.error.recovery == "export as GLB");
    }
    SECTION("no project, and reference mode, are refused before any call") {
        ImportRequest r;
        r.files = {"/x/ring.glb"};
        CHECK(makeImportFlow(r, SessionFacts{})->start().kind == StepKind::Failed);
        r.mode = ImportMode::Reference;
        const FlowStep s = makeImportFlow(r, session)->start();
        REQUIRE(s.kind == StepKind::Failed);
        CHECK_THAT(s.failure.error.message, ContainsSubstring("not available"));
        CHECK(makeImportFlow(r, session, ImportCapabilities{true})->start().kind == StepKind::Call);
    }
}

TEST_CASE("External references are the engine's word, or not in this build", "[studio][import]") {
    // Main's asset records carry no scope: nothing is guessed.
    ExternalAssets e = externalAssets(json{{"assets", json::array({{{"id", "a"}}, {{"id", "b"}}})}});
    CHECK_FALSE(e.known);
    CHECK(e.external == 0);
    CHECK(scopeOf(json{{"id", "a"}}) == AssetScope::Unknown);

    // The asset-root contract's records.
    e = externalAssets(json{{"items", json::array({{{"id", "a"}, {"scope", "project"}},
                                                    {{"id", "b"}, {"scope", "external"}, {"path", "/elsewhere/b.glb"}},
                                                    {{"id", "c"}, {"scope", "builtin"}},
                                                    {{"path", "audio/song.wav"}, {"scope", "project-unmanaged"}}})}});
    CHECK(e.known);
    CHECK(e.external == 1);
    CHECK(e.project == 1);
    CHECK(e.unmanaged == 1);
    CHECK(scopeOf(json{{"scope", "project-unmanaged"}}) == AssetScope::ProjectUnmanaged);
    REQUIRE(e.records.size() == 2);
    CHECK(e.records[0]["path"] == "/elsewhere/b.glb");

    // Bundle into this project waits for project.localize_assets.
    ActionGate g = bundleGate(json{{"toolDetail", json::array({{{"name", kLocalizeTool}, {"supported", false},
                                                                 {"available", false}, {"permitted", false}}})}});
    CHECK_FALSE(g.enabled);
    CHECK(g.reason == "Bundling into the project is not available");
    CHECK(bundleGate(json::object()).reason == "Bundling into the project is not available");
    g = bundleGate(json{{"toolDetail", json::array({{{"name", kLocalizeTool}, {"supported", true}, {"available", true},
                                                     {"permitted", false}, {"deniedReason", "read-only session"}}})}});
    CHECK_FALSE(g.enabled);
    CHECK(g.reason == "read-only session");
    g = bundleGate(json{{"toolDetail", json::array({{{"name", kLocalizeTool}, {"supported", true}, {"available", true},
                                                     {"permitted", true}}})}});
    CHECK(g.enabled);
}

TEST_CASE("New project: an analysis that fails is one notice, the project is still made and saved", "[studio][flows][music]") {
    for (const int how : {0, 1, 2, 3, 4}) {
        NewProjectRequest r;
        r.name = "Tide Garden";
        r.location = kLocation;
        r.music = "/x/mix.wav";
        auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
        (void)flow->start();
        (void)flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
        FlowStep s = flow->onCall(CallOutcome::success(json{})); // the music
        REQUIRE(s.call.tool.name == "audio.analyze_song");
        if (how == 0) { // the call itself is refused
            s = flow->onCall(CallOutcome::failure("UNAVAILABLE", "no helper"));
        } else if (how == 1) { // the job fails
            s = flow->onCall(CallOutcome::success(json{{"job", "job-1"}, {"state", "queued"}}));
            REQUIRE(s.call.tool.name == "job.status");
            s = flow->onCall(CallOutcome::success(json{{"id", "job-1"}, {"state", "failed"},
                                                       {"error", json{{"code", "FAILED"}, {"message", "no sound"}}}}));
        } else if (how == 3) { // the job disappears
            s = flow->onCall(CallOutcome::success(json{{"job", "job-1"}, {"state", "queued"}}));
            REQUIRE(s.call.tool.name == "job.status");
            s = flow->onCall(CallOutcome::failure("NOT_FOUND", "no such job"));
        } else if (how == 4) { // cancelled, with no error to read
            s = flow->onCall(CallOutcome::success(json{{"job", "job-1"}, {"state", "running"}}));
            s = flow->onCall(CallOutcome::success(json{{"id", "job-1"}, {"state", "cancelled"}, {"error", nullptr}}));
        } else { // it works, but the answer cannot be stored
            s = flow->onCall(CallOutcome::success(json{{"cached", true}, {"state", "done"}}));
            REQUIRE(s.call.tool.name == "audio.use_analysis");
            s = flow->onCall(CallOutcome::failure("FAILED_PRECONDITION", "run audio.analyze_song first"));
        }
        REQUIRE(s.kind == StepKind::Call);
        CHECK(s.call.tool.name == "project.save");
        s = flow->onCall(CallOutcome::success(json{}));
        REQUIRE(s.kind == StepKind::Done);
        CHECK(s.done.created);
        REQUIRE(s.done.notices.size() == 1);
        CHECK_THAT(s.done.notices[0], ContainsSubstring("tempo and sections were not worked out"));
    }
}

TEST_CASE("New project: no music means no analysis", "[studio][flows][music]") {
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = kLocation;
    r.stems = {"/x/drums.wav"};
    auto flow = makeNewProjectFlow(r, SessionFacts{}, nothingExists());
    (void)flow->start();
    FlowStep s = flow->onCall(CallOutcome::success(json{{"file", kTideFile.string()}}));
    CHECK(s.call.tool.name == "audio.import_stem");
    s = flow->onCall(CallOutcome::success(json{}));
    CHECK(s.call.tool.name == "project.save");
}
