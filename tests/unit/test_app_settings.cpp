#include "app/settings.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace avgen;

TEST_CASE("application appearance preference round-trips", "[app][settings][ui]") {
    app::AppSettings settings;
    settings.appearance = app::AppearanceTheme::Light;
    const auto document = settings.toJson();
    REQUIRE(document.at("general").at("appearance") == "Light");
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    CHECK(loaded->appearance == app::AppearanceTheme::Light);
    CHECK(loaded->canvasRenderScale == settings.canvasRenderScale);
}

TEST_CASE("invalid application appearance is rejected safely", "[app][settings][ui]") {
    app::AppSettings settings;
    auto document = settings.toJson();
    document["general"]["appearance"] = "Solarized";
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());
    document["general"]["appearance"] = 4;
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());
}


// ---- the output preview's view state (ADR-225, ADR-246) -----------------------------------------
//
// ADR-225: a setting the application does not keep is not a setting. The view mode is the one that
// matters most here -- a person who works in Output Frame mode and finds the editor back in
// Workspace every launch has a toggle, not a mode -- but every toggle on the toolbar is checked,
// because the way this goes wrong is one field quietly missing from `toJson` and nothing saying so.
//
// The round trip is asserted through the *file*, not only through the JSON object, because the two
// have failed apart before in this project: a document that serialises correctly and is then
// written with a save path nobody set is still a setting nobody keeps.

TEST_CASE("the output preview's view state survives a save and a load", "[app][settings][preview]") {
    app::AppSettings settings;
    settings.preview.mode = ui::PreviewViewMode::OutputFrame;
    settings.preview.outside = ui::OutsideFrame::Hide;
    settings.preview.quality = ui::PreviewQuality::Native;
    settings.preview.zoom = ui::PreviewZoom{false, 0.5f};
    settings.preview.guides.safeAreas = true;
    settings.preview.guides.thirds = true;
    settings.preview.guides.centreCross = true;
    settings.preview.guides.frameBorder = false;
    settings.preview.guides.safe.actionFraction = 0.90f;
    settings.preview.guides.safe.titleFraction = 0.80f;
    settings.preview.toolbar = false;

    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "avgen-output-preview-settings";
    std::filesystem::remove_all(dir);
    const std::filesystem::path file = app::AppSettings::pathIn(dir);
    REQUIRE(settings.save(file).has_value());
    REQUIRE(std::filesystem::exists(file));

    const auto loaded = app::AppSettings::load(file);
    REQUIRE(loaded.has_value());
    CHECK(loaded->preview.mode == ui::PreviewViewMode::OutputFrame);
    CHECK(loaded->preview.outside == ui::OutsideFrame::Hide);
    CHECK(loaded->preview.quality == ui::PreviewQuality::Native);
    CHECK_FALSE(loaded->preview.zoom.fit);
    CHECK(loaded->preview.zoom.scale == 0.5f);
    CHECK(loaded->preview.guides.safeAreas);
    CHECK(loaded->preview.guides.thirds);
    CHECK(loaded->preview.guides.centreCross);
    CHECK_FALSE(loaded->preview.guides.frameBorder);
    CHECK(loaded->preview.guides.safe.actionFraction == 0.90f);
    CHECK(loaded->preview.guides.safe.titleFraction == 0.80f);
    CHECK_FALSE(loaded->preview.toolbar);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a settings file from before the output preview still opens", "[app][settings][preview]") {
    // The one that decides whether this change can ship: everybody's existing settings.json has no
    // "outputPreview" block at all, and it has to load onto the defaults rather than be refused.
    app::AppSettings settings;
    auto document = settings.toJson();
    document.erase("outputPreview");
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    // And the default is the editor everyone already has: the flexible canvas, unchanged.
    CHECK(loaded->preview.mode == ui::PreviewViewMode::Workspace);
    CHECK(loaded->preview.zoom.fit);
}

