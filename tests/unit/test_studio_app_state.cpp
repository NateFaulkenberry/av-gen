// ADR-2273: the application state, derived from session.info and Studio's own few facts.

#include "core/file_fence.hpp"
#include "ui/studio/app_state.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

using namespace avgen::ui::studio;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;

namespace {

// The shape session.info has on main (session.cpp, Session::info).
json infoNone() {
    return json{{"project", {{"state", "none"}, {"file", nullptr}, {"folder", nullptr}, {"writable", false},
                             {"hasComposition", false}}},
                {"revisions", {{"project", 0}, {"scene", 0}, {"savedAt", 0}, {"dirty", false}}},
                {"show", {{"active", false}, {"reasons", json::array()}, {"remainingSeconds", nullptr},
                          {"gpuLock", nullptr}}}};
}

json infoOpen(const char* file = "/p/Tide Garden/Tide Garden.json", bool dirty = false, bool writable = true) {
    json j = infoNone();
    j["project"] = {{"state", "open"}, {"file", file}, {"folder", "/p/Tide Garden"}, {"writable", writable},
                    {"hasComposition", true}};
    j["revisions"]["dirty"] = dirty;
    return j;
}

bool hasBanner(const AppState& s, BannerKind kind) {
    for (const Banner& b : s.banners) {
        if (b.kind == kind) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("App state: booting until there is a session.info, and while shaders compile", "[studio][app_state]") {
    StudioFacts facts;
    AppState s = deriveAppState(nullptr, facts);
    CHECK(s.phase == AppPhase::Booting);
    CHECK_FALSE(s.newProject.enabled);
    CHECK_FALSE(s.open.enabled);

    facts.compiling = true;
    s = deriveAppState(infoOpen(), facts);
    CHECK(s.phase == AppPhase::Booting);
}

TEST_CASE("App state: Home is project.state none", "[studio][app_state]") {
    const AppState s = deriveAppState(infoNone(), {});
    CHECK(s.phase == AppPhase::Home);
    CHECK(std::string(appPhaseName(s.phase)) == "home");
    CHECK(s.newProject.enabled);
    CHECK(s.open.enabled);
    CHECK_FALSE(s.save.enabled);
    CHECK_FALSE(s.close.enabled);
    CHECK_FALSE(s.import.enabled);
    CHECK(s.banners.empty());
    // An untitled session is never dirty (D5), whatever the counter says.
    json j = infoNone();
    j["revisions"]["dirty"] = true;
    CHECK_FALSE(deriveAppState(j, {}).dirty);
}

TEST_CASE("App state: open clean and dirty come from revisions.dirty", "[studio][app_state]") {
    AppState s = deriveAppState(infoOpen(), {});
    CHECK(s.phase == AppPhase::Project);
    CHECK(s.name == "Tide Garden");
    CHECK(s.file == "/p/Tide Garden/Tide Garden.json");
    CHECK(s.folder == "/p/Tide Garden");
    CHECK(s.hasComposition);
    CHECK_FALSE(s.dirty);
    CHECK(s.save.enabled);
    CHECK(s.close.enabled);
    CHECK(s.import.enabled);
    s = deriveAppState(infoOpen("/p/Tide Garden/Tide Garden.json", true), {});
    CHECK(s.dirty);
}

TEST_CASE("App state: opening replaces the body and refuses every lifecycle action", "[studio][app_state]") {
    StudioFacts facts;
    facts.opening = "Neon Dreams";
    facts.openingStage = "scene";
    const AppState s = deriveAppState(infoOpen(), facts);
    CHECK(s.phase == AppPhase::Opening);
    CHECK(s.openingName == "Neon Dreams");
    CHECK(s.openingStage == "scene");
    CHECK_FALSE(s.open.enabled);
    CHECK(s.open.reason == "A project is opening");
    CHECK_FALSE(s.save.enabled);
}

namespace {

// session.info.project with ADR-2208's asset-root report in it.
json infoWithReport(const char* rootState, json unresolved = json::array(), bool withFlag = true) {
    json j = infoOpen();
    j["project"]["assetRootState"] = rootState;
    j["project"]["unresolvedCount"] = unresolved.size();
    j["project"]["unresolved"] = unresolved;
    j["project"]["externalCount"] = 0;
    j["project"]["external"] = json::array();
    j["project"]["unmanagedCount"] = 0;
    j["project"]["unmanaged"] = json::array();
    if (withFlag) {
        j["project"]["degraded"] = !unresolved.empty() || std::string(rootState) == "unwritable";
    }
    return j;
}

json broken(const char* kind, const char* path, const char* reason, const char* message = "") {
    return json{{"pointer", "/x"}, {"path", path}, {"kind", kind}, {"reason", reason}, {"message", message}};
}

} // namespace

TEST_CASE("App state: degraded comes from the asset report, with the reason for each file", "[studio][app_state]") {
    const json unresolved = json::array({broken("audio", "song.wav", "missing"),
                                         broken("environment", "sky.exr", "undecodable", "not an EXR"),
                                         broken("stem", "../x/bass.wav", "refused")});
    AppState s = deriveAppState(infoWithReport("ok", unresolved), {});
    CHECK(s.degraded);
    REQUIRE(s.unresolved.size() == 3);
    CHECK(s.unresolved[1].reason == "undecodable");
    REQUIRE(s.issues.size() == 3);
    CHECK(s.issues[0] == "audio: song.wav (not found)");
    CHECK(s.issues[1] == "environment: sky.exr (can't be read: not an EXR)");
    CHECK(s.issues[2] == "stem: ../x/bass.wav (not allowed)");
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("3 files are missing"));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("saving keeps the references"));

    // Dismissed for the session: still degraded (Overview's issues), no banner.
    StudioFacts facts;
    facts.degradedDismissed = true;
    s = deriveAppState(infoWithReport("ok", unresolved), facts);
    CHECK(s.degraded);
    CHECK_FALSE(hasBanner(s, BannerKind::Degraded));

    // The open's own unresolved list no longer decides anything: the report does.
    OpenRecord open;
    open.file = "/p/Tide Garden/Tide Garden.json";
    open.unresolved = json::array({broken("scene", "scene.json", "missing")});
    StudioFacts opened;
    opened.lastOpen = open;
    s = deriveAppState(infoWithReport("ok"), opened);
    CHECK_FALSE(s.degraded);
    CHECK(s.issues.empty());
    CHECK(s.banners.empty());
}

TEST_CASE("App state: a stem that is not there is listed once", "[studio][app_state]") {
    OpenRecord open;
    open.file = "/p/Tide Garden/Tide Garden.json";
    const std::string bass = "stem 'Bass' (bass.wav): cannot be decoded: audio file not found: /p/Tide Garden/stems/bass.wav";
    const std::string drums = "stem 'Drums' (drums.wav): cannot be decoded: audio file not found: /p/Tide Garden/stems/drums.wav";
    const std::string silent = "stem 'Bass' (bass.wav): every sample is silent; its signals will stay at 0";
    open.warnings = {bass, drums, silent};
    StudioFacts facts;
    facts.lastOpen = open;
    json info = infoWithReport("ok", json::array({broken("stem", "stems/bass.wav", "missing")}));
    info["project"]["file"] = open.file;
    const AppState s = deriveAppState(info, facts);
    // The file the report names, the one it does not, and a different thing said of the first.
    CHECK(s.issues == std::vector<std::string>{"stem: stems/bass.wav (not found)", drums, silent});
}

TEST_CASE("App state: each asset root state has its own wording", "[studio][app_state]") {
    AppState s = deriveAppState(infoWithReport("ok"), {});
    CHECK_FALSE(s.degraded);
    CHECK(s.banners.empty());

    // No assets folder, and nothing that needs one: nothing to say.
    s = deriveAppState(infoWithReport("missing"), {});
    CHECK_FALSE(s.degraded);
    CHECK(s.banners.empty());
    CHECK(s.issues.empty());
    CHECK(s.assetRootState == "missing");

    // A file that is somewhere else does not need it either.
    s = deriveAppState(infoWithReport("missing", json::array({broken("audio", "../song.wav", "missing")})), {});
    CHECK(s.issues == std::vector<std::string>{"audio: ../song.wav (not found)"});
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, !ContainsSubstring("assets folder"));

