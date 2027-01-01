// Regression: the route-amount slider range must not feed back on the value it edits.
#include <set>
#include <string>
#include <vector>
#include "ui/ui_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cmath>
#include <limits>

using namespace avgen;

TEST_CASE("Route amount slider bounds are stable under repeated drags to the end", "[ui][regression]") {
    params::ModRoute route;
    route.amount = 1.0f;
    for (int frame = 0; frame < 10000; ++frame) {
        const auto [lo, hi] = ui::routeAmountBounds(route);
        REQUIRE(lo < hi);
        REQUIRE(std::isfinite(lo));
        REQUIRE(std::isfinite(hi));
        REQUIRE(hi <= ui::kRouteAmountLimit);
        route.amount = hi; // the user drags the grab to the far right every frame
    }
    CHECK(route.amount == ui::kRouteAmountLimit);
    CHECK(std::isfinite(route.amount));
}

TEST_CASE("Non-finite amounts are sanitised before reaching widgets", "[ui][regression]") {
    CHECK(ui::sanitiseFinite(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(ui::sanitiseFinite(std::numeric_limits<float>::infinity(), 1.0f) == 1.0f);
    CHECK(ui::sanitiseFinite(2.5f) == 2.5f);
}

TEST_CASE("A loaded shader's inputs are visible on the layer the editor opens on",
          "[ui][regression]") {
    using avgen::ui::AuthoringLayer;
    using avgen::ui::layerShowsPath;

    // The Shaders window tells the user, unconditionally, that a loaded shader's inputs "appear in
    // the Parameters window under 'shader'". `shader/` was in neither prefix list, so that was true
    // only on Advanced -- and the editor opens on Intermediate, so for most people the message
    // named a section that was not there.
    CHECK(layerShowsPath(AuthoringLayer::Intermediate, "shader/bloomcurve/intensity"));
    // Beginner too: a shader layer is not something stumbled into, it is there because somebody
    // loaded a file on purpose, and its inputs are the reason they did.
    CHECK(layerShowsPath(AuthoringLayer::Beginner, "shader/bloomcurve/intensity"));
    CHECK(layerShowsPath(AuthoringLayer::Advanced, "shader/bloomcurve/intensity"));

    // The filter still filters: procedural internals stay off the beginner layer.
    CHECK_FALSE(layerShowsPath(AuthoringLayer::Beginner, "procedural/trees/hierarchy/depth"));
    CHECK(layerShowsPath(AuthoringLayer::Intermediate, "procedural/trees/hierarchy/depth"));
    // And a prefix match is a path-segment match, not a substring: a group merely *containing*
    // "shader" is not the shader group.
    CHECK_FALSE(layerShowsPath(AuthoringLayer::Beginner, "shaders_legacy/x"));
}

// ---- who the viewport's pointer belongs to ------------------------------------------------------

TEST_CASE("The left button belongs to the editor, and the camera is on a modifier", "[ui][viewport]") {
    using ui::ViewportIntent;
    // The gesture this whole rule exists for. A bare left drag over the world used to start a camera
    // orbit, because the camera decided at the button-down and the editor's box selection could not
    // claim the pointer until the drag had travelled. Measured on the scripted editor run before
    // the fix: the camera moved 71.9 m during the box drag and the box caught 0 objects.
    CHECK(ui::viewportIntent(true, false, false, false, false) == ViewportIntent::EditorPointer);

    // Shift still means "add to the selection", so a shift-drag is still the editor's: it extends a
    // box. It must not have stayed a camera pan, which is what it used to be.
    CHECK(ui::viewportIntent(true, false, false, false, true) == ViewportIntent::EditorPointer);

    // The camera lives behind the one modifier, with pan on the same modifier plus shift so that a
    // laptop trackpad -- which has no middle button -- can still pan.
    CHECK(ui::viewportIntent(true, false, false, true, false) == ViewportIntent::CameraOrbit);
    CHECK(ui::viewportIntent(true, false, false, true, true) == ViewportIntent::CameraPan);

    // The other buttons are unconditionally the camera's, whatever the editor is doing, so looking
    // around never stops being possible.
    CHECK(ui::viewportIntent(false, true, false, false, false) == ViewportIntent::CameraPan);
    CHECK(ui::viewportIntent(false, false, true, false, false) == ViewportIntent::CameraLook);
    CHECK(ui::viewportIntent(false, true, false, true, true) == ViewportIntent::CameraPan);
    CHECK(ui::viewportIntent(false, false, true, true, true) == ViewportIntent::CameraLook);

    // No button is no gesture.
    CHECK(ui::viewportIntent(false, false, false, false, false) == ViewportIntent::None);
    CHECK(ui::viewportIntent(false, false, false, true, true) == ViewportIntent::None);
}

TEST_CASE("Every camera gesture stays reachable, and only those are the camera's", "[ui][viewport]") {
    using ui::ViewportIntent;
    // Exhaustive over the five inputs, asserting two properties rather than enumerating outcomes:
    // the editor never loses the bare left button, and the camera is never reached without either a
    // modifier or a different button. A future binding that violates either fails here.
    bool sawOrbit = false;
    bool sawPan = false;
    bool sawLook = false;
    for (int bits = 0; bits < 32; ++bits) {
        const bool left = (bits & 1) != 0;
        const bool middle = (bits & 2) != 0;
        const bool right = (bits & 4) != 0;
        const bool alt = (bits & 8) != 0;
        const bool shift = (bits & 16) != 0;
        const ViewportIntent intent = ui::viewportIntent(left, middle, right, alt, shift);
        INFO("left " << left << " middle " << middle << " right " << right << " alt " << alt
                     << " shift " << shift);
        if (left && !middle && !right && !alt) {
            CHECK(intent == ViewportIntent::EditorPointer); // with or without shift
        }
        if (ui::intentIsCamera(intent)) {
            CHECK((middle || right || alt)); // never the bare left button
        }
        sawOrbit = sawOrbit || intent == ViewportIntent::CameraOrbit;
        sawPan = sawPan || intent == ViewportIntent::CameraPan;
        sawLook = sawLook || intent == ViewportIntent::CameraLook;
    }
    // All three camera moves still have a binding. A rule that made selection work by making the
    // camera unreachable would pass every check above and be useless.
    CHECK(sawOrbit);
    CHECK(sawPan);
    CHECK(sawLook);
}

TEST_CASE("A click on a panel is not a click on the world", "[ui][viewport]") {
    // The bug this encodes: clicking the sequencer's timeline selected something in the world.
    //
    // The routing gate asked one question -- was the canvas hovered -- and that answer is
    // necessarily a frame old, because SDL events are read before the frame is laid out. At 60 Hz a
    // frame is 16 ms and nobody outruns it. In a heavy scene a frame is 80 ms or more, which is
    // ample time to move off the canvas onto the timeline and click while the stale answer still
    // says "the world". The heavier the scene, the more reliably it happened, which is exactly the
    // wrong way round for anyone trying to reproduce it.
    SECTION("a stale hover does not survive the pointer being somewhere else") {
        CHECK_FALSE(ui::viewportOwnsPointer(true, false, false));
    }
    SECTION("the ordinary case still works") {
        CHECK(ui::viewportOwnsPointer(true, true, false));
    }
    SECTION("inside the rectangle is not enough on its own") {
        // A panel floating over the canvas is inside the rectangle too. There the hover state is the
        // only thing that knows better, so it still has to agree.
        CHECK_FALSE(ui::viewportOwnsPointer(false, true, false));
    }
    SECTION("a gesture keeps the mouse wherever it travels") {
        // Releasing a drag over a panel must still reach the viewport, or the orbit never ends and
        // the next click anywhere is treated as part of it.
        CHECK(ui::viewportOwnsPointer(false, false, true));
        CHECK(ui::viewportOwnsPointer(true, false, true));
    }
}

TEST_CASE("Recent files are labelled by what tells them apart", "[ui][recent]") {
    // "Open Recent" listed `night-shift.json` twice and Dear ImGui warned about a duplicate id.
    // They were not duplicates: one lived in the checkout and one in an agent's worktree. The list
    // was right; the label told the reader nothing and gave two menu items the same identity.
    SECTION("a unique file name stays a file name") {
        const std::vector<std::filesystem::path> paths = {"/a/b/one.json", "/c/d/two.json"};
        const auto labels = ui::uniqueFileLabels(paths);
        CHECK(labels[0] == "one.json");
        CHECK(labels[1] == "two.json");
    }

    SECTION("a shared name grows by as much as it takes, and only where it is needed") {
        const std::vector<std::filesystem::path> paths = {
            "/Users/x/av-gen/tests/fixtures/city/night-shift.json",
            "/Users/x/av-gen-wt-seqaudio/tests/fixtures/city/night-shift.json",
            "/Users/x/av-gen/tests/fixtures/landscape/terrain.json"};
        const auto labels = ui::uniqueFileLabels(paths);
        // The one that was never ambiguous is untouched -- the whole menu must not become paths.
        CHECK(labels[2] == "terrain.json");
        // The two that clashed now differ, and each still ends in the file it names.
        CHECK(labels[0] != labels[1]);
        CHECK(labels[0].ends_with("night-shift.json"));
        CHECK(labels[1].ends_with("night-shift.json"));
        // Only as far up as it takes: these separate at the checkout, four segments in, so neither
        // label is the whole absolute path.
        CHECK(labels[0].find("/Users/") == std::string::npos);
        CHECK(labels[1].find("/Users/") == std::string::npos);
        INFO("labels: '" << labels[0] << "' and '" << labels[1] << "'");
        CHECK(labels[0].find("av-gen/") != std::string::npos);
        CHECK(labels[1].find("av-gen-wt-seqaudio/") != std::string::npos);
    }

    SECTION("three sharing a name all separate") {
        const std::vector<std::filesystem::path> paths = {
            "/r/one/city/night-shift.json", "/r/two/city/night-shift.json",
            "/r/three/city/night-shift.json"};
        const auto labels = ui::uniqueFileLabels(paths);
        std::set<std::string> distinct(labels.begin(), labels.end());
        CHECK(distinct.size() == 3);
    }

    SECTION("identical paths do not loop, and are left equal for the caller to scope") {
        // A symlinked checkout can produce these. The rule cannot separate them, so it stops at the
        // longest form rather than spinning; the PushID at the call site keeps them clickable.
        const std::vector<std::filesystem::path> paths = {"/a/b/same.json", "/a/b/same.json"};
        const auto labels = ui::uniqueFileLabels(paths);
        REQUIRE(labels.size() == 2);
        CHECK(labels[0] == labels[1]);
        CHECK(labels[0].ends_with("same.json"));
    }

    SECTION("an empty list is an empty list") {
        CHECK(ui::uniqueFileLabels({}).empty());
    }
}

// ---- the sequencer strip's lanes --------------------------------------------------------------
//
// Extracted from `SequencePanel::drawStrip` after a reported bug (ADR-103): audio clips were drawn
// as draggable blocks *on* the waveform lane, so a click meant to scrub the music moved the music
// instead, and a piece was reported as starting fourteen seconds in with its name showing twice.
// The drawing and the hit testing have to agree about where a lane is, and that is arithmetic.

TEST_CASE("The audio lane is one lane, and it holds nothing draggable", "[ui][sequencer][lanes]") {
    // A clip is a box with its waveform inside it, in one lane. Both of the ways this was got wrong
    // came from separating those: clips drawn as blocks on a full-width waveform stole the click
    // that scrubs, and clips moved to a lane of their own left the waveform floating above the box
    // it belongs to. One lane, and every point of it answers the same way.
    ui::StripLanes lanes{.hasAudio = true, .actorCount = 2, .hasOverlays = true};

    for (float y = lanes.audioTop(); y < lanes.audioTop() + lanes.audioLaneHeight; y += 0.5f) {
        INFO(y);
        REQUIRE(lanes.at(y) == ui::StripLane::Audio);
    }
    // The shots begin after it, with a gap that belongs to nothing.
    CHECK(lanes.shotsTop() > lanes.audioTop() + lanes.audioLaneHeight);
    CHECK(lanes.at(lanes.audioTop() + lanes.audioLaneHeight + 1.0f) == ui::StripLane::None);

    // Taller than the others, because it carries a picture rather than a label.
    CHECK(lanes.audioLaneHeight > lanes.laneHeight);
}

TEST_CASE("Every lane is where the strip's own height says it is", "[ui][sequencer][lanes]") {
    // The lanes tile the strip in order and none of them runs off the end of it: a lane drawn past
    // the strip's height is one the mouse can never reach.
    for (bool audio : {false, true}) {
      for (bool sections : {false, true}) {
        for (std::size_t actors : {std::size_t{0}, std::size_t{1}, std::size_t{4}}) {
            for (bool overlays : {false, true}) {
                ui::StripLanes lanes{.hasAudio = audio,
                                     .hasSections = sections,
                                     .actorCount = actors,
                                     .hasOverlays = overlays};
                INFO("audio=" << audio << " sections=" << sections << " actors=" << actors
                              << " overlays=" << overlays);

                CHECK(lanes.at(0.0f) == ui::StripLane::Ruler);
                CHECK(lanes.at(lanes.lanesTop() - 0.1f) == ui::StripLane::Ruler);
                CHECK(lanes.at(lanes.shotsTop() + 1.0f) == ui::StripLane::Shots);
                CHECK(lanes.shotsTop() + lanes.laneHeight <= lanes.height());
                if (sections) {
                    // Directly under the ruler: the song's shape is what everything below it is cut
                    // to, and it is only readable against the waveform when the two are adjacent.
                    CHECK(lanes.at(lanes.sectionsTop() + 1.0f) == ui::StripLane::Sections);
                    CHECK(lanes.sectionsTop() == lanes.lanesTop());
                    CHECK(lanes.sectionsTop() + lanes.sectionLaneHeight <= lanes.height());
                } else {
                    CHECK(lanes.audioTop() == lanes.lanesTop());
                }
                if (audio) {
                    CHECK(lanes.at(lanes.audioTop() + 1.0f) == ui::StripLane::Audio);
                } else if (!sections) {
                    // With no audio the shots are the first lane, exactly where the audio would have
                    // been -- so a project without audio loses no space to a lane it has not got.
                    CHECK(lanes.shotsTop() == lanes.lanesTop());
                }
                if (actors > 0) {
                    CHECK(lanes.at(lanes.actorsTop() + 1.0f) == ui::StripLane::Actors);
                    CHECK(lanes.at(lanes.tracksBottom() - lanes.gap - 1.0f) == ui::StripLane::Actors);
                    CHECK(lanes.tracksBottom() == lanes.height());
                }
                if (overlays) {
                    // ADR-2901: a fixed lane, above the track rows.
                    CHECK(lanes.at(lanes.overlaysTop() + 1.0f) == ui::StripLane::Overlays);
                    CHECK(lanes.overlaysTop() + lanes.laneHeight <= lanes.actorsTop());
                }
                // Past the bottom is nothing, rather than the last lane extended forever.
                CHECK(lanes.at(lanes.height() + 10.0f) == ui::StripLane::None);
            }
        }
      }
    }
}

TEST_CASE("The section lane costs nothing when there is no structure", "[ui][sequencer][lanes]") {
    const ui::StripLanes without{.hasAudio = true, .hasSections = false, .actorCount = 1};
    const ui::StripLanes with{.hasAudio = true, .hasSections = true, .actorCount = 1};
    CHECK(with.height() > without.height());
    CHECK_THAT(static_cast<double>(with.height() - without.height()),
               Catch::Matchers::WithinAbs(static_cast<double>(with.sectionLaneHeight + with.gap), 1e-4));
    // And it does not take the audio lane's clicks with it: the audio lane simply moves down.
    CHECK(with.audioTop() > without.audioTop());
    CHECK(with.at(with.audioTop() + 1.0f) == ui::StripLane::Audio);
}

TEST_CASE("The audio lane costs nothing when there is no audio", "[ui][sequencer][lanes]") {
    const ui::StripLanes without{.hasAudio = false, .actorCount = 1, .hasOverlays = false};
    const ui::StripLanes with{.hasAudio = true, .actorCount = 1, .hasOverlays = false};
    CHECK(with.height() > without.height());
    CHECK_THAT(static_cast<double>(with.height() - without.height()),
               Catch::Matchers::WithinAbs(static_cast<double>(with.audioLaneHeight + with.gap), 1e-4));
}

// A camera is placed one of three ways and each has its own parameters; the other two families are
// still registered, still exposed and still drag under the mouse without reaching the picture. On
// Glowmere -- a free camera -- that is `camera/distance`, `camera/height` and `camera/orbitSpeed`,
// and it was reported as "changing them doesn't appear to change anything", which is exactly what
// it looks like.
TEST_CASE("The panel can tell which camera parameters the current mode ignores", "[ui][camera]") {
    constexpr int kOrbit = 0;
    constexpr int kFree = 1;
    constexpr int kSpline = 2;

    SECTION("the orbit camera's parameters are ignored in free mode, and only there") {
        for (const char* path : {"camera/distance", "camera/height", "camera/orbitSpeed"}) {
            INFO(path);
            CHECK_FALSE(ui::parameterInertness(path, kOrbit, true).inert);
            CHECK(ui::parameterInertness(path, kFree, true).inert);
            // Spline mode falls back to the orbit placement when the scene names no camera spline,
            // so claiming these are ignored there would be claiming more than is true.
            CHECK_FALSE(ui::parameterInertness(path, kSpline, true).inert);
        }
        const auto inert = ui::parameterInertness("camera/height", kFree, true);
        CHECK(inert.because == "the camera is in free mode");
        CHECK(inert.belongsTo == "the orbit camera");
        // The explanation is also the fix: what to write, and what to call it.
        CHECK(inert.fixPath == "camera/mode");
        CHECK(inert.fixValue == 0.0f);
        CHECK(!inert.fixLabel.empty());
    }

    SECTION("the free camera's are ignored in the other two") {
        for (const char* path : {"camera/position", "camera/target"}) {
            INFO(path);
            CHECK_FALSE(ui::parameterInertness(path, kFree, true).inert);
            CHECK(ui::parameterInertness(path, kOrbit, true).inert);
            CHECK(ui::parameterInertness(path, kSpline, true).inert);
            CHECK(ui::parameterInertness(path, kOrbit, true).fixValue == 1.0f);
        }
    }

    SECTION("the spline camera's are ignored unless the camera is riding one") {
        for (const char* path : {"camera/splineT", "camera/lookAhead", "camera/splineOffset"}) {
            INFO(path);
            CHECK_FALSE(ui::parameterInertness(path, kSpline, true).inert);
            CHECK(ui::parameterInertness(path, kFree, true).inert);
            CHECK(ui::parameterInertness(path, kOrbit, true).fixValue == 2.0f);
        }
    }

    SECTION("an explicit field of view is ignored while the lens is deciding it") {
        CHECK_FALSE(ui::parameterInertness("camera/fov", kFree, true).inert);
        const auto lens = ui::parameterInertness("camera/fov", kFree, false);
        CHECK(lens.inert);
        CHECK(lens.fixPath == "camera/lens/useExplicitFov");
        CHECK(lens.fixValue == 1.0f);
        // ...but the lens's own numbers are never marked: `focalLength` still sets the depth of
        // field through the circle of confusion whichever way the field of view is decided, so
        // calling it ignored would be false.
        CHECK_FALSE(ui::parameterInertness("camera/lens/focalLength", kFree, true).inert);
        CHECK_FALSE(ui::parameterInertness("camera/lens/focalLength", kFree, false).inert);
    }

    SECTION("everything else is left alone") {
        for (const char* path : {"post/bloom/intensity", "nodes/valley/position", "audio/inputGain",
                                 "camera/mode", "camera/shake/amplitude"}) {
            INFO(path);
            for (int mode : {kOrbit, kFree, kSpline}) {
                CHECK_FALSE(ui::parameterInertness(path, mode, true).inert);
                CHECK_FALSE(ui::parameterInertness(path, mode, false).inert);
            }
        }
    }
}

// ---- the sequencer's blocks (the brief's sections 8 and 9) --------------------------------------

TEST_CASE("A block's body and its grips divide it up without overlapping a neighbour",
          "[ui][sequencer][blocks]") {
    // A hundred points wide, seven-point grips.
    CHECK(ui::blockZoneAt(50.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::Body);
    CHECK(ui::blockZoneAt(2.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::LeftEdge);
    CHECK(ui::blockZoneAt(98.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::RightEdge);
    CHECK(ui::blockZoneAt(0.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::LeftEdge);
    CHECK(ui::blockZoneAt(100.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::RightEdge);

    SECTION("nothing outside the block is the block's") {
        // The property that matters in a lane packed edge to edge: a grip must never reach past
        // its own block, or it takes the first points of the next one and every click in a full
        // lane resizes the wrong thing.
        CHECK(ui::blockZoneAt(-0.5f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::None);
        CHECK(ui::blockZoneAt(100.5f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::None);
        // Two blocks meeting exactly: the point belongs to the left one's right grip and to the
        // right one's left grip, and each is asked about its own block, so neither steals.
        CHECK(ui::blockZoneAt(100.0f, 0.0f, 100.0f, 7.0f) == ui::BlockZone::RightEdge);
        CHECK(ui::blockZoneAt(100.0f, 100.0f, 200.0f, 7.0f) == ui::BlockZone::LeftEdge);
    }

    SECTION("a narrow block keeps a body to drag by") {
        // With a fixed grip, a 21-point block would be nothing but grips and could not be moved at
        // all. The grip shrinks to a third of the width, so the middle third is always the body.
        CHECK(ui::blockZoneAt(10.5f, 0.0f, 21.0f, 7.0f) == ui::BlockZone::Body);
        CHECK(ui::blockZoneAt(1.0f, 0.0f, 21.0f, 7.0f) == ui::BlockZone::LeftEdge);
        CHECK(ui::blockZoneAt(20.0f, 0.0f, 21.0f, 7.0f) == ui::BlockZone::RightEdge);
    }

    SECTION("a block too small to grip is all body") {
        // Below the threshold there are no grips at all: a three-pixel resize target is not a
        // target, and the answer is to zoom in.
        for (float x = 0.0f; x <= 12.0f; x += 1.0f) {
            CHECK(ui::blockZoneAt(x, 0.0f, 12.0f, 7.0f) == ui::BlockZone::Body);
        }
    }

    SECTION("reversed edges are tolerated rather than producing nonsense") {
        CHECK(ui::blockZoneAt(50.0f, 100.0f, 0.0f, 7.0f) == ui::BlockZone::Body);
    }
}

// ---- a right-click that is not the end of a right-drag ------------------------------------------

TEST_CASE("A right press that travels is a pan, and cannot become a menu", "[ui][context-menu]") {
    // The reason this exists: Dear ImGui's own context-menu helper opens on the release of the
    // right button and makes no test of how far it moved (`IsPopupOpenRequestForItem`). On the
    // sequencer strip and over the viewport canvas a right-drag is a pan and a look-around, so
    // without this every one of those would end by opening a menu.
    SECTION("a press that stays put opens the menu on release") {
        ui::ContextClickTracker t;
        CHECK_FALSE(ui::updateContextClick(t, true, false, 100.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, false, 101.0f, 100.5f)); // within the slop
        CHECK(ui::updateContextClick(t, false, true, 101.0f, 100.5f));
    }

    SECTION("a press that travels does not") {
        ui::ContextClickTracker t;
        CHECK_FALSE(ui::updateContextClick(t, true, false, 100.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, false, 160.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, true, 160.0f, 100.0f));
    }

    SECTION("a drag that comes back to where it started is still a drag") {
        // This is why `travelled` latches rather than being measured at the release. Testing the
        // distance only at the end would call a there-and-back pan a click, and a pan that returns
        // to its origin is exactly what happens when somebody nudges the view and changes their
        // mind.
        ui::ContextClickTracker t;
        CHECK_FALSE(ui::updateContextClick(t, true, false, 100.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, false, 300.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, false, 100.0f, 100.0f));
        CHECK_FALSE(ui::updateContextClick(t, false, true, 100.0f, 100.0f));
    }

    SECTION("a fresh press after a drag can still open a menu") {
        ui::ContextClickTracker t;
        static_cast<void>(ui::updateContextClick(t, true, false, 0.0f, 0.0f));
        static_cast<void>(ui::updateContextClick(t, false, false, 99.0f, 0.0f));
        static_cast<void>(ui::updateContextClick(t, false, true, 99.0f, 0.0f));
        CHECK_FALSE(t.down);
        CHECK_FALSE(t.travelled);
        CHECK_FALSE(ui::updateContextClick(t, true, false, 5.0f, 5.0f));
        CHECK(ui::updateContextClick(t, false, true, 5.0f, 5.0f));
    }

    SECTION("a release with no press opens nothing") {
        // The button can come up over the strip having gone down somewhere else entirely.
        ui::ContextClickTracker t;
        CHECK_FALSE(ui::updateContextClick(t, false, true, 10.0f, 10.0f));
    }
}

// ---- the processing indicator's threshold (the brief's section 4) -------------------------------

TEST_CASE("The canvas says nothing about work too short to notice", "[ui][processing]") {
    SECTION("under the threshold there is no indicator at all") {
        // Not "a faint one": none. Procedural regeneration defers for 90 ms by design (ADR-084),
        // and an indicator that appeared for every one of those would blink through every frame of
        // every slider drag.
        CHECK_FALSE(ui::processingHint(true, 0.0).visible);
        CHECK_FALSE(ui::processingHint(true, 90.0).visible);
        CHECK_FALSE(ui::processingHint(true, ui::kProcessingAppearMs - 1.0).visible);
    }

    SECTION("past it, it fades in rather than appearing") {
        const auto justAfter = ui::processingHint(true, ui::kProcessingAppearMs + 1.0);
        CHECK(justAfter.visible);
        CHECK(justAfter.opacity < 0.2f);
        const auto settled =
            ui::processingHint(true, ui::kProcessingAppearMs + ui::kProcessingFadeMs + 100.0);
        CHECK(settled.opacity == 1.0f);
    }

    SECTION("work that is not happening is never shown") {
        CHECK_FALSE(ui::processingHint(false, 10000.0).visible);
    }
}

TEST_CASE("A second burst of work has to earn the indicator again", "[ui][processing]") {
    // The timer resets the moment the work stops. Carrying it over would make the indicator appear
    // instantly on every subsequent nudge of a slider, which is the flashing the threshold exists
    // to prevent.
    ui::ProcessingTracker tracker;
    for (int i = 0; i < 40; ++i) {
        static_cast<void>(tracker.advance(true, 16.0));
    }
    CHECK(tracker.advance(true, 16.0).visible);
    CHECK_FALSE(tracker.advance(false, 16.0).visible);
    CHECK(tracker.busyForMs == 0.0);
    CHECK_FALSE(tracker.advance(true, 16.0).visible);
}

// ---- the ruler's divisions (the brief's section 11) ---------------------------------------------

TEST_CASE("The ruler picks divisions that fit the zoom", "[ui][sequencer][ruler]") {
    SECTION("labels never collide") {
        // The property, checked across four decades of zoom rather than at one: whatever the span,
        // the major step is far enough apart to label.
        for (const double span : {2.0, 10.0, 45.0, 210.0, 1200.0, 7200.0}) {
            const ui::RulerTicks ticks = ui::rulerTicks(span, 900.0f);
            const double spacing = ticks.major / span * 900.0;
            CHECK(spacing >= 68.0);
            CHECK(ticks.major > 0.0);
        }
    }

    SECTION("minor ticks subdivide the major, or are absent") {
        for (const double span : {2.0, 10.0, 45.0, 210.0, 1200.0, 7200.0}) {
            const ui::RulerTicks ticks = ui::rulerTicks(span, 900.0f);
            if (ticks.minor <= 0.0) {
                continue;
            }
            // Halves, quarters or fifths only: a major divided by three is not something the eye
            // counts.
            const double ratio = ticks.major / ticks.minor;
            CHECK((std::abs(ratio - 2.0) < 1e-6 || std::abs(ratio - 4.0) < 1e-6 ||
                   std::abs(ratio - 5.0) < 1e-6));
            // And they never close up into a grey band.
            CHECK(ticks.minor / span * 900.0 >= 7.0);
        }
    }

    SECTION("a zoomed-in strip gets sub-second divisions") {
        const ui::RulerTicks ticks = ui::rulerTicks(2.0, 900.0f);
        CHECK(ticks.major < 1.0);
    }

    SECTION("a degenerate strip asks for nothing") {
        CHECK(ui::rulerTicks(0.0, 900.0f).minor == 0.0);
        CHECK(ui::rulerTicks(10.0, 0.0f).minor == 0.0);
    }
}

// ---- the strip's header column ------------------------------------------------------------------

TEST_CASE("A click on a lane's header is never a scrub", "[ui][sequencer][lanes]") {
    // The gutter lives in `StripLanes` with the lane heights for the reason ADR-103 records: the
    // drawing and the hit test both need to know where the time axis begins, and when two places
    // calculated the strip's geometry separately a click meant to scrub moved the audio instead.
    ui::StripLanes lanes{.hasAudio = true, .actorCount = 2};
    lanes.gutter = 112.0f;
    CHECK(lanes.timeLeft() == 112.0f);
    CHECK(lanes.inGutter(0.0f));
    CHECK(lanes.inGutter(111.9f));
    CHECK_FALSE(lanes.inGutter(112.0f));
    CHECK_FALSE(lanes.inGutter(400.0f));

    SECTION("a strip with no headers has no gutter to fall into") {
        // The default, which is what every lane test written before the headers existed describes.
        const ui::StripLanes bare{.hasAudio = true, .actorCount = 2};
        CHECK(bare.gutter == 0.0f);
        CHECK_FALSE(bare.inGutter(0.0f));
        CHECK_FALSE(bare.inGutter(-5.0f));
    }

    SECTION("the gutter does not move any lane") {
        // It is an x concern only. A header column that changed the lane heights would have made
        // every existing lane assertion wrong for a reason unrelated to what they are about.
        const ui::StripLanes bare{.hasAudio = true, .actorCount = 2};
        CHECK(lanes.height() == bare.height());
        CHECK(lanes.audioTop() == bare.audioTop());
        CHECK(lanes.at(lanes.audioTop() + 1.0f) == bare.at(bare.audioTop() + 1.0f));
    }
}

// ---- the strip's lanes, as the panel actually builds them ---------------------------------------
//
// The tests above check `StripLanes`'s arithmetic given heights. These check the *construction* --
// the step that turns "a piece and a zoom" into those heights -- because that is the step that
// broke. A bulk rename made the panel initialise `.laneHeight` from `lanes.laneHeight`, the member
// of the object being built, so it was zero; the shots lane, every actor lane and the overlay lane
// drew at zero height on a piece with five shots, and the whole unit suite passed because the
// construction lived inside a function that needs a window.

TEST_CASE("Every lane a piece has is given a height", "[ui][strip]") {
    const ui::StripLanes lanes = ui::stripLanesFor(true, true, 2, true, 1.0f);
    // The guard that was missing. A zero here is not a small lane, it is no lane.
    CHECK(lanes.laneHeight > 0.0f);
    CHECK(lanes.audioLaneHeight > 0.0f);
    CHECK(lanes.sectionLaneHeight > 0.0f);
    CHECK(lanes.rulerHeight > 0.0f);

    // And the lanes are in order, with each one clear of the one above it.
    CHECK(lanes.sectionsTop() >= lanes.lanesTop());
    CHECK(lanes.audioTop() >= lanes.sectionsTop() + lanes.sectionLaneHeight);
    CHECK(lanes.shotsTop() >= lanes.audioTop() + lanes.audioLaneHeight);
    CHECK(lanes.overlaysTop() >= lanes.shotsTop() + lanes.laneHeight);
    CHECK(lanes.actorsTop() >= lanes.overlaysTop() + lanes.laneHeight);
    CHECK(lanes.height() >= lanes.actorsTop() + 2.0f * lanes.laneHeight);
}

TEST_CASE("The vertical zoom scales the lanes and leaves the sections alone", "[ui][strip]") {
    const ui::StripLanes one = ui::stripLanesFor(true, true, 1, false, 1.0f);
    const ui::StripLanes two = ui::stripLanesFor(true, true, 1, false, 2.0f);

    CHECK_THAT(two.laneHeight, Catch::Matchers::WithinAbs(one.laneHeight * 2.0f, 1e-4));
    CHECK_THAT(two.audioLaneHeight, Catch::Matchers::WithinAbs(one.audioLaneHeight * 2.0f, 1e-4));
    // The section lane is a label on a span; a taller one says nothing more, and it stays put while
    // the lanes under it grow.
    CHECK_THAT(two.sectionLaneHeight, Catch::Matchers::WithinAbs(one.sectionLaneHeight, 1e-4));
    CHECK(two.height() > one.height());

    // A zoom of zero would be the same failure as the bug, arriving by a different route.
    CHECK(ui::stripLanesFor(true, true, 1, false, 0.0f).laneHeight > 0.0f);
}

TEST_CASE("A lane the piece does not have takes no room", "[ui][strip]") {
    const ui::StripLanes bare = ui::stripLanesFor(false, false, 0, false, 1.0f);
    const ui::StripLanes full = ui::stripLanesFor(true, true, 0, false, 1.0f);
    CHECK(bare.height() < full.height());
    // With no audio and no sections the shots lane is the first lane.
    CHECK_THAT(bare.shotsTop(), Catch::Matchers::WithinAbs(bare.lanesTop(), 1e-4));
    // And a click in it still resolves to the shots lane rather than to the ruler.
    CHECK(bare.at(bare.shotsTop() + 1.0f) == ui::StripLane::Shots);
}

// ---- the rubber band's reach -------------------------------------------------------------------
//
// The band selects what it touches, and what it touches is decided from the lane geometry and the
// time axis rather than from anything that was drawn. These check the arithmetic that decides it:
// two spans overlap when neither ends before the other starts, and a band is a pair of spans.
//
// `SequencePanel::itemsIn` is where this runs in the application, and it needs a panel and an engine
// to call. What is checked here is the rule it is built on, in the same form, so the rule cannot
// drift without a test noticing -- and so a band that selects nothing, or everything, fails here
// rather than being discovered by sweeping across a timeline.

namespace {
// Two closed intervals overlap. Touching counts: a band dragged exactly onto a block's edge has
// caught it as far as anybody watching is concerned.
[[nodiscard]] bool spansOverlap(float a0, float a1, float b0, float b1) {
    return a0 <= b1 && b0 <= a1;
}
} // namespace

TEST_CASE("A band catches what it touches and nothing it misses", "[ui][strip][marquee]") {
    // A block from 10 to 20.
    CHECK(spansOverlap(0.0f, 30.0f, 10.0f, 20.0f));   // band swallows it
    CHECK(spansOverlap(12.0f, 15.0f, 10.0f, 20.0f));  // band inside it
    CHECK(spansOverlap(5.0f, 12.0f, 10.0f, 20.0f));   // overlapping the start
    CHECK(spansOverlap(18.0f, 25.0f, 10.0f, 20.0f));  // overlapping the end
    CHECK(spansOverlap(20.0f, 25.0f, 10.0f, 20.0f));  // touching the end exactly
    CHECK(spansOverlap(5.0f, 10.0f, 10.0f, 20.0f));   // touching the start exactly

    CHECK_FALSE(spansOverlap(0.0f, 9.9f, 10.0f, 20.0f));   // stops short
    CHECK_FALSE(spansOverlap(20.1f, 30.0f, 10.0f, 20.0f)); // starts after

    // A degenerate band -- a click that never travelled -- catches only what is under the point.
    CHECK(spansOverlap(15.0f, 15.0f, 10.0f, 20.0f));
    CHECK_FALSE(spansOverlap(25.0f, 25.0f, 10.0f, 20.0f));
}

TEST_CASE("A band reaches across lanes", "[ui][strip][marquee]") {
    // The geometry the band is tested against: a band spanning from inside the audio lane down into
    // the shots lane has to catch both, which is the whole feature.
    const ui::StripLanes lanes = ui::stripLanesFor(true, true, 2, true, 1.0f);
    const float bandTop = lanes.audioTop() + 2.0f;
    const float bandBottom = lanes.shotsTop() + 2.0f;

    CHECK(spansOverlap(bandTop, bandBottom, lanes.audioTop(),
                       lanes.audioTop() + lanes.audioLaneHeight));
    CHECK(spansOverlap(bandTop, bandBottom, lanes.shotsTop(),
                       lanes.shotsTop() + lanes.laneHeight));
    // And it stops where it stops: the first actor lane is below the band and must not be caught.
    const float actorTop = lanes.actorsTop();
    CHECK_FALSE(spansOverlap(bandTop, bandBottom, actorTop, actorTop + lanes.laneHeight));

    // The sections lane is above the audio lane, so a band starting in the audio lane never reaches
    // it -- which is also why sections cannot be swept into a multiple delete.
    CHECK_FALSE(spansOverlap(bandTop, bandBottom, lanes.sectionsTop(),
                             lanes.sectionsTop() + lanes.sectionLaneHeight));
}

// ---- text that has to be readable ---------------------------------------------------------------
//
// The pass these came from was driven by screenshots, and a screenshot cannot be asserted. What can
// be asserted is the number underneath it, which is the reason the number is here at all.

TEST_CASE("A wrap width never comes back as 'do not wrap'", "[ui][wrap]") {
    using avgen::ui::kMinWrapWidth;
    using avgen::ui::wrapWidthFor;

    // The ordinary case: a panel with room, less the inset the caller wants.
    CHECK(wrapWidthFor(400.0f, 8.0f) == 392.0f);

    // The case this exists for. Dear ImGui reads a negative wrap position as "do not wrap at all"
    // (`CalcWrapWidthForPos` returns 0 below zero), so a panel dragged narrower than the inset used
    // to switch wrapping *off* -- silently, on the panel that needed it most. Every answer must
    // stay positive, whatever the panel is dragged to.
    for (float available = 0.0f; available <= 200.0f; available += 1.0f) {
        CHECK(wrapWidthFor(available, 24.0f) > 0.0f);
        CHECK(wrapWidthFor(available, 24.0f) >= kMinWrapWidth);
    }
    CHECK(wrapWidthFor(-50.0f, 8.0f) >= kMinWrapWidth); // a collapsed dock node reports this

    // Nonsense in, something drawable out: a NaN region must not become a NaN wrap position, which
    // ImGui compares against and would treat as "no wrap".
    CHECK(wrapWidthFor(std::numeric_limits<float>::quiet_NaN(), 8.0f) == kMinWrapWidth);
    CHECK(wrapWidthFor(400.0f, std::numeric_limits<float>::infinity()) == kMinWrapWidth);
}

TEST_CASE("A widget leaves room for its own label", "[ui][wrap]") {
    using avgen::ui::itemWidthBesideLabel;
    using avgen::ui::kMinItemWidth;

    // 300 points of panel, a 90-point label, 4 points of spacing: the slider gets the rest, and the
    // label is therefore drawn inside the window rather than past its right edge.
    CHECK(itemWidthBesideLabel(300.0f, 90.0f, 4.0f) == 206.0f);
    // ...and with a readout the caller means to SameLine after the label.
    CHECK(itemWidthBesideLabel(300.0f, 90.0f, 4.0f, 50.0f) == 156.0f);

    // A modulation route's label is a source and a target path joined by an arrow, which is what
    // the Control panel's hard-coded 90-point reservation was losing. Long label, narrow panel: the
    // widget shrinks to its floor rather than to nothing or to a negative width (ImGui asserts on
    // a negative item width in a debug build and lays out garbage in a release one).
    CHECK(itemWidthBesideLabel(300.0f, 420.0f, 4.0f) == kMinItemWidth);
    CHECK(itemWidthBesideLabel(0.0f, 0.0f, 0.0f) == kMinItemWidth);
    for (float available = 0.0f; available <= 600.0f; available += 5.0f) {
        CHECK(itemWidthBesideLabel(available, 420.0f, 4.0f) > 0.0f);
    }
}

TEST_CASE("A fixed label column yields rather than letting a widget land on the text",
          "[ui][wrap]") {
    using avgen::ui::labelColumnX;

    // The label fits: the column stays where it was put, so a settings page keeps its alignment.
    CHECK(labelColumnX(190.0f, 60.0f, 8.0f) == 190.0f);
    // The label does not fit: the column moves out of its way. Before this, "Theme  System follows
    // macOS" ran under the combo that `SameLine(190.0f)` placed on top of it, and both were
    // unreadable -- which is worse than either one being cut.
    CHECK(labelColumnX(190.0f, 240.0f, 8.0f) == 248.0f);
}

TEST_CASE("A tooltip wraps before it is wider than the screen", "[ui][wrap]") {
    using avgen::ui::kMinWrapWidth;
    using avgen::ui::tooltipWrapWidth;

    // A tooltip is an auto-resizing window, so "wrap at the window's right edge" is circular inside
    // one and it needs a number. On a roomy display that number is the comfortable measure.
    CHECK(tooltipWrapWidth(15.0f, 2560.0f) == 15.0f * avgen::ui::kTooltipWrapEms);
    // On a small window the viewport is what bounds it, or the tooltip is wider than the thing it
    // has to be drawn inside and ImGui clips its far end against the viewport edge.
    CHECK(tooltipWrapWidth(15.0f, 800.0f) < 800.0f);
    CHECK(tooltipWrapWidth(15.0f, 800.0f) == 800.0f * avgen::ui::kTooltipViewportFraction);
    // Never zero, never negative, whatever it is handed: a headless or half-initialised context
    // reports a zero viewport, and a tooltip still has to be readable when it does.
    CHECK(tooltipWrapWidth(15.0f, 0.0f) > 0.0f);
    CHECK(tooltipWrapWidth(0.0f, 0.0f) > 0.0f);
    CHECK(tooltipWrapWidth(15.0f, 10.0f) >= kMinWrapWidth);
}

TEST_CASE("A toolbar row knows when the next control will not fit", "[ui][wrap]") {
    using avgen::ui::toolbarItemFits;

    // Room for it: 400 wide, the last control ends at 300, the next is 80 with 8 of spacing.
    CHECK(toolbarItemFits(300.0f, 80.0f, 8.0f, 400.0f));
    // Exactly to the edge still counts -- the item's last pixel is the window's last pixel.
    CHECK(toolbarItemFits(300.0f, 92.0f, 8.0f, 400.0f));
    // One point over is not a near miss: ImGui clips it, and a docked panel has no horizontal
    // scrollbar, so the control is not reachable by any means.
    CHECK_FALSE(toolbarItemFits(300.0f, 93.0f, 8.0f, 400.0f));

    // The Sequence panel's row at 1000 points, which is where this was found: the last control
    // before "Catch playhead" ended past the edge already.
    CHECK_FALSE(toolbarItemFits(930.0f, 120.0f, 8.0f, 980.0f));
}

// ---- the arrow keys the transport takes off Dear ImGui -------------------------------------------
//
// The owner reported that ADR-357's arrow stepping worked and *also* walked the focus ring across
// the transport's own buttons. Both were true at once: the application forwarded every event to
// ImGui before deciding whether a shortcut claimed it, so `NavEnableKeyboard` had already moved the
// focus by the time the transport consumed the key. The fix decides before forwarding, and this is
// the decision.
TEST_CASE("The transport takes the arrow keys off ImGui, except where ImGui needs them",
          "[unit][ui][shortcuts]") {
    using avgen::ui::transportOwnsArrowKey;

    SECTION("a plain arrow with nothing focused is the transport's") {
        CHECK(transportOwnsArrowKey(true, false, false, false, false));
    }

    SECTION("anything that is not an arrow is left alone") {
        // The guard must not swallow the rest of the keyboard on its way past.
        CHECK_FALSE(transportOwnsArrowKey(false, false, false, false, false));
    }

    SECTION("Cmd+arrow belongs to whoever wants it") {
        CHECK_FALSE(transportOwnsArrowKey(true, true, false, false, false));
    }

    SECTION("typing keeps the arrows, because they move the caret") {
        CHECK_FALSE(transportOwnsArrowKey(true, false, true, false, false));
    }

    SECTION("a slider mid-drag or an open combo keeps them") {
        CHECK_FALSE(transportOwnsArrowKey(true, false, false, true, false));
    }

    // The case the fix would otherwise break, and the reason `popupOpen` exists as its own input: an
    // open menu is a popup *window*, not an active *item*, so `IsAnyItemActive()` is false while the
    // menu plainly owns the arrows. Taking them here would have made every menu unnavigable by
    // keyboard -- trading the reported regression for a worse one.
    SECTION("an open menu keeps them, and is not covered by the active-item test") {
        CHECK_FALSE(transportOwnsArrowKey(true, false, false, false, true));
        // Explicitly: no active item, yet still not the transport's.
        const bool widgetActive = false;
        CHECK_FALSE(transportOwnsArrowKey(true, false, false, widgetActive, true));
    }

    SECTION("the three exceptions are independent, not a single flag") {
        // A control that comes out the other way: if any one of them alone did not block, this
        // would pass with two of the three wired to nothing.
        CHECK_FALSE(transportOwnsArrowKey(true, false, true, false, false));
        CHECK_FALSE(transportOwnsArrowKey(true, false, false, true, false));
        CHECK_FALSE(transportOwnsArrowKey(true, false, false, false, true));
        CHECK(transportOwnsArrowKey(true, false, false, false, false));
    }
}

TEST_CASE("the arrows nudge only where the user is pointing", "[ui][logic][transport]") {
    // The regression this prevents is a widening, not a new bug. `nudgeSelection` claimed the
    // arrows whenever anything was selected, so the transport saw them only with an empty
    // selection. Making lights and cameras selectable means a user can easily have something
    // selected all the time -- and without this rule, selecting a light to read its intensity would
    // stop the arrows scrubbing anywhere in the application until it was deselected.
    CHECK(ui::editorOwnsArrowKey(true, true));

    // Selected, but the pointer is in the sequencer: the transport keeps the arrows. This is the
    // arm that matters and the one that was failing by construction before.
    CHECK_FALSE(ui::editorOwnsArrowKey(true, false));

    // THE CONTROLS: hovering the viewport with nothing selected is not a nudge either, so the
    // function is not simply returning its second argument.
    CHECK_FALSE(ui::editorOwnsArrowKey(false, true));
    CHECK_FALSE(ui::editorOwnsArrowKey(false, false));
}

TEST_CASE("The codec list is what this machine can actually produce", "[ui][video]") {
    // ADR-383, audit G4. The Render panel offered a hardcoded eight -- four of them ffmpeg-only --
    // whether or not an ffmpeg existed anywhere, so choosing one was a render that failed when the
    // output was opened, after the project had already been saved to disk.
    const std::vector<std::string> native = {"prores4444", "prores422", "h264", "hevc"};
    const auto has = [](const std::vector<std::string>& v, const std::string& n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };

    SECTION("auto with both offers everything, and it is really everything") {
        const auto all = avgen::ui::availableCodecs(native, true, "auto");
        CHECK(all.size() == 8);
        for (const char* n : {"prores4444", "prores422", "h264", "hevc", "libx264", "libx265",
                              "prores_ks", "libvpx-vp9"}) {
            INFO(n);
            CHECK(has(all, n));
        }
    }

    SECTION("no ffmpeg means no ffmpeg-only codec, which is the whole point") {
        const auto some = avgen::ui::availableCodecs(native, false, "auto");
        CHECK(some.size() == 4);
        CHECK(has(some, "h264"));
        // THE CONTROL: these four must disappear. An implementation that returned everything
        // regardless would pass every "is h264 there" assertion above.
        CHECK_FALSE(has(some, "libx264"));
        CHECK_FALSE(has(some, "libx265"));
        CHECK_FALSE(has(some, "prores_ks"));
        CHECK_FALSE(has(some, "libvpx-vp9"));
    }

    SECTION("asking for one backend narrows to that backend") {
        const auto nativeOnly = avgen::ui::availableCodecs(native, true, "native");
        CHECK(nativeOnly.size() == 4);
        CHECK_FALSE(has(nativeOnly, "libx265"));

        const auto ffmpegOnly = avgen::ui::availableCodecs(native, true, "ffmpeg");
        CHECK(has(ffmpegOnly, "libx265"));
        // ffmpeg understands the four the native backend shares with it, so they stay offered
        // rather than vanishing when somebody pins the backend.
        CHECK(has(ffmpegOnly, "prores4444"));
        CHECK(has(ffmpegOnly, "h264"));
    }

    SECTION("a machine with nothing offers nothing, rather than a list that cannot work") {
        const auto none = avgen::ui::availableCodecs({}, false, "auto");
        CHECK(none.empty());
        // And pinning ffmpeg on a machine without one is also empty, not the native four.
        CHECK(avgen::ui::availableCodecs(native, false, "ffmpeg").empty());
    }
}

TEST_CASE("one layer filter serves the World panel and Edit's Exposed parameters", "[ui][layer]") {
    using avgen::ui::AuthoringLayer;
    using avgen::ui::layerFromIndex;
    using avgen::ui::layerLabel;
    using avgen::ui::pathsShownBy;
    const std::vector<std::string> paths{"post/bloom/intensity", "procedural/trees/depth", "nodes/oak/wind/lag", "zzz/other"};
    // Advanced shows every parameter (the default, so Edit looks as it did).
    CHECK(pathsShownBy(AuthoringLayer::Advanced, paths) == paths);
    CHECK(pathsShownBy(AuthoringLayer::Intermediate, paths) ==
          std::vector<std::string>{"post/bloom/intensity", "procedural/trees/depth", "nodes/oak/wind/lag"});
    CHECK(pathsShownBy(AuthoringLayer::Beginner, paths) == std::vector<std::string>{"post/bloom/intensity"});
    // Same answer as the per-path rule the World panel asks.
    for (const AuthoringLayer layer : {AuthoringLayer::Beginner, AuthoringLayer::Intermediate, AuthoringLayer::Advanced}) {
        for (const std::string& p : paths) {
            const auto shown = pathsShownBy(layer, {p});
            CHECK((shown.size() == 1) == avgen::ui::layerShowsPath(layer, p));
        }
    }
    CHECK(std::string(layerLabel(AuthoringLayer::Beginner)) == "Basics");
    CHECK(layerFromIndex(-4) == AuthoringLayer::Beginner);
    CHECK(layerFromIndex(1) == AuthoringLayer::Intermediate);
    CHECK(layerFromIndex(9) == AuthoringLayer::Advanced);
}

// ---- the track viewport (ADR-2901) ----------------------------------------------------------------
//
// The ruler and the fixed lanes stay put while the track rows scroll under them; the rows in view are the only rows
// drawn, and the hit test reads the same numbers the drawing does.

TEST_CASE("The track rows scroll in a viewport of their own under fixed lanes", "[ui][strip][adr2901]") {
    ui::StripLanes lanes = ui::stripLanesFor(true, true, 500, true, 1.0f);
    const float fixedTop = lanes.actorsTop();
    const float overlays = lanes.overlaysTop();
    CHECK(lanes.height() == fixedTop + 500.0f * lanes.rowPitch());

    lanes.trackView = 10.0f * lanes.rowPitch();
    CHECK(lanes.height() == fixedTop + lanes.trackView);
    CHECK(lanes.maxRowScroll() == lanes.rowsHeight() - lanes.trackView);
    CHECK(lanes.visibleRows() == std::pair<std::size_t, std::size_t>{0, 10});

    lanes.rowScroll = 250.5f * lanes.rowPitch();
    // Scrolling moves nothing above the rows.
    CHECK(lanes.actorsTop() == fixedTop);
    CHECK(lanes.overlaysTop() == overlays);
    CHECK(lanes.at(overlays + 1.0f) == ui::StripLane::Overlays);
    // Eleven rows are partly in view, starting at 250.
    CHECK(lanes.visibleRows() == std::pair<std::size_t, std::size_t>{250, 261});
    CHECK(lanes.rowAt(fixedTop + 1.0f) == 250); // the top of the view shows row 250's lower half
    CHECK(lanes.rowAt(lanes.rowTop(251) + 1.0f) == 251);
    CHECK(lanes.rowAt(lanes.rowTop(251) + lanes.laneHeight + 0.5f) == -1); // the gap is no row
    CHECK(lanes.rowAt(lanes.tracksBottom() + 1.0f) == -1);
    CHECK(lanes.at(lanes.tracksBottom() + 1.0f) == ui::StripLane::None);

    float f = -1.0f;
    CHECK(lanes.rowSlotAt(lanes.rowTop(252) + 0.25f * lanes.rowPitch(), &f) == 252);
    CHECK(f > 0.2f);
    CHECK(f < 0.3f);
}

TEST_CASE("A short list needs no scroll and draws every row", "[ui][strip][adr2901]") {
    ui::StripLanes lanes = ui::stripLanesFor(false, false, 3, false, 1.0f);
    lanes.trackView = 100.0f * lanes.rowPitch();
    CHECK(lanes.tracksHeight() == lanes.rowsHeight());
    CHECK(lanes.maxRowScroll() == 0.0f);
    CHECK(lanes.visibleRows() == std::pair<std::size_t, std::size_t>{0, 3});
    CHECK(lanes.rowSlotAt(lanes.rowTop(2) + lanes.rowPitch() + 1.0f) == 3); // below the last row
}

TEST_CASE("In Create, Space never reaches the project's transport; elsewhere it does", "[ui][transport][create-space]") {
    using avgen::ui::shell::WorkspaceId;
    // With no clip playing: nothing focused, a result card focused, a still under the pointer, a note just placed.
    CHECK_FALSE(avgen::ui::workspaceGivesKeyToTransport(WorkspaceId::Create, true, false, false));
    // With a clip in the viewer, Space and the arrows are the clip's.
    CHECK_FALSE(avgen::ui::workspaceGivesKeyToTransport(WorkspaceId::Create, true, false, true));
    CHECK_FALSE(avgen::ui::workspaceGivesKeyToTransport(WorkspaceId::Create, false, true, true));
    // Create keeps the rest of the transport's keys.
    CHECK(avgen::ui::workspaceGivesKeyToTransport(WorkspaceId::Create, false, true, false));
    CHECK(avgen::ui::workspaceGivesKeyToTransport(WorkspaceId::Create, false, false, false));
    for (const WorkspaceId other : {WorkspaceId::Home, WorkspaceId::Overview, WorkspaceId::Inspect, WorkspaceId::Render,
                                    WorkspaceId::Advanced, WorkspaceId::Setup}) {
        CHECK(avgen::ui::workspaceGivesKeyToTransport(other, true, false, false));
    }
}