TEST_CASE("an output preview state that is not a state is refused, not repaired",
          "[app][settings][preview]") {
    app::AppSettings settings;
    auto document = settings.toJson();

    document["outputPreview"]["mode"] = "cinemascope";
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());
    document["outputPreview"]["mode"] = 3;
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());

    document = settings.toJson();
    document["outputPreview"]["quality"] = "cinematic";
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());

    document = settings.toJson();
    document["outputPreview"]["outside"] = "blur";
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());

    // A title-safe area outside the action-safe area draws two boxes in the wrong order and looks
    // entirely plausible on screen. Refused loudly rather than clamped quietly.
    document = settings.toJson();
    document["outputPreview"]["titleSafe"] = 0.99f;
    const auto inverted = app::AppSettings::fromJson(document);
    CHECK_FALSE(inverted.has_value());

    document = settings.toJson();
    document["outputPreview"]["zoomFit"] = false;
    document["outputPreview"]["zoomScale"] = 0.0f;
    CHECK_FALSE(app::AppSettings::fromJson(document).has_value());
}

TEST_CASE("the pan and the fullscreen state are deliberately not kept", "[app][settings][preview]") {
    // Not an oversight, and worth a case so it stays deliberate. A pan only means anything against
    // the canvas size it was made at, so restoring one onto a differently sized window puts the
    // frame somewhere nobody asked for; and a session that exits in fullscreen preview must not
    // reopen with every panel closed and no memory of which ones they were.
    app::AppSettings settings;
    settings.preview.panX = 120.0f;
    settings.preview.panY = -40.0f;
    settings.preview.fullscreen = true;
    const auto document = settings.toJson();
    REQUIRE(document.contains("outputPreview"));
    CHECK_FALSE(document.at("outputPreview").contains("panX"));
    CHECK_FALSE(document.at("outputPreview").contains("fullscreen"));
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    CHECK(loaded->preview.panX == 0.0f);
    CHECK_FALSE(loaded->preview.fullscreen);
}

TEST_CASE("Suspending the viewport during a render is remembered", "[settings][viewport]") {
    // ADR-364 / ADR-225. The default is on, so the value that has to survive is OFF -- a writer
    // that emitted nothing would pass a test that saved the default and read it back.
    app::AppSettings settings;
    REQUIRE(settings.suspendViewportDuringRender);   // the premise; if this flips, so must the test
    settings.suspendViewportDuringRender = false;

    const auto first = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(first.has_value());
    CHECK_FALSE(first->suspendViewportDuringRender);

    // Twice, per ADR-350: a writer that echoes what it parsed can still lose it on the way back.
    const auto second = app::AppSettings::fromJson(first->toJson());
    REQUIRE(second.has_value());
    CHECK_FALSE(second->suspendViewportDuringRender);

    // A settings file written before the option existed keeps the default rather than reading a
    // missing key as false, which would silently reverse the behaviour for everyone who upgrades.
    auto older = settings.toJson();
    older["general"].erase("suspendViewportDuringRender");
    const auto upgraded = app::AppSettings::fromJson(older);
    REQUIRE(upgraded.has_value());
    CHECK(upgraded->suspendViewportDuringRender);
}