    // One that should be in it does, however it is written.
    for (const char* written : {"assets/models/tree.glb", "./assets/models/tree.glb", "asset://project/models/tree.glb",
                                "/p/Tide Garden/assets/models/tree.glb"}) {
        INFO(written);
        json info = infoWithReport("missing", json::array({broken("environment", written, "missing")}));
        info["project"]["assetRoot"] = "/p/Tide Garden/assets";
        s = deriveAppState(info, {});
        CHECK(s.degraded);
        REQUIRE(hasBanner(s, BannerKind::Degraded));
        CHECK_THAT(s.banners.back().text, ContainsSubstring("assets folder is missing"));
        CHECK_THAT(s.banners.back().text, ContainsSubstring("1 file is missing"));
        REQUIRE(s.issues.size() == 2);
        CHECK_THAT(s.issues.front(), ContainsSubstring("assets folder is missing"));
    }

    s = deriveAppState(infoWithReport("unwritable"), {});
    CHECK(s.degraded);
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("cannot be written to"));

    s = deriveAppState(infoWithReport("none", json::array(), false), {});
    CHECK(s.degraded);
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("no assets folder"));

    // A bad root and broken files say both.
    s = deriveAppState(infoWithReport("unwritable", json::array({broken("audio", "a.wav", "missing")})), {});
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("cannot be written to"));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("1 file is missing"));
    CHECK(s.issues.size() == 2);

    // Without the engine's flag the parts decide (an engine that sends them without it).
    s = deriveAppState(infoWithReport("unwritable", json::array(), false), {});
    CHECK(s.degraded);
    s = deriveAppState(infoWithReport("missing", json::array(), false), {});
    CHECK_FALSE(s.degraded);
}

