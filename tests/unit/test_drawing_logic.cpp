// The review viewer's pencil, without a window (ADR-3271): the stroke's tidying, the marked copy's painting, the note a
// drawing is, the briefing that names its pictures, and its place in the app's one undo history.

#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/workspace_journal.hpp"
#include "assets/image.hpp"
#include "ui/ai_panel_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/workspace/drawing_export.hpp"
#include "ui/workspace/drawing_logic.hpp"
#include "ui/workspace/notes_model.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

std::vector<std::uint8_t> flat(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < px.size(); i += 4) {
        px[i] = r;
        px[i + 1] = g;
        px[i + 2] = b;
        px[i + 3] = 255;
    }
    return px;
}

const std::uint8_t* at(const std::vector<std::uint8_t>& px, std::uint32_t w, int x, int y) {
    return &px[(static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4];
}

NoteDraft drawingDraft(const std::string& shape = "line") {
    NoteDraft d;
    d.kind = "drawing";
    d.shape = shape;
    d.points = {0.1f, 0.2f, 0.5f, 0.4f, 0.9f, 0.8f};
    d.source = "result";
    d.outputJob = "job-1";
    d.outputFile = "/pictures/a.png";
    return d;
}

} // namespace

TEST_CASE("A freehand stroke is thinned to a few points, keeping both ends", "[drawing]") {
    std::vector<DrawPt> raw;
    for (int i = 0; i <= 200; ++i) {
        const float t = static_cast<float>(i) / 200.0f;
        raw.push_back(DrawPt{0.1f + 0.8f * t, 0.5f + 0.0004f * std::sin(t * 60.0f)}); // a straight line with pointer jitter
    }
    const std::vector<DrawPt> kept = tidyStroke(raw);
    CHECK(kept.size() < 10);
    CHECK(kept.front().x == raw.front().x);
    CHECK(kept.back().x == raw.back().x);
    // A curve keeps what bends it.
    std::vector<DrawPt> arc;
    for (int i = 0; i <= 100; ++i) {
        const float a = 3.14159f * static_cast<float>(i) / 100.0f;
        arc.push_back(DrawPt{0.5f + 0.3f * std::cos(a), 0.5f - 0.3f * std::sin(a)});
    }
    CHECK(tidyStroke(arc).size() > 5);
    // Smoothing keeps the ends and adds points between.
    const std::vector<DrawPt> smooth = smoothPath(tidyStroke(arc));
    CHECK(smooth.front().x == arc.front().x);
    CHECK(smooth.back().x == arc.back().x);
    CHECK(smooth.size() > tidyStroke(arc).size());
}

TEST_CASE("A click is not a stroke, an arrow is a shaft and two barbs", "[drawing]") {
    StrokeData dot;
    dot.points = {0.5f, 0.5f, 0.5005f, 0.5f};
    CHECK_FALSE(strokeWorthKeeping(dot, 0.01f));
    StrokeData line;
    line.points = {0.2f, 0.2f, 0.6f, 0.4f};
    CHECK(strokeWorthKeeping(line, 0.01f));

    StrokeData arrow;
    arrow.shape = "arrow";
    arrow.points = {0.1f, 0.5f, 0.9f, 0.5f};
    const auto lines = strokePolylines(arrow, DrawPt{100.0f, 100.0f}, DrawPt{400.0f, 200.0f}, 16.0f);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].front().x == 140.0f); // anchored to the picture: origin + u * size
    CHECK(lines[0].back().x == 460.0f);
    REQUIRE(lines[1].size() == 3);
    CHECK(lines[1][1].x == 460.0f); // the barbs meet at the release point
    CHECK(lines[1][0].x < 460.0f);  // and sweep back from it
    CHECK(lines[1][0].y != lines[1][2].y);
}