// ---- the adaptive render scale (ADR-480) --------------------------------------------------------
//
// ADR-225 again: a setting the application does not keep is not a setting. This one is a checkbox
// and a slider that a person reaches for precisely when the editor is unusable, so "it was off
// again after a restart" is the worst possible failure for it.
TEST_CASE("the live quality and target round-trip; the target is clamped, an unknown level refused",
          "[app][settings][ui][resolution][live-quality]") {
    app::AppSettings settings;
    // Automatic at 60 fps by default (ADR-1080/1083): the manual lever it replaces was a slider
    // nobody ever moved.
    CHECK_FALSE(settings.liveQualityPinned.has_value());
    CHECK(settings.liveTargetFps == 60);
    CHECK(settings.toJson().at("general").at("liveQuality") == "auto");

    settings.liveQualityPinned = app::LiveQualityLevel::Low;
    settings.liveTargetFps = 120;
    const auto document = settings.toJson();
    REQUIRE(document.at("general").at("liveQuality") == "low");
    REQUIRE(document.at("general").at("liveTargetFps") == 120);
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->liveQualityPinned.has_value());
    CHECK(*loaded->liveQualityPinned == app::LiveQualityLevel::Low);
    CHECK(loaded->liveTargetFps == 120);

    {
        // A level this build does not know is refused, as the antialiasing mode is.
        auto doc = document;
        doc["general"]["liveQuality"] = "potato";
        CHECK_FALSE(app::AppSettings::fromJson(doc).has_value());
    }
    {
        // A hand-edited target: clamped, not refused.
        auto doc = document;
        doc["general"]["liveTargetFps"] = 1000;
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK(out->liveTargetFps == app::kLiveTargetFpsMax);
        doc["general"]["liveTargetFps"] = 0;
        const auto low = app::AppSettings::fromJson(doc);
        REQUIRE(low.has_value());
        CHECK(low->liveTargetFps == app::kLiveTargetFpsMin);
    }
    {
        // A file written before this existed: the defaults are the answer, not a refusal.
        auto doc = document;
        doc["general"].erase("liveQuality");
        doc["general"].erase("liveTargetFps");
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK_FALSE(out->liveQualityPinned.has_value());
        CHECK(out->liveTargetFps == 60);
    }
}

// ADR-1107: the live frame cap is on by default, round-trips, and a file without it (every file written
// before it existed) gets the default.
TEST_CASE("the live frame cap round-trips and defaults on", "[app][settings][live-quality]") {
    app::AppSettings settings;
    CHECK(settings.liveFrameCap);
    CHECK(settings.toJson().at("general").at("liveFrameCap") == true);
    settings.liveFrameCap = false;
    const auto document = settings.toJson();
    REQUIRE(document.at("general").at("liveFrameCap") == false);
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    CHECK_FALSE(loaded->liveFrameCap);
    {
        auto doc = document;
        doc["general"].erase("liveFrameCap");
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK(out->liveFrameCap);
    }
    {
        // Not a bool: the default stands and the rest of the file still loads.
        auto doc = document;
        doc["general"]["liveFrameCap"] = "yes";
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK(out->liveFrameCap);
    }
}

// ADR-1024: the live antialiasing and the adaptive scale's floor. Per machine, like the budget.
TEST_CASE("the live antialiasing and the lowest adaptive scale round-trip", "[unit][settings][adr1024]") {
    app::AppSettings settings;
    CHECK(settings.liveAntialias);             // FXAA by default
    CHECK(settings.adaptiveCanvasFloor == app::kLiveScaleFloorMin); // the ladder's own floor by default

    settings.liveAntialias = false;
    settings.adaptiveCanvasFloor = 0.85f;
    const auto document = settings.toJson();
    CHECK(document.at("general").at("liveAntialias") == "off");
    const auto loaded = app::AppSettings::fromJson(document);
    REQUIRE(loaded.has_value());
    CHECK_FALSE(loaded->liveAntialias);
    CHECK(loaded->adaptiveCanvasFloor == 0.85f);

    {
        // A name this build does not know is refused, as the view mode is.
        auto doc = document;
        doc["general"]["liveAntialias"] = "taa";
        CHECK_FALSE(app::AppSettings::fromJson(doc).has_value());
    }
    {
        // Out of the ladder's range: clamped, not refused.
        auto doc = document;
        doc["general"]["adaptiveCanvasFloor"] = 0.1;
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK(out->adaptiveCanvasFloor == app::kLiveScaleFloorMin);
    }
    {
        // A file written before this existed.
        auto doc = document;
        doc["general"].erase("liveAntialias");
        doc["general"].erase("adaptiveCanvasFloor");
        const auto out = app::AppSettings::fromJson(doc);
        REQUIRE(out.has_value());
        CHECK(out->liveAntialias);
        CHECK(out->adaptiveCanvasFloor == app::kLiveScaleFloorMin);
    }
}