TEST_CASE("App state: external and unmanaged files are information, never degraded", "[studio][app_state]") {
    json j = infoWithReport("ok");
    j["project"]["externalCount"] = 60;
    j["project"]["external"] = json::array({{{"pointer", "/a"}, {"path", "/Music/song.wav"}, {"kind", "audio"}}});
    j["project"]["unmanagedCount"] = 2;
    j["project"]["unmanaged"] = json::array({{{"pointer", "/b"}, {"path", "stems/bass.wav"}, {"kind", "stem"}}});
    const AppState s = deriveAppState(j, {});
    CHECK_FALSE(s.degraded);
    CHECK(s.banners.empty());
    CHECK(s.issues.empty());
    CHECK(s.externalCount == 60u);
    CHECK(s.unmanagedCount == 2u);
    REQUIRE(s.external.size() == 1);
    CHECK(s.external[0].path == "/Music/song.wav");
    REQUIRE(s.unmanaged.size() == 1);
    CHECK(s.unmanaged[0].path == "stems/bass.wav");
}

TEST_CASE("App state: free-text open warnings stay their own banner beside the report", "[studio][app_state]") {
    StudioFacts facts;
    OpenRecord open;
    open.file = "/p/Tide Garden/Tide Garden.json";
    open.warnings = {"audio 'song.wav' not found"};
    facts.lastOpen = open;
    AppState s = deriveAppState(infoWithReport("ok"), facts);
    CHECK_FALSE(s.degraded);
    REQUIRE(hasBanner(s, BannerKind::Warnings));
    CHECK(s.banners.back().text == "1 warning when this project opened.");

    // Degraded wins the one slot, and the warning is still listed for Overview.
    s = deriveAppState(infoWithReport("ok", json::array({broken("audio", "song.wav", "missing")})), facts);
    CHECK(s.degraded);
    CHECK(hasBanner(s, BannerKind::Degraded));
    CHECK_FALSE(hasBanner(s, BannerKind::Warnings));
    REQUIRE(s.issues.size() == 2);
    CHECK(s.issues[1] == "audio 'song.wav' not found");

    // Another project is open now (an agent opened it): that open's warnings are not about this one.
    s = deriveAppState(infoOpen("/p/Other/Other.json"), facts);
    CHECK(s.warnings.empty());
}