TEST_CASE("The marked copy reads on light, dark, red and orange pictures", "[drawing]") {
    const std::uint32_t w = 400;
    const std::uint32_t h = 300;
    StrokeData line;
    line.points = {0.1f, 0.5f, 0.9f, 0.5f};
    const float pen = rasterWidth(w, h);
    const float outline = std::max(1.0f, pen * (kPenScreenOutline / kPenScreenWidth));
    struct Ground {
        const char* name;
        std::uint8_t r, g, b;
    };
    for (const Ground g : {Ground{"white", 255, 255, 255}, Ground{"black", 0, 0, 0}, Ground{"red", 255, 36, 36},
                           Ground{"orange", 255, 140, 30}}) {
        INFO(g.name);
        std::vector<std::uint8_t> px = flat(w, h, g.r, g.g, g.b);
        paintStrokes(px, w, h, {line});
        const std::uint8_t* centre = at(px, w, 200, 150);
        CHECK(centre[0] == kPenRed);
        CHECK(centre[1] == kPenGreen);
        CHECK(centre[2] == kPenBlue);
        // Just outside the colour, in the outline's band: dark, whatever the picture is, so it carries the line on a red one.
        const int band = 150 - static_cast<int>(std::ceil(pen * 0.5f + outline * 0.5f));
        const std::uint8_t* edge = at(px, w, 200, band);
        CHECK(edge[0] < 80);
        CHECK(edge[1] < 80);
        // Far from the stroke the picture is untouched.
        CHECK(at(px, w, 200, 20)[0] == g.r);
    }
}

TEST_CASE("A drawing is a note that keeps its points, shape, picture and time through the journal", "[drawing][notes]") {
    NotesModel model;
    NoteDraft d = drawingDraft("arrow");
    d.time = 4.5;
    d.outputFrame = 3;
    const auto record = model.add(d, "s-1", "s-1/i1", "2026-12-23T10:00:00Z");
    REQUIRE(record.has_value());
    const std::string id = (*record)["id"].get<std::string>();
    REQUIRE(model.setMarked(id, "references/drawing-s-1-n1-marked.png").has_value());

    const auto back = app::parseNote(app::noteRecord(*model.find(id)));
    REQUIRE(back.has_value());
    CHECK(back->kind == "drawing");
    CHECK(back->shape == "arrow");
    CHECK(back->points == std::vector<float>{0.1f, 0.2f, 0.5f, 0.4f, 0.9f, 0.8f});
    CHECK(back->outputJob == "job-1");
    CHECK(back->outputFrame == std::optional<std::int64_t>(3));
    CHECK(back->time == std::optional<double>(4.5));
    CHECK(back->marked == "references/drawing-s-1-n1-marked.png");

    // A drawing with no points is not a drawing.
    NoteDraft empty = drawingDraft();
    empty.points.clear();
    CHECK_FALSE(model.add(empty, "s-1", "s-1/i1", "t").has_value());
}

TEST_CASE("A drawing is open until sent, is not a numbered pin, and is briefed with its pictures", "[drawing][notes]") {
    NotesModel model;
    NoteDraft pin;
    pin.kind = "pin";
    pin.source = "result";
    pin.text = "too dark";
    const std::string pinId = (*model.add(pin, "s-1", "", "t"))["id"].get<std::string>();
    const std::string drawingId = (*model.add(drawingDraft(), "s-1", "", "t"))["id"].get<std::string>();
    const std::string pin2 = (*model.add(pin, "s-1", "", "t"))["id"].get<std::string>();

    CHECK(model.openCount() == 3);
    CHECK(model.openDrawings().size() == 1);
    CHECK(model.numberOf(pinId) == 1);
    CHECK(model.numberOf(drawingId) == 0);
    CHECK(model.numberOf(pin2) == 2); // the drawing took no number

    BriefingFacts facts;
    facts.drawingFiles[drawingId] = DrawingFiles{"references/m.png", "/pictures/a.png"};
    const std::string briefing = revisionBriefing(model.open(), facts);
    CHECK(briefing.find("[drawing]") != std::string::npos);
    CHECK(briefing.find("references/m.png") != std::string::npos);
    CHECK(briefing.find("/pictures/a.png") != std::string::npos);
    CHECK(briefing.find("person") != std::string::npos);

    // Sent, it leaves the open list.
    (void)model.markSent({drawingId}, "s-1/i2");
    CHECK(model.openDrawings().empty());
    CHECK(model.find(drawingId)->status == "sent");
}