TEST_CASE("Settings remember each device's input channel map by device id (ADR-1521)", "[settings][multichannel]") {
    app::AppSettings s;
    s.live.audioInput = "AppleUSBAudioEngine:Universal Audio:Volt 876:1";
    s.live.inputSources["AppleUSBAudioEngine:Universal Audio:Volt 876:1"] = {
        {.key = "drums", .label = "Drum bus", .channel = 0, .pair = true, .role = audio::SourceRole::Drums},
        {.key = "bass", .label = "Bass DI", .channel = 2, .gainDb = 9.5f}}; // ADR-1582: the trim travels with the map
    s.live.inputMain["AppleUSBAudioEngine:Universal Audio:Volt 876:1"] = {6, 7};
    const nlohmann::json j = s.toJson();
    CHECK(j["live"]["inputMain"]["AppleUSBAudioEngine:Universal Audio:Volt 876:1"] == nlohmann::json::array({7, 8}));
    // Channels are 1-based in the file, as the interface's front panel numbers them.
    CHECK(j["live"]["inputSources"]["AppleUSBAudioEngine:Universal Audio:Volt 876:1"][0]["channel"] == 1);
    CHECK_FALSE(j["live"]["inputSources"]["AppleUSBAudioEngine:Universal Audio:Volt 876:1"][0].contains("gainDb"));
    CHECK(j["live"]["inputSources"]["AppleUSBAudioEngine:Universal Audio:Volt 876:1"][1]["gainDb"] == 9.5);
    auto back = app::AppSettings::fromJson(j);
    REQUIRE(back.has_value());
    CHECK(back->live.inputSources == s.live.inputSources);
    CHECK(back->live.inputMain == s.live.inputMain);
    // A malformed row is dropped, not the file.
    nlohmann::json bad = j;
    bad["live"]["inputSources"]["x"] = nlohmann::json::array({{{"label", "no channel"}}, {{"channel", 3}}});
    auto lenient = app::AppSettings::fromJson(bad);
    REQUIRE(lenient.has_value());
    REQUIRE(lenient->live.inputSources["x"].size() == 1);
    CHECK(lenient->live.inputSources["x"][0].channel == 2);
}

TEST_CASE("Studio's project settings are remembered", "[settings][studio]") {
    // ADR-2276: manual-only mode. The default is off, so the value that has to survive is ON.
    app::AppSettings settings;
    REQUIRE_FALSE(settings.studio.manualOnly);
    settings.studio.manualOnly = true;
    const auto first = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(first.has_value());
    const auto second = app::AppSettings::fromJson(first->toJson());
    REQUIRE(second.has_value());
    CHECK(second->studio.manualOnly);
    // ADR-2660: no projects folder is written...
    CHECK_FALSE(settings.toJson().at("studio").contains("projectsLocation"));
    // ...and an older file that has one still loads, the key ignored.
    auto withFolder = settings.toJson();
    withFolder["studio"]["projectsLocation"] = "/Volumes/Work/Shows";
    const auto fromFolder = app::AppSettings::fromJson(withFolder);
    REQUIRE(fromFolder.has_value());
    CHECK(fromFolder->studio.manualOnly);
    CHECK_FALSE(fromFolder->toJson().at("studio").contains("projectsLocation"));

    // A file from before the section keeps the defaults; a wrong type keeps the default too.
    auto older = settings.toJson();
    older.erase("studio");
    const auto fromOlder = app::AppSettings::fromJson(older);
    REQUIRE(fromOlder.has_value());
    CHECK_FALSE(fromOlder->studio.manualOnly);
    auto wrong = settings.toJson();
    wrong["studio"]["manualOnly"] = "yes";
    const auto fromWrong = app::AppSettings::fromJson(wrong);
    REQUIRE(fromWrong.has_value());
    CHECK_FALSE(fromWrong->studio.manualOnly);
}