TEST_CASE("App state: the engine's own degraded fields are read when it sends them, never invented",
          "[studio][app_state]") {
    // ADR-2208: session.info.project carries these; an engine that sends none leaves them absent.
    AppState s = deriveAppState(infoOpen(), {});
    CHECK_FALSE(s.unresolvedCount.has_value());
    CHECK_FALSE(s.externalCount.has_value());
    CHECK_FALSE(s.assetRoot.has_value());

    json j = infoOpen();
    j["project"]["degraded"] = true;
    j["project"]["unresolvedCount"] = 3;
    j["project"]["externalCount"] = 12;
    j["project"]["assetRoot"] = "/p/Tide Garden/assets";
    s = deriveAppState(j, {});
    CHECK(s.degraded);
    CHECK(s.unresolvedCount == 3u);
    CHECK(s.externalCount == 12u);
    CHECK(s.assetRoot == "/p/Tide Garden/assets");
    REQUIRE(hasBanner(s, BannerKind::Degraded));
    CHECK_THAT(s.banners.back().text, ContainsSubstring("3 files are missing"));

    // External references alone are not missing files: a count without the engine's flag is not degraded.
    json ext = infoOpen();
    ext["project"]["degraded"] = false;
    ext["project"]["unresolvedCount"] = 2;
    ext["project"]["externalCount"] = 2;
    CHECK_FALSE(deriveAppState(ext, {}).degraded);

    // A root that is not ok is.
    json root = infoOpen();
    root["project"]["assetRootState"] = "unwritable";
    s = deriveAppState(root, {});
    CHECK(s.degraded);
    CHECK(s.assetRootState == "unwritable");
    REQUIRE_FALSE(s.issues.empty());
    CHECK_THAT(s.issues.front(), ContainsSubstring("cannot be written to"));
}

TEST_CASE("App state: an example is the index's file, opened in place", "[studio][app_state]") {
    StudioFacts facts;
    facts.exampleFiles = {"/repo/tests/fixtures/response-board/audio-response-lab.json"};
    AppState s = deriveAppState(infoOpen("/repo/tests/fixtures/response-board/./audio-response-lab.json"), facts);
    CHECK(s.example);
    CHECK(hasBanner(s, BannerKind::Example));
    s = deriveAppState(infoOpen(), facts);
    CHECK_FALSE(s.example);
}

TEST_CASE("App state: read-only from project.writable; Save refused, Save As offered", "[studio][app_state]") {
    const AppState s = deriveAppState(infoOpen("/p/x/x.json", false, false), {});
    CHECK(s.readOnly);
    CHECK(hasBanner(s, BannerKind::ReadOnly));
    CHECK_FALSE(s.save.enabled);
    CHECK_THAT(s.save.reason, ContainsSubstring("save a copy"));
    CHECK(s.saveAs.enabled);
}

TEST_CASE("App state: a project that was moved while it was open says so, and not that it is read-only", "[studio][app_state][moved]") {
    StudioFacts facts;
    facts.gone = true;
    const AppState s = deriveAppState(infoOpen("/p/x/x.json", false, false), facts);
    CHECK_FALSE(s.save.enabled);
    CHECK_THAT(s.save.reason, ContainsSubstring("no longer where it was opened"));
    CHECK(s.saveAs.enabled);
    REQUIRE(hasBanner(s, BannerKind::ReadOnly));
    for (const Banner& b : s.banners) {
        CHECK(b.text.find("Read-only") == std::string::npos);
    }
}

TEST_CASE("App state: a failed open is a sheet over what was there", "[studio][app_state]") {
    StudioFacts facts;
    OpenRecord failed;
    failed.file = "/p/broken/broken.json";
    failed.error = ToolError{"UNAVAILABLE", "not a project", "nothing changed", json{{"previousLost", false}}};
    facts.lastOpen = failed;

    // Over the project that is still open, unchanged.
    AppState s = deriveAppState(infoOpen(), facts);
    CHECK(s.phase == AppPhase::Project);
    REQUIRE(s.openFailed.has_value());
    CHECK(s.openFailed->file == "/p/broken/broken.json");
    CHECK_FALSE(s.previousLost);
    CHECK_FALSE(s.degraded); // a failure's warnings never mark the open project

    // ADR-2164's fallback: the old project is gone; Home is underneath the sheet.
    facts.lastOpen->error->details = json{{"previousLost", true}};
    s = deriveAppState(infoNone(), facts);
    CHECK(s.phase == AppPhase::Home);
    CHECK(s.previousLost);
    CHECK(s.openFailed.has_value());
}