TEST_CASE("The marked picture of a still is written beside the references, the original is the file itself", "[drawing]") {
    const auto dir = std::filesystem::temp_directory_path() / ("avgen-drawing-export-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    REQUIRE(assets::writePng(dir / "still.png", 64, 48, flat(64, 48, 255, 255, 255)).has_value());
    StrokeData line;
    line.points = {0.1f, 0.5f, 0.9f, 0.5f};
    const auto made = writeMarkedPicture(dir / "still.png", std::nullopt, {line}, dir / "references", drawingStem("s-1/n2"));
    REQUIRE(made.has_value());
    CHECK(made->original == dir / "still.png");
    CHECK(made->marked.filename() == "drawing-s-1-n2-marked.png");
    const auto marked = assets::loadImage(made->marked, true);
    REQUIRE(marked.has_value());
    CHECK(marked->width == 64);
    const std::uint8_t* centre = &marked->data[(24 * 64 + 32) * 4];
    CHECK(centre[0] == kPenRed);
    CHECK(centre[2] == kPenBlue); // red on the white picture
    const auto clean = assets::loadImage(dir / "still.png", true);
    REQUIRE(clean.has_value());
    CHECK(clean->data[(24 * 64 + 32) * 4 + 1] == 255); // the original is untouched
    std::filesystem::remove_all(dir);
}

TEST_CASE("A drawing's undo steps share the one history, in order, and touch nothing else", "[drawing][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    engine.markProjectSaved();
    app::EditSystem edits;
    edits.attach(&engine);
    const std::string path = "scene/volumeDensity";
    REQUIRE(engine.params().find(path) != nullptr);
    const float origin = engine.params().find(path)->baseComponent(0);
    const auto sceneEdit = [&](const char* label, float from, float to) {
        ui::EditCommand c(label);
        engine.params().find(path)->setBaseComponent(0, to);
        c.params.push_back(ui::ParamChange{path, {from}, {to}});
        edits.history().push(std::move(c));
    };
    int strokes = 0; // what the drawing "is": how many strokes are on the picture
    const auto draw = [&](const char* label) {
        ++strokes;
        ui::EditCommand c(label);
        c.external = std::make_unique<ui::ExternalChange>();
        c.external->owners = {label};
        c.external->apply = [&strokes](bool forward) { strokes += forward ? 1 : -1; };
        edits.history().push(std::move(c));
    };

    sceneEdit("Move Alien", origin, origin + 0.25f);
    engine.markProjectSaved();
    draw("Draw");
    CHECK_FALSE(engine.revisions().dirty()); // a drawing is not an edit of the project
    sceneEdit("Rotate Alien", origin + 0.25f, origin + 0.5f);
    CHECK(engine.revisions().dirty());

    // One order: the scene edit first, then the drawing, then the older scene edit.
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Rotate Alien");
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(strokes == 1); // undoing a scene edit left the stroke alone
    CHECK(engine.params().find(path)->baseComponent(0) == origin + 0.25f);
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Draw");
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(strokes == 0);
    CHECK(engine.params().find(path)->baseComponent(0) == origin + 0.25f); // undoing the stroke left the scene alone
    CHECK_FALSE(engine.revisions().dirty());
    CHECK(edits.menuLabel(app::EditAction::Redo) == "Redo Draw");
    REQUIRE(edits.execute(app::EditAction::Redo, engine));
    CHECK(strokes == 1);
    REQUIRE(edits.execute(app::EditAction::Redo, engine));
    CHECK(engine.params().find(path)->baseComponent(0) == origin + 0.5f);
    CHECK(strokes == 1);
}

TEST_CASE("Undoing a drawing is allowed while an agent holds the writer; a scene edit is not", "[drawing][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    edits.attach(&engine);
    int strokes = 1;
    {
        ui::EditCommand c("Draw");
        c.external = std::make_unique<ui::ExternalChange>();
        c.external->owners = {"n1"};
        c.external->apply = [&strokes](bool forward) { strokes += forward ? 1 : -1; };
        edits.history().push(std::move(c));
    }
    edits.setWriteGate([] { return std::string("Claude is working"); });
    CHECK_FALSE(edits.writesProjectNow(app::EditAction::Undo));
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(strokes == 0);

    ui::EditCommand scene("Move Alien");
    scene.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    edits.history().push(std::move(scene));
    CHECK(edits.writesProjectNow(app::EditAction::Undo));
    CHECK_FALSE(edits.execute(app::EditAction::Undo, engine));
}

TEST_CASE("A sent or removed drawing leaves no dead undo step", "[drawing][edits]") {
    ui::EditHistory history;
    const auto push = [&](const char* label, const char* owner) {
        ui::EditCommand c(label);
        c.external = std::make_unique<ui::ExternalChange>();
        c.external->owners = {owner};
        c.external->apply = [](bool) {};
        history.push(std::move(c));
    };
    push("Draw", "a");
    ui::EditCommand scene("Move Alien");
    scene.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    history.push(std::move(scene));
    push("Draw", "b");
    CHECK(history.undoSize() == 3);

    const std::size_t dropped = history.dropExternal([](const ui::ExternalChange& e) { return e.owners.front() == "a"; });
    CHECK(dropped == 1);
    CHECK(history.undoSize() == 2);
    CHECK(history.labels() == std::vector<std::string>{"Move Alien", "Draw"}); // the scene edit stays
    CHECK(history.dropExternal([](const ui::ExternalChange&) { return false; }) == 0);
}

TEST_CASE("The pencil's colours in the theme are the ones the marked picture is painted with", "[drawing][kit]") {
    for (const auto& t : {avgen::ui::kit::darkTokens(), avgen::ui::kit::lightTokens()}) {
        CHECK(int(t.pen.r) == avgen::ui::workspace::kPenRed);
        CHECK(int(t.pen.g) == avgen::ui::workspace::kPenGreen);
        CHECK(int(t.pen.b) == avgen::ui::workspace::kPenBlue);
        CHECK(int(t.penOutline.r) == avgen::ui::workspace::kOutlineLevel);
    }
}

TEST_CASE("A drawing made after an iteration supersedes Undo Iteration the way a scene edit does, and undoing it restores it",
          "[drawing][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    const std::string path = "scene/volumeDensity";
    REQUIRE(engine.params().find(path) != nullptr);
    const float origin = engine.params().find(path)->baseComponent(0);
    ui::EditCommand iteration("the iteration");
    engine.params().find(path)->setBaseComponent(0, origin + 0.25f);
    iteration.params.push_back(ui::ParamChange{path, {origin}, {origin + 0.25f}});
    edits.history().push(std::move(iteration));
    const std::uint64_t taskState = edits.history().stateId();
    CHECK(ui::taskUndoState(taskState, edits.history().stateId(), edits.history().canUndo()) == ui::TaskUndo::Available);

    ui::EditCommand stroke("Draw");
    stroke.external = std::make_unique<ui::ExternalChange>();
    stroke.external->owners = {"r1"};
    stroke.external->apply = [](bool) {};
    edits.history().push(std::move(stroke));
    // Cmd+Z would now take back the stroke, not the iteration, so the iteration is offered no longer.
    CHECK(ui::taskUndoState(taskState, edits.history().stateId(), edits.history().canUndo()) == ui::TaskUndo::Superseded);
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(ui::taskUndoState(taskState, edits.history().stateId(), edits.history().canUndo()) == ui::TaskUndo::Available);
    CHECK(engine.params().find(path)->baseComponent(0) == origin + 0.25f);
}