TEST_CASE("autosave is on by default, and its switch and interval are kept", "[app][settings][autosave]") {
    app::AppSettings settings;
    CHECK(settings.studio.autosave);
    CHECK(settings.studio.autosaveMinutes == 5);
    nlohmann::json older = settings.toJson(); // a file from before the setting existed
    older["studio"].erase("autosave");
    older["studio"].erase("autosaveMinutes");
    const auto upgraded = app::AppSettings::fromJson(older);
    REQUIRE(upgraded.has_value());
    CHECK(upgraded->studio.autosave);
    settings.studio.autosave = false;
    settings.studio.autosaveMinutes = 12;
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    CHECK_FALSE(loaded->studio.autosave);
    CHECK(loaded->studio.autosaveMinutes == 12);
}

TEST_CASE("clean-up is on and balanced by default, and its switch and level are kept", "[app][settings][cleanup]") {
    using Level = app::cleanup::Level;
    app::AppSettings settings;
    CHECK(settings.studio.cleanup);
    CHECK(settings.studio.cleanupKeep == Level::Balanced);
    nlohmann::json older = settings.toJson(); // a file from before the setting existed
    older["studio"].erase("cleanup");
    older["studio"].erase("cleanupKeep");
    const auto upgraded = app::AppSettings::fromJson(older);
    REQUIRE(upgraded.has_value());
    CHECK(upgraded->studio.cleanup);
    CHECK(upgraded->studio.cleanupKeep == Level::Balanced);
    for (const Level level : {Level::Least, Level::Balanced, Level::More}) {
        settings.studio.cleanup = false;
        settings.studio.cleanupKeep = level;
        const auto loaded = app::AppSettings::fromJson(settings.toJson());
        REQUIRE(loaded.has_value());
        CHECK_FALSE(loaded->studio.cleanup);
        CHECK(loaded->studio.cleanupKeep == level);
    }
    nlohmann::json newer = settings.toJson();
    newer["studio"]["cleanupKeep"] = "everything"; // a later build's word: keep the most
    CHECK(app::AppSettings::fromJson(newer)->studio.cleanupKeep == Level::More);
}

TEST_CASE("the folder for finished videos is kept, and is inside the project until one is chosen", "[app][settings]") {
    app::AppSettings settings;
    CHECK(settings.studio.videosFolder.empty());
    auto older = settings.toJson();
    older["studio"].erase("videosFolder");
    REQUIRE(app::AppSettings::fromJson(older).has_value());
    settings.studio.videosFolder = "/somewhere/Films";
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    CHECK(loaded->studio.videosFolder == "/somewhere/Films");
    auto wrong = settings.toJson();
    wrong["studio"]["videosFolder"] = "Films"; // no folder of its own to start from
    CHECK(app::AppSettings::fromJson(wrong)->studio.videosFolder.empty());
}

TEST_CASE("the version that last started is kept", "[app][settings][whats-new]") {
    app::AppSettings settings;
    CHECK(settings.studio.lastVersion.empty());
    settings.studio.lastVersion = "0.3.142";
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    CHECK(loaded->studio.lastVersion == "0.3.142");
}

TEST_CASE("what updates remember is kept", "[app][settings][updates]") {
    app::AppSettings settings;
    CHECK(settings.studio.updates.automatic);
    settings.studio.updates = {.automatic = false, .lastCheck = 1'800'000'000, .noticed = "0.3.10", .reopen = "/tmp/a.json", .reopenFor = "0.3.10"};
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    CHECK_FALSE(loaded->studio.updates.automatic);
    CHECK(loaded->studio.updates.lastCheck == 1'800'000'000);
    CHECK(loaded->studio.updates.noticed == "0.3.10");
    CHECK(loaded->studio.updates.reopen == "/tmp/a.json");
    CHECK(loaded->studio.updates.reopenFor == "0.3.10");
}