TEST_CASE("App state: closed from elsewhere goes Home with a notice naming who", "[studio][app_state]") {
    StudioFacts facts;
    facts.closedBy = "the orchestrator";
    AppState s = deriveAppState(infoNone(), facts);
    CHECK(s.phase == AppPhase::Home);
    CHECK(s.closedFromElsewhere == "the orchestrator");
    // Not while a project is open (the notice belongs to the close).
    s = deriveAppState(infoOpen(), facts);
    CHECK_FALSE(s.closedFromElsewhere.has_value());
}

TEST_CASE("App state: saving and a failed save", "[studio][app_state]") {
    StudioFacts facts;
    facts.saving = true;
    AppState s = deriveAppState(infoOpen(), facts);
    CHECK(s.saving);
    CHECK_FALSE(s.save.enabled);
    CHECK_FALSE(s.saveAs.enabled);
    CHECK(s.save.reason == "Saving...");

    facts.saving = false;
    facts.saveError = ToolError{"PERMISSION_DENIED", "outside the write roots", "pick the folder in the dialog", nullptr};
    s = deriveAppState(infoOpen(), facts);
    REQUIRE(s.saveFailed.has_value());
    CHECK(s.saveFailed->recovery == "pick the folder in the dialog");
    CHECK(s.save.enabled); // retry
}

TEST_CASE("App state: a show comes from show.active, with its reasons and the GPU lock", "[studio][app_state]") {
    json j = infoOpen();
    j["show"] = {{"active", true},
                 {"reasons", {"output", "share"}},
                 {"remainingSeconds", nullptr},
                 {"gpuLock", {{"held", true}, {"contended", false}, {"holder", nullptr}}}};
    AppState s = deriveAppState(j, {});
    CHECK(s.showActive);
    CHECK(s.showReasons == std::vector<std::string>{"output", "share"});
    CHECK_FALSE(s.performance);
    CHECK(s.gpuLockHeld);
    CHECK_FALSE(s.gpuLockHolder.has_value());
    CHECK(showIndicatorText(s) == "Show: output, share");
    // No project is replaced, imported into or saved during a show.
    CHECK_FALSE(s.open.enabled);
    CHECK_FALSE(s.newProject.enabled);
    CHECK_FALSE(s.close.enabled);
    CHECK_FALSE(s.import.enabled);
    CHECK_THAT(s.open.reason, ContainsSubstring("A show is running (output, share)"));
    CHECK_FALSE(s.save.enabled);
    CHECK_FALSE(s.saveAs.enabled);

    // The show-definition branch's performance reason, and another process holding the lock.
    j["show"]["reasons"] = {"performance"};
    j["show"]["gpuLock"] = {{"held", false}, {"contended", true}, {"holder", {{"pid", 42}, {"name", "avgen render"}}}};
    j["show"]["remainingSeconds"] = 12.5;
    s = deriveAppState(j, {});
    CHECK(s.performance);
    CHECK(s.gpuLockHolder == "avgen render");
    CHECK(s.showRemainingSeconds == 12.5);

    // Playing is a fact the engine reports, never inferred here: no show, no indicator.
    CHECK(showIndicatorText(deriveAppState(infoOpen(), {})).empty());
}

TEST_CASE("App state: Perform mode and busy", "[studio][app_state]") {
    StudioFacts facts;
    facts.perform = true;
    AppState s = deriveAppState(infoOpen(), facts);
    CHECK(s.perform);
    CHECK(s.open.reason == "Leave Perform first");

    facts = {};
    facts.jobsActive = 2;
    s = deriveAppState(infoOpen(), facts);
    CHECK(s.busy);
    CHECK(s.open.enabled); // a render does not stop the person opening a project

    facts.agentTasksActive = 1;
    s = deriveAppState(infoOpen(), facts);
    CHECK(s.busy);
    // One writer at a time: lifecycle and imports wait for the agent.
    CHECK_FALSE(s.open.enabled);
    CHECK_FALSE(s.import.enabled);
    CHECK_THAT(s.open.reason, ContainsSubstring("An agent is working"));
    CHECK(s.save.enabled);
}

TEST_CASE("App state: scratch work is an --audio run with no project file", "[studio][app_state]") {
    StudioFacts facts;
    facts.scratchRun = true;
    json j = infoNone();
    j["revisions"]["dirty"] = true;
    const AppState s = deriveAppState(j, facts);
    CHECK(s.phase == AppPhase::Project);
    CHECK(s.scratch);
    CHECK(s.name == "Scratch");
    CHECK(hasBanner(s, BannerKind::Scratch));
    CHECK_FALSE(s.save.enabled);
    CHECK(s.saveAs.enabled);
    CHECK_FALSE(s.close.enabled);
}

TEST_CASE("App state: banners stack in a fixed order", "[studio][app_state]") {
    StudioFacts facts;
    facts.exampleFiles = {"/e/e.json"};
    OpenRecord open;
    open.file = "/e/e.json";
    facts.lastOpen = open;
    json info = infoWithReport("ok", json::array({broken("audio", "song.wav", "missing")}));
    info["project"]["file"] = "/e/e.json";
    info["project"]["writable"] = false;
    const AppState s = deriveAppState(info, facts);
    REQUIRE(s.banners.size() == 3);
    CHECK(s.banners[0].kind == BannerKind::ReadOnly);
    CHECK(s.banners[1].kind == BannerKind::Example);
    CHECK(s.banners[2].kind == BannerKind::Degraded);
    CHECK(std::string(bannerKindName(s.banners[2].kind)) == "degraded");
}

TEST_CASE("App state: free-text open warnings are warnings, not missing files", "[studio][app_state]") {
    // Owner report, 2026-11-30: Audio Response Lab opened with one route warning ("route 29 ... does nothing") and the
    // banner said "1 file is missing". A warning is not a missing file; only structured unresolved references, the
    // engine's degraded flag or the root state may say files are missing.
    StudioFacts facts;
    OpenRecord open;
    open.file = "/p/Tide Garden/Tide Garden.json";
    open.warnings = {"route 29 (beat.source -> procedural/cManual/material/emissive) does nothing"};
    facts.lastOpen = open;
    AppState s = deriveAppState(infoOpen(), facts);
    CHECK_FALSE(s.degraded);
    REQUIRE(s.issues.size() == 1); // still listed for Overview's Needs attention
    CHECK_FALSE(hasBanner(s, BannerKind::Degraded));
    REQUIRE(hasBanner(s, BannerKind::Warnings));
    CHECK(s.banners.back().text == "1 warning when this project opened.");

    facts.lastOpen->warnings.push_back("project references unknown parameter 'a/b'; not applied");
    s = deriveAppState(infoOpen(), facts);
    CHECK(s.banners.back().text == "2 warnings when this project opened.");

    facts.degradedDismissed = true; // Dismiss hides it for the session, as it does the degraded banner
    s = deriveAppState(infoOpen(), facts);
    CHECK_FALSE(hasBanner(s, BannerKind::Warnings));
}

TEST_CASE("App state: a missing file the report lists is not repeated by the engine's own warning for it",
          "[studio][app_state]") {
    const json unresolved = json::array({broken("audio", "audio/song.wav", "missing"),
                                         broken("environment", "sky.hdr", "undecodable", "not an HDR image")});
    OpenRecord open;
    open.file = "/p/Tide Garden/Tide Garden.json";
    open.warnings = {"audio: cannot open '/p/Tide Garden/audio/song.wav': No such file or directory",
                     "environment: 'sky.hdr' is not an HDR (Radiance .hdr) image",
                     "audio: another file.wav could not be decoded", // same prefix, a different file
                     "route 29 does nothing"};
    StudioFacts facts;
    facts.lastOpen = open;
    const AppState s = deriveAppState(infoWithReport("ok", unresolved), facts);
    REQUIRE(s.issues.size() == 4);
    CHECK(s.issues[0] == "audio: audio/song.wav (not found)");
    CHECK(s.issues[1] == "environment: sky.hdr (can't be read: not an HDR image)");
    CHECK(s.issues[2] == "audio: another file.wav could not be decoded");
    CHECK(s.issues[3] == "route 29 does nothing");
    CHECK(s.warnings.size() == 4); // the open's own list is untouched
}

TEST_CASE("App state: during a show Save is refused like the rest, and each refusal has plain words",
          "[studio][app_state][save]") {
    json j = infoOpen();
    j["show"] = {{"active", true}, {"reasons", json::array({"output"})}};
    AppState s = deriveAppState(j, {});
    CHECK_FALSE(s.save.enabled);
    CHECK_FALSE(s.saveAs.enabled);
    CHECK(notSavedText(s, "") == "Not saved: stop the show first, then save.");
    s = deriveAppState(infoOpen(), {});
    CHECK(notSavedText(s, "import") == "Not saved: Studio is still importing. Try again when it finishes.");
    CHECK(notSavedText(s, "check") == "Not saved: Studio is still checking the project. Try again when it finishes.");
    CHECK(notSavedText(s, "save").empty());
    // Making a new project opens it on the way: what the person asked for is what is named.
    s.phase = AppPhase::Opening;
    CHECK(notSavedText(s, "new") == "Not saved: Studio is still creating a project. Try again when it finishes.");
    CHECK(notSavedText(s, "") == "Not saved: Studio is still opening a project. Try again when it finishes.");
}

TEST_CASE("App state: a renamed project that is still being written says when it goes on", "[studio][app_state][moved][follow]") {
    StudioFacts facts;
    facts.gone = true;
    facts.followsWhen = "the render ends";
    const AppState s = deriveAppState(infoOpen("/p/x/x.json", false, false), facts);
    CHECK_FALSE(s.save.enabled);
    CHECK_THAT(s.save.reason, ContainsSubstring("can be saved when the render ends"));
    CHECK(s.saveAs.enabled);
    REQUIRE(hasBanner(s, BannerKind::ReadOnly));
    for (const Banner& b : s.banners) {
        if (b.kind == BannerKind::ReadOnly) {
            CHECK_THAT(b.text, ContainsSubstring("goes on there when the render ends."));
        }
    }
}

TEST_CASE("App state: what is off in a project from someone else is one line, not also missing files", "[studio][app_state][adr3500]") {
    json j = infoWithReport("ok", json::array({broken("audio", "/songs/tide.wav", "missing", avgen::fence::kOutside)}));
    StudioFacts facts;
    CHECK(hasBanner(deriveAppState(j, facts), BannerKind::Degraded));

    facts.leftOut = {{"file", "tide.wav", "/songs/tide.wav", "/songs/tide.wav"}, {"file", "low.wav", "/songs/low.wav", "/songs/low.wav"},
                     {"sending", "10.0.0.5:9000", "", ""}};
    AppState s = deriveAppState(j, facts);
    REQUIRE(hasBanner(s, BannerKind::Arrived));
    CHECK(s.banners.back().text == "This project came from someone else. 2 things in it are off."); // kinds, as the rows are
    CHECK_FALSE(hasBanner(s, BannerKind::Degraded));
    CHECK(s.allow.enabled);

    // The open's own words for the same files are not a second line; any other warning still is.
    OpenRecord rec;
    rec.file = s.file;
    rec.warnings = {"audio: audio clip 'tide.wav': 'tide.wav' is outside the project it came with",
                    "stem 'Low' (low.wav): cannot be decoded: 'low.wav' is outside the project it came with"};
    facts.lastOpen = rec;
    s = deriveAppState(j, facts);
    CHECK(s.warnings.empty());
    CHECK_FALSE(hasBanner(s, BannerKind::Warnings));
    facts.lastOpen->warnings.push_back("routes[0]: unknown target");
    s = deriveAppState(j, facts);
    CHECK(s.warnings.size() == 1);
    CHECK(hasBanner(s, BannerKind::Warnings));
    facts.lastOpen.reset();

    facts.leftOut.resize(1);
    CHECK(deriveAppState(j, facts).banners.back().text == "This project came from someone else. 1 thing in it is off.");

    facts.arrivedDismissed = true;
    s = deriveAppState(j, facts);
    CHECK_FALSE(hasBanner(s, BannerKind::Arrived));
    CHECK_FALSE(hasBanner(s, BannerKind::Degraded));
    CHECK(s.leftOut.size() == 1);

    facts.arrivedDismissed = false;
    j["show"]["active"] = true;
    s = deriveAppState(j, facts);
    CHECK_FALSE(hasBanner(s, BannerKind::Arrived));
    CHECK_FALSE(s.allow.enabled);
    CHECK(s.allow.reason == "Stop the show first");
}
