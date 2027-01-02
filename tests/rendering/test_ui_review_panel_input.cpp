// The review panel's gestures, driven by REAL ImGui mouse and keyboard input (io.AddMousePosEvent /
// AddMouseButtonEvent / AddInputCharacters / AddKeyEvent, one event per frame), through the real `ResultViewer` and
// `NotesController`, not through the script hooks.
//
// Why this exists: the inline-notes pass (ADR-2650) was tested and captured through `scriptPaneGesture` and
// `scriptOpenField`, which call the field directly. With a real mouse, a click on the picture did nothing: the viewer's
// stage is an InvisibleButton, which becomes the ACTIVE item on the press frame, and the notes asked
// `ImGui::IsWindowHovered()`, which answers false while an item is active. So the press was never seen (ADR-2670).
//
// Covered: a click pins, a drag boxes, the field takes typing and Enter adds; a click on a pin selects it and a
// double-click edits it; Time note (the list's button) opens its field and Enter adds; the viewport's Cmd gesture.
//
// In this binary because it needs the interface fonts (avgen_platform). A headless ImGui context, no window, no GPU:
// the image cache writes to a sink that only hands back a texture id.

#include "rendering/imgui_errors.hpp"
#include "ai/agent_task.hpp"
#include "ai/control_plane.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "app/workspace_journal.hpp"
#include "integration/fake_claude_rig.hpp"
#include "assets/image.hpp"
#include "support/clip_fixture.hpp"
#include "ui_picture.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/create_workspace.hpp"
#include "ui/workspace/drawing_export.hpp"
#include "ui/workspace/notes_panel.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"
#include "ui/workspace/result_card.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <filesystem>
#include <functional>
#include <memory>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

struct NullSink final : kit::TextureSink {
    std::uint64_t create(std::uint32_t, std::uint32_t) override { return 7; }
    void write(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t*) override {}
};

std::filesystem::path scratch(const char* label) {
    const auto p = std::filesystem::temp_directory_path() /
                   ("avgen-review-input-" + std::string(label) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

session::SessionInfoView openProject(const std::filesystem::path& folder) {
    session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

// One headless ImGui context and a frame loop. Each `frame` draws `body` in a full-screen host window.
class Harness {
public:
    Harness() {
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 800.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fontsOk = kit::loadFonts();
    }
    ~Harness() { ImGui::DestroyContext(ctx_); }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    bool fontsOk = false;
    bool bare = false; // no host window: the body docks its own (the whole Create workspace)
    std::function<void()> body;
    testui::Picture* picture = nullptr; // open: the frames are drawn into it, not dropped

    void frame() {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        if (picture != nullptr) {
            picture->newFrame();
        }
        ImGui::NewFrame();
        if (!bare) {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(io.DisplaySize);
            ImGui::Begin("host", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        }
        if (body) {
            body();
        }
        if (!bare) {
            ImGui::End();
        }
        ImGui::Render();
        if (picture != nullptr && picture->isOpen()) {
            picture->draw();
            return;
        }
        // No renderer: every texture the atlas asks for is "made".
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void press() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
    }
    void release() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    void click(ImVec2 p) {
        move(p);
        press();
        release();
    }
    // Notes are made with Cmd held (a plain left press or drag on the picture pans it). The event is what the SDL backend
    // sends for Cmd: ImGui swaps it with Ctrl itself on macOS.
    static ImGuiKey cmdMod() { return ImGui::GetIO().ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl; }
    void cmdDown() { keyDown(cmdMod()); }
    void cmdUp() { keyUp(cmdMod()); }
    void spaceDown() {
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Space, true);
        frame();
    }
    void spaceUp() {
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Space, false);
        frame();
    }
    void keyDown(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
    }
    void keyUp(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, false);
        frame();
    }
    void noteClick(ImVec2 p) {
        move(p);
        cmdDown();
        press();
        release();
        cmdUp();
    }
    // Where the item `label` of window `window` is: the pointer is moved over [lo, hi] until ImGui says that item is
    // hovered (and left there). {-1, -1} when it is not found.
    ImVec2 find(const char* window, const char* label, ImVec2 lo, ImVec2 hi) {
        ImGuiWindow* w = ImGui::FindWindowByName(window);
        if (w == nullptr) {
            return ImVec2(-1.0f, -1.0f);
        }
        const ImGuiID id = w->GetID(label);
        for (float y = lo.y + 2.0f; y < hi.y; y += 4.0f) {
            for (float x = lo.x + 2.0f; x < hi.x; x += 8.0f) {
                move(ImVec2(x, y));
                if (ImGui::GetCurrentContext()->HoveredId == id) {
                    return ImVec2(x, y);
                }
            }
        }
        return ImVec2(-1.0f, -1.0f);
    }
    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frame();
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frame();
    }

private:
    ImGuiContext* ctx_ = nullptr;
};

ImVec2 at(const ViewRect& r, float u, float v) { return ImVec2(r.x + r.w * u, r.y + r.h * v); }

} // namespace

TEST_CASE("Review panel: a real click pins, a real drag boxes, typing and Enter add the note",
          "[ui][notes][review-panel][real-input]") {
    Harness h;
    REQUIRE(h.fontsOk);

    // A still to look at, decoded into the cache.
    const auto dir = scratch("pane");
    {
        std::vector<std::uint8_t> rgba(320 * 180 * 4, 128);
        REQUIRE(assets::writePng(dir / "still.png", 320, 180, rgba).has_value());
    }
    kit::ImageCache cache(std::make_unique<NullSink>());
    ResultCard card;
    card.job = "job-1";
    card.title = "rock";
    card.image = (dir / "still.png").string();
    card.present = true;
    card.kind = ResultKind::Still;
    ResultGroup group;
    group.title = "Iteration 1";
    group.cards.push_back(card);
    const std::vector<ResultGroup> groups{group};
    (void)cache.get(card.image);
    REQUIRE(cache.waitIdle(std::chrono::milliseconds(5000)));
    cache.pump();
    REQUIRE(cache.get(card.image).ready());

    studio::StudioStore store;
    CreateModel model("s-review-input");
    model.store = &store;
    store.applyInfo(openProject(dir));
    model.update(std::chrono::system_clock::now());

    NotesController notes;
    notes.model = &model;
    ResultViewer viewer;
    viewer.images = &cache;
    viewer.overlay = [&notes](ImDrawList& dl, const ViewerPane& pane) { notes.drawViewerPane(dl, pane); };
    h.body = [&] {
        cache.pump();
        notes.update();
        // As Create draws them (ADR-2671): the viewer's controls on one row, the picture; the notes list sits in the chat column.
        viewer.drawControls(groups);
        viewer.draw(groups, ImVec2(0.0f, 520.0f));
        notes.drawViewerField(viewer);
        notes.drawList(notes.listHeight(200.0f));
    };
    h.frames(3);
    REQUIRE(viewer.panes().size() == 1);
    REQUIRE(viewer.panes().front().ready);
    const ViewRect picture = viewer.panes().front().image;
    REQUIRE(picture.w > 100.0f);

    const auto liveCount = [&] { return model.notes().live().size(); };

    SECTION("press, release: a pin, its field, typed words, Enter") {
        h.noteClick(at(picture, 0.30f, 0.60f));
        REQUIRE(notes.composing()); // the field opened at the click (main: nothing happened)
        h.frames(2);                // the field takes focus
        h.type("sky too dark");
        h.key(ImGuiKey_Enter);
        CHECK_FALSE(notes.composing());
        REQUIRE(liveCount() == 1);
        const Note* n = model.notes().live().front();
        CHECK(n->kind == "pin");
        CHECK(n->text == "sky too dark");
        CHECK(n->outputJob == "job-1");
        CHECK(std::abs(n->x - 0.30) < 0.02);
        CHECK(std::abs(n->y - 0.60) < 0.02);

        // A click on the pin selects it and opens no new field. (Where the picture is now: the notes list may have moved
        // it.)
        const ScreenPoint disc = pinDisc(viewer.panes().front().image, *n, 11.0f);
        notes.select({});
        h.click(ImVec2(disc.x, disc.y));
        CHECK(notes.selected() == n->id);
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 1);

        // A double-click on it edits its words in the field.
        h.press();
        h.release();
        CHECK(notes.composing());
        h.frames(2);
        h.key(ImGuiKey_Escape);
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 1);
    }

    SECTION("press, drag, release: a box") {
        h.move(at(picture, 0.20f, 0.20f));
        h.cmdDown();
        h.press();
        for (int i = 1; i <= 6; ++i) {
            const float k = static_cast<float>(i) / 6.0f;
            h.move(at(picture, 0.20f + 0.40f * k, 0.20f + 0.40f * k));
        }
        h.release();
        h.cmdUp();
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("move the tree left");
        h.key(ImGuiKey_Enter);
        REQUIRE(liveCount() == 1);
        const Note* n = model.notes().live().front();
        CHECK(n->kind == "region");
        CHECK(n->text == "move the tree left");
        CHECK(std::abs(n->x - 0.20) < 0.02);
        CHECK(std::abs(n->x2 - 0.60) < 0.02);
    }

    SECTION("Space + click makes no note; Shift + Cmd + drag pans and makes none") {
        h.move(at(picture, 0.30f, 0.60f));
        h.spaceDown();
        h.press();
        h.release();
        h.spaceUp();
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 0);
        h.keyDown(ImGuiMod_Shift);
        h.cmdDown();
        h.press();
        h.move(at(picture, 0.40f, 0.60f));
        h.release();
        h.cmdUp();
        h.keyUp(ImGuiMod_Shift);
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 0);
    }

    SECTION("a right-drag never marks") {
        h.move(at(picture, 0.5f, 0.5f));
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        h.frame();
        h.move(at(picture, 0.6f, 0.5f));
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        h.frame();
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 0);
    }

    SECTION("Time note opens its field in the list; typing and Enter add a time note") {
        // The button is in a clip's transport row (and the Results menu has the item); both call `beginTimeNote`. A still has no
        // transport row, so this drives the action itself and checks the field in the list and the note it makes.
        h.noteClick(at(picture, 0.5f, 0.5f));
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("first");
        h.key(ImGuiKey_Enter);
        REQUIRE(liveCount() == 1);
        h.frames(1);
        notes.beginTimeNote();
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("the drop hits late");
        h.key(ImGuiKey_Enter);
        REQUIRE(liveCount() == 2);
        const Note* n = model.notes().live().back();
        CHECK(n->kind == "time");
        CHECK(n->text == "the drop hits late");
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("Viewport notes: Cmd + click pins and Cmd + drag boxes; a plain or a Space click or drag does not",
          "[ui][notes][review-panel][real-input]") {
    Harness h;
    REQUIRE(h.fontsOk);
    CreateModel model("s-viewport-input");
    NotesController notes;
    notes.model = &model;
    CanvasRect image;
    h.body = [&] {
        // As the editor shell does: the canvas is a window, its picture an image, `hovered` asked of the window.
        const ImVec2 o = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(800.0f, 450.0f));
        image = CanvasRect{o.x, o.y, 800.0f, 450.0f, ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)};
        (void)notes.drawViewport(image);
    };
    h.frames(2);
    const ViewRect r{image.x, image.y, image.width, image.height};

    SECTION("a plain click or drag (no Cmd) makes no note") {
        h.click(at(r, 0.5f, 0.5f));
        h.move(at(r, 0.1f, 0.1f));
        h.press();
        h.move(at(r, 0.3f, 0.3f));
        h.move(at(r, 0.4f, 0.4f));
        h.release();
        CHECK_FALSE(notes.composing());
        CHECK(model.notes().live().empty());
    }
    SECTION("Space + click makes no note") {
        h.move(at(r, 0.5f, 0.5f));
        h.spaceDown();
        h.press();
        h.release();
        h.spaceUp();
        CHECK_FALSE(notes.composing());
        CHECK(model.notes().live().empty());
    }
    SECTION("Cmd + click pins") {
        h.noteClick(at(r, 0.5f, 0.5f));
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("brighter");
        h.key(ImGuiKey_Enter);
        REQUIRE(model.notes().live().size() == 1);
        CHECK(model.notes().live().front()->kind == "pin");
    }
    SECTION("Cmd + drag boxes") {
        h.move(at(r, 0.1f, 0.1f));
        h.cmdDown();
        h.press();
        h.move(at(r, 0.3f, 0.3f));
        h.move(at(r, 0.4f, 0.4f));
        h.release();
        h.cmdUp();
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("box");
        h.key(ImGuiKey_Enter);
        REQUIRE(model.notes().live().size() == 1);
        CHECK(model.notes().live().front()->kind == "region");
    }
    SECTION("the menu's Add note here pins at the point") {
        notes.pinViewportAt(image, at(r, 0.25f, 0.75f).x, at(r, 0.25f, 0.75f).y);
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("from the menu");
        h.key(ImGuiKey_Enter);
        REQUIRE(model.notes().live().size() == 1);
        CHECK(model.notes().live().front()->kind == "pin");
    }
}

TEST_CASE("Viewport notes: Cmd held while a text field has the keyboard makes no note",
          "[ui][notes][review-panel][real-input]") {
    Harness h;
    REQUIRE(h.fontsOk);
    CreateModel model("s-viewport-typing");
    NotesController notes;
    notes.model = &model;
    CanvasRect image;
    char text[64] = "";
    bool focus = true;
    h.body = [&] {
        if (focus) {
            ImGui::SetKeyboardFocusHere();
            focus = false;
        }
        ImGui::InputText("##typing", text, sizeof(text));
        const ImVec2 o = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(800.0f, 450.0f));
        image = CanvasRect{o.x, o.y, 800.0f, 450.0f, ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)};
        (void)notes.drawViewport(image);
    };
    h.frames(3);
    REQUIRE(ImGui::GetIO().WantTextInput);
    const ViewRect r{image.x, image.y, image.width, image.height};
    h.move(at(r, 0.5f, 0.5f));
    h.cmdDown();
    h.press();
    h.release();
    h.cmdUp();
    CHECK_FALSE(notes.composing());
    CHECK(model.notes().live().empty());
}

namespace {

// Whether this frame's draw data holds a vertex in the colour of a person's mark within `tol` points of `p`: the box's outline corner.
bool personVertexNear(ImVec2 p, float tol = 3.0f) {
    const OverPicture dark; // a mark on the picture has the dark look's color in both themes
    const ImDrawData* data = ImGui::GetDrawData();
    if (data == nullptr) {
        return false;
    }
    for (int i = 0; i < data->CmdListsCount; ++i) {
        for (const ImDrawVert& v : data->CmdLists[i]->VtxBuffer) {
            if (v.col == palette().warning && std::abs(v.pos.x - p.x) <= tol && std::abs(v.pos.y - p.y) <= tol) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

TEST_CASE("Review panel: a dragged box stays on the picture while its note is being written",
          "[ui][notes][review-panel][real-input]") {
    Harness h;
    REQUIRE(h.fontsOk);
    const auto dir = scratch("draft-box");
    {
        std::vector<std::uint8_t> rgba(320 * 180 * 4, 128);
        REQUIRE(assets::writePng(dir / "still.png", 320, 180, rgba).has_value());
    }
    kit::ImageCache cache(std::make_unique<NullSink>());
    ResultCard card;
    card.job = "job-1";
    card.title = "rock";
    card.image = (dir / "still.png").string();
    card.present = true;
    card.kind = ResultKind::Still;
    ResultGroup group;
    group.title = "Iteration 1";
    group.cards.push_back(card);
    const std::vector<ResultGroup> groups{group};
    (void)cache.get(card.image);
    REQUIRE(cache.waitIdle(std::chrono::milliseconds(5000)));
    cache.pump();
    studio::StudioStore store;
    CreateModel model("s-draft-box");
    model.store = &store;
    store.applyInfo(openProject(dir));
    model.update(std::chrono::system_clock::now());
    NotesController notes;
    notes.model = &model;
    ResultViewer viewer;
    viewer.images = &cache;
    viewer.overlay = [&notes](ImDrawList& dl, const ViewerPane& pane) { notes.drawViewerPane(dl, pane); };
    h.body = [&] {
        cache.pump();
        notes.update();
        viewer.drawControls(groups);
        viewer.draw(groups, ImVec2(0.0f, 520.0f));
        notes.drawViewerField(viewer);
        notes.drawList(notes.listHeight(200.0f));
    };
    h.frames(3);
    REQUIRE(viewer.panes().size() == 1);
    const ViewRect picture = viewer.panes().front().image;
    const ImVec2 corner0 = at(picture, 0.20f, 0.20f);
    const ImVec2 corner1 = at(picture, 0.60f, 0.60f);

    h.move(corner0);
    h.cmdDown();
    h.press();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        h.move(at(picture, 0.20f + 0.40f * k, 0.20f + 0.40f * k));
    }
    h.release();
    h.cmdUp();
    REQUIRE(notes.composing());
    // The box is on the picture on every frame the field is open, not only while the pointer is down.
    for (int i = 0; i < 5; ++i) {
        h.frame();
        CHECK(personVertexNear(corner0));
        CHECK(personVertexNear(corner1));
    }
    h.type("move the tree left");
    h.key(ImGuiKey_Enter);
    REQUIRE(model.notes().live().size() == 1);
    h.frames(2);
    CHECK(personVertexNear(corner0)); // the saved note's own box takes over

    // A second box, cancelled with Escape: gone.
    h.move(at(picture, 0.70f, 0.70f));
    h.cmdDown();
    h.press();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        h.move(at(picture, 0.70f + 0.20f * k, 0.70f + 0.20f * k));
    }
    h.release();
    h.cmdUp();
    REQUIRE(notes.composing());
    h.frame();
    CHECK(personVertexNear(at(picture, 0.70f, 0.70f)));
    h.frames(2);
    h.key(ImGuiKey_Escape);
    CHECK_FALSE(notes.composing());
    h.frames(2);
    CHECK_FALSE(personVertexNear(at(picture, 0.70f, 0.70f)));
    std::filesystem::remove_all(dir);
}

// ---- clips in the viewer (ADR-2730) ----------------------------------------------------------------------------------

namespace {

// A clip texture that remembers the colour at the centre of the last frame written to it: what the viewer shows.
struct ClipSink final : kit::TextureSink {
    std::uint64_t create(std::uint32_t, std::uint32_t) override { return 9; }
    void write(std::uint32_t, std::uint32_t, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgba) override {
        const std::size_t at = ((static_cast<std::size_t>(h) / 2) * w + w / 2) * 4;
        centre.assign(rgba + at, rgba + at + 4);
        ++writes;
    }
    std::vector<std::uint8_t> centre;
    int writes = 0;
};

struct ClipRig {
    Harness h;
    std::filesystem::path dir = scratch("clip");
    kit::ImageCache cache{std::make_unique<NullSink>()};
    std::vector<ResultGroup> groups;
    std::vector<ImVec2> cardMin, cardMax;
    studio::StudioStore store;
    CreateModel model{"s-clip"};
    NotesController notes;
    ResultViewer viewer;
    ClipSink* sink = nullptr;
    static constexpr std::size_t kFrames = 12;
    // The pencil's host (ADR-3271): the app's one history, as Create wires it, and a text field to type in.
    std::unique_ptr<app::Engine> engine;
    std::unique_ptr<app::EditSystem> edits;
    bool typingField = false;
    bool focusTyping = false;
    char typing[64] = "";

    void wireEdits() {
        engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        edits = std::make_unique<app::EditSystem>();
        edits->attach(engine.get());
        notes.host.recordEdit = [this](const std::string& label, std::vector<std::string> owners,
                                       std::function<void(bool)> apply) {
            ui::EditCommand command(label);
            command.external = std::make_unique<ui::ExternalChange>();
            command.external->apply = std::move(apply);
            command.external->owners = std::move(owners);
            edits->history().push(std::move(command));
        };
        viewer.hasDrawings = [this](const std::string& job) { return notes.hasDrawings(job); };
        viewer.eraseDrawings = [this](const std::string& job) { notes.eraseDrawings(job); };
    }

    ClipRig() {
        REQUIRE(h.fontsOk);
        REQUIRE(testing::writeClip(dir / "tree.mp4", 96, 54, kFrames, 30.0));
        {
            std::vector<std::uint8_t> rgba(160 * 90 * 4, 128);
            REQUIRE(assets::writePng(dir / "still.png", 160, 90, rgba).has_value());
        }
        ResultCard still;
        still.job = "job-still";
        still.title = "still";
        still.image = (dir / "still.png").string();
        still.iteration = "it1";
        still.n = 1;
        ResultCard clip;
        clip.job = "job-clip";
        clip.title = "tree_orbit";
        clip.kind = ResultKind::Clip;
        clip.video = (dir / "tree.mp4").string();
        clip.iteration = "it1";
        clip.n = 1;
        ResultGroup g;
        g.title = "Iteration 1";
        g.iteration = "it1";
        g.n = 1;
        g.cards = {still, clip};
        groups = {g};
        model.store = &store;
        store.applyInfo(openProject(dir));
        model.update(std::chrono::system_clock::now());
        notes.model = &model;
        notes.host.seekClip = [this](const Note& n) { viewer.seekClip(cardForNote(n, groups), static_cast<std::uint64_t>(n.outputFrame.value_or(0))); };
        viewer.images = &cache;
        viewer.overlay = [this](ImDrawList& dl, const ViewerPane& pane) { notes.drawViewerPane(dl, pane); };
        viewer.holds = [this](const std::string& job) { return notes.holds(job); };
        viewer.clipSink = [this]() -> std::unique_ptr<kit::TextureSink> {
            auto s = std::make_unique<ClipSink>();
            sink = s.get();
            return s;
        };
        viewer.noteFrames = [this](const ResultCard& c) {
            std::vector<std::uint64_t> out;
            for (const Note* n : model.notes().live()) {
                if (n->outputFrame && onResult(*n, c.job)) {
                    out.push_back(static_cast<std::uint64_t>(*n->outputFrame));
                }
            }
            return out;
        };
        h.body = [this] {
            cache.pump();
            notes.update();
            if (typingField) {
                if (focusTyping) {
                    ImGui::SetKeyboardFocusHere();
                    focusTyping = false;
                }
                ImGui::InputText("##typing", typing, sizeof(typing));
            }
            viewer.drawControls(groups);
            viewer.draw(groups, ImVec2(0.0f, 480.0f));
            notes.drawViewerField(viewer);
            notes.drawList(notes.listHeight(160.0f));
            // The rail, as Create draws it: the same card, clicked the same way.
            cardMin.clear();
            cardMax.clear();
            ResultCardEnv env{&cache, &viewer.state(), &notes};
            for (std::size_t i = 0; i < groups[0].cards.size(); ++i) {
                ImGui::PushID(groups[0].cards[i].job.c_str());
                if (i > 0) {
                    ImGui::SameLine();
                }
                drawResultCard(groups[0].cards[i], 150.0f, env);
                cardMin.push_back(ImGui::GetItemRectMin());
                cardMax.push_back(ImGui::GetItemRectMax());
                ImGui::PopID();
            }
        };
        (void)cache.get(groups[0].cards[0].image);
        REQUIRE(cache.waitIdle(std::chrono::milliseconds(5000)));
        (void)cache.get(groups[0].cards[1].video, "");
        REQUIRE(cache.waitIdle(std::chrono::milliseconds(8000)));
        h.frames(3);
    }
    ~ClipRig() { std::filesystem::remove_all(dir); }

    ImVec2 centreOf(std::size_t card) const {
        return ImVec2((cardMin[card].x + cardMax[card].x) * 0.5f, (cardMin[card].y + cardMax[card].y) * 0.5f);
    }
    // Frames until the clip's picture is its playhead's frame (the decode runs on its own thread).
    bool settle() {
        for (int i = 0; i < 4000; ++i) {
            h.frame();
            if (viewer.clip() != nullptr && viewer.clip()->settled() && !viewer.clip()->playing()) {
                h.frame();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }
    kit::ClipPlayer& player() { return *viewer.clip(); }
    // The picture on the clip's texture is frame `i`.
    bool shows(std::uint64_t i) const {
        return sink != nullptr && sink->centre.size() == 4 && testing::isClipColour(sink->centre.data(), i);
    }
    ImVec2 onStage(float u, float v) const { return at(viewer.panes().front().pane, u, v); }
    ImVec2 inRect(const ViewRect& r, float u) const { return ImVec2(r.x + r.w * u, r.y + r.h * 0.5f); }
};

} // namespace

TEST_CASE("A clip's row is whole in the narrowest Results panel, its Time note too", "[ui][review-panel][clip]") {
    const float width = GENERATE(700.0f, 464.0f, 400.0f);
    INFO("panel width " << width);
    ClipRig rig;
    rig.viewer.timeNote = [] {};
    ImGui::GetIO().DisplaySize.x = width;
    ui::e2e::ItemRegistry::get().enable(true);
    rig.h.click(rig.centreOf(1));
    REQUIRE(rig.settle());
    rig.h.frames(3);
    const auto item = [](const char* label) {
        return ui::e2e::ItemRegistry::get().find({.window = "", .label = label, .exact = true, .fullLabel = true, .reachableOnly = false});
    };
    const ui::e2e::Item* note = item("Time note");
    const ui::e2e::Item* scrub = item("##clip-scrub");
    REQUIRE(scrub != nullptr);
    CHECK((note != nullptr) == (width > 420.0f)); // narrower than the button's mark has room for, the panel's menu has it
    if (note != nullptr) {
        CHECK(note->rect.x1 <= note->clip.x1 + 0.5f);
        CHECK(note->rect.x0 >= scrub->rect.x1);
    }
    CHECK(scrub->rect.x1 <= scrub->clip.x1 + 0.5f);
    CHECK(scrub->rect.x1 - scrub->rect.x0 >= 40.0f);
    ui::e2e::ItemRegistry::get().enable(false);
}

TEST_CASE("Clip viewer: a real click on the card opens the clip; play, pause, step, drag and keys show the right frame",
          "[ui][review-panel][clip-player][real-input]") {
    ClipRig r;
    // The default pair is the still; clicking the clip's card shows the clip as A.
    REQUIRE(r.viewer.state().a == "job-still");
    CHECK(r.viewer.clip() == nullptr);
    r.h.click(r.centreOf(1));
    REQUIRE(r.viewer.state().a == "job-clip");
    REQUIRE(r.settle());
    REQUIRE(r.viewer.clip() != nullptr);
    CHECK(r.player().frames() == ClipRig::kFrames);
    CHECK(r.player().frame() == 0);
    CHECK(r.shows(0));
    REQUIRE(r.viewer.panes().size() == 1);
    CHECK(r.viewer.panes().front().ready);
    CHECK(r.viewer.panes().front().clip);

    // Step forward and back with the bar's buttons.
    r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 1);
    CHECK(r.shows(1));
    r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    REQUIRE(r.settle());
    CHECK(r.shows(2));
    r.h.click(r.inRect(r.viewer.transportRects().back, 0.5f));
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 1);
    CHECK(r.shows(1));

    // Play with the button, then pause with it: the picture is the frame the playhead stopped on.
    r.h.click(r.inRect(r.viewer.transportRects().play, 0.5f));
    CHECK(r.player().playing());
    for (int i = 0; i < 4000 && r.player().frame() < 4; ++i) {
        r.h.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(r.player().frame() >= 4);
    r.h.click(r.inRect(r.viewer.transportRects().play, 0.5f));
    CHECK_FALSE(r.player().playing());
    REQUIRE(r.settle());
    const std::uint64_t stopped = r.player().frame();
    CHECK(r.shows(stopped));

    // Grab the slider and drag to the middle: the clip shows each frame it passes, and ends on the one under the pointer.
    const ViewRect scrub = r.viewer.transportRects().scrub;
    REQUIRE(scrub.w > 50.0f);
    r.h.move(r.inRect(scrub, 0.02f));
    r.h.press();
    for (int i = 1; i <= 8; ++i) {
        r.h.move(r.inRect(scrub, 0.02f + 0.48f * static_cast<float>(i) / 8.0f));
    }
    r.h.release();
    REQUIRE(r.settle());
    CHECK((r.player().frame() == 5 || r.player().frame() == 6));
    CHECK(r.shows(r.player().frame()));

    // Keys, with the pointer over the picture: Space plays and pauses, Left and Right step a frame.
    r.h.move(r.onStage(0.5f, 0.5f));
    r.h.frames(2);
    CHECK(r.viewer.clipKeys());
    const std::uint64_t before = r.player().frame();
    r.h.key(ImGuiKey_RightArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == before + 1);
    CHECK(r.shows(before + 1));
    r.h.key(ImGuiKey_LeftArrow);
    r.h.key(ImGuiKey_LeftArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == before - 1);
    CHECK(r.shows(before - 1));
    r.h.key(ImGuiKey_Space);
    CHECK(r.player().playing());
    r.h.key(ImGuiKey_Space);
    CHECK_FALSE(r.player().playing());
    REQUIRE(r.settle());
    CHECK(r.shows(r.player().frame()));
}

TEST_CASE("Clip viewer: a note belongs to its frame, lists with its time, seeks back, and survives a reload",
          "[ui][notes][review-panel][clip-player][real-input]") {
    ClipRig r;
    r.h.click(r.centreOf(1));
    REQUIRE(r.settle());
    // Frame 3, then a pin on the picture, typed and entered.
    for (int i = 0; i < 3; ++i) {
        r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    }
    REQUIRE(r.settle());
    REQUIRE(r.player().frame() == 3);
    const ImVec2 where = r.onStage(0.5f, 0.5f);
    const ViewRect picture = r.viewer.panes().front().image;
    const ImVec2 pin = at(picture, 0.30f, 0.60f);
    (void)where;
    r.h.noteClick(pin);
    REQUIRE(r.notes.composing());
    r.h.frames(2);
    r.h.type("tree flickers here");
    r.h.key(ImGuiKey_Enter);
    REQUIRE(r.model.notes().live().size() == 1);
    const Note* n = r.model.notes().live().front();
    CHECK(n->outputJob == "job-clip");
    REQUIRE(n->outputFrame.has_value());
    CHECK(*n->outputFrame == 3);
    REQUIRE(n->outputClipTime.has_value());
    CHECK(std::abs(*n->outputClipTime - 3.0 / 30.0) < 1e-6);
    const std::string id = n->id;
    r.h.frames(2);
    CHECK(personVertexNear(pin, 4.0f)); // on its frame

    // Away: the note is not drawn. Back: it is.
    r.h.move(r.onStage(0.9f, 0.1f));
    r.h.key(ImGuiKey_RightArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 4);
    CHECK_FALSE(personVertexNear(pin, 4.0f));
    r.h.key(ImGuiKey_LeftArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 3);
    r.h.frames(2);
    CHECK(personVertexNear(pin, 4.0f));

    // It lists with its frame and time.
    CHECK(momentLabel(*n).find("frame 3") != std::string::npos);

    // Seek away, then click the listed note: the playhead goes to its frame.
    r.h.move(r.onStage(0.9f, 0.1f));
    for (int i = 0; i < 4; ++i) {
        r.h.key(ImGuiKey_RightArrow);
    }
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 7);
    ImGuiWindow* list = nullptr;
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (std::string(w->Name).find("notes-list") != std::string::npos) {
            list = w;
        }
    }
    REQUIRE(list != nullptr);
    r.h.click(ImVec2(list->Pos.x + 12.0f, list->Pos.y + 20.0f));
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 3);
    CHECK(r.shows(3));

    // Persisted: the journal holds the frame, and a fresh model reads it back.
    const auto journal = app::readJournal(app::journalPath(r.dir));
    REQUIRE(journal.has_value());
    REQUIRE(journal->notes.size() == 1);
    CHECK(journal->notes.front().outputFrame == std::optional<std::int64_t>(3));
    studio::StudioStore store2;
    CreateModel again("s-clip-reload");
    again.store = &store2;
    store2.applyInfo(openProject(r.dir));
    again.update(std::chrono::system_clock::now());
    REQUIRE(again.notes().live().size() == 1);
    CHECK(again.notes().find(id) != nullptr);
    CHECK(again.notes().find(id)->outputFrame == std::optional<std::int64_t>(3));
    CHECK(again.notes().find(id)->text == "tree flickers here");
}

TEST_CASE("Clip viewer: a box dragged on a clip frame stays on the picture while its note is being written",
          "[ui][notes][review-panel][clip-player][real-input]") {
    ClipRig r;
    r.h.click(r.centreOf(1));
    REQUIRE(r.settle());
    r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    REQUIRE(r.settle());
    const ViewRect picture = r.viewer.panes().front().image;
    const ImVec2 c0 = at(picture, 0.20f, 0.20f);
    const ImVec2 c1 = at(picture, 0.60f, 0.60f);
    r.h.move(c0);
    r.h.cmdDown();
    r.h.press();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        r.h.move(at(picture, 0.20f + 0.40f * k, 0.20f + 0.40f * k));
    }
    r.h.release();
    r.h.cmdUp();
    REQUIRE(r.notes.composing());
    for (int i = 0; i < 5; ++i) {
        r.h.frame();
        CHECK(personVertexNear(c0));
        CHECK(personVertexNear(c1));
    }
    r.h.type("brighter");
    r.h.key(ImGuiKey_Enter);
    REQUIRE(r.model.notes().live().size() == 1);
    CHECK(r.model.notes().live().front()->kind == "region");
    CHECK(r.model.notes().live().front()->outputFrame == std::optional<std::int64_t>(1));
    r.h.frames(2);
    CHECK(personVertexNear(c0)); // handed over to the saved note
}

// ---- the pencil (ADR-3271) ---------------------------------------------------------------------------------------------

namespace {

// Whether this frame's draw data holds a vertex in the pencil's red within `tol` points of `p`.
bool penVertexNear(ImVec2 p, float tol = 4.0f) {
    const ImDrawData* data = ImGui::GetDrawData();
    if (data == nullptr) {
        return false;
    }
    const ImU32 red = IM_COL32(255, 36, 36, 255);
    for (int i = 0; i < data->CmdListsCount; ++i) {
        for (const ImDrawVert& v : data->CmdLists[i]->VtxBuffer) {
            if (v.col == red && std::abs(v.pos.x - p.x) <= tol && std::abs(v.pos.y - p.y) <= tol) {
                return true;
            }
        }
    }
    return false;
}

// A freehand stroke by real input: D down, the left button pressed at `a`, dragged along an arc to `b`, released, D up.
// `late`: D is let go before the button is.
void pencilStroke(Harness& h, ImVec2 a, ImVec2 b, bool shift = false, bool late = false) {
    h.move(a);
    if (shift) {
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
        h.frame();
    }
    h.keyDown(ImGuiKey_D);
    h.press();
    for (int i = 1; i <= 10; ++i) {
        const float k = static_cast<float>(i) / 10.0f;
        h.move(ImVec2(a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k + 30.0f * std::sin(k * 3.14159f)));
    }
    if (late) {
        h.keyUp(ImGuiKey_D);
        h.move(b); // the stroke goes on without D
    } else {
        h.move(b);
    }
    h.release();
    if (!late) {
        h.keyUp(ImGuiKey_D);
    }
    if (shift) {
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
        h.frame();
    }
}

} // namespace

TEST_CASE("Pencil: D and a drag draw a stroke that stays; a tap of D, or typing, draws nothing",
          "[ui][pencil][review-panel][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(0)); // the still
    r.h.frames(3);
    REQUIRE(r.viewer.panes().size() == 1);
    REQUIRE(r.viewer.panes().front().ready);
    const ViewRect picture = r.viewer.panes().front().image;
    const ViewTransform before = r.viewer.state().view;

    SECTION("D held and a left drag draws a freehand line; it never pans, pins or opens a field") {
        pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.7f, 0.6f));
        REQUIRE(r.model.notes().openDrawings().size() == 1);
        const Note* d = r.model.notes().openDrawings().front();
        CHECK(d->shape == "line");
        CHECK(d->outputJob == "job-still");
        CHECK(d->points.size() >= 4);
        CHECK(std::abs(d->points[0] - 0.2f) < 0.02f);
        CHECK(std::abs(d->points[1] - 0.3f) < 0.02f);
        CHECK(std::abs(d->points[d->points.size() - 2] - 0.7f) < 0.02f);
        CHECK(std::abs(d->points[d->points.size() - 1] - 0.6f) < 0.02f);
        CHECK(r.viewer.state().view == before); // never pans
        CHECK_FALSE(r.notes.composing());       // never notes
        CHECK(r.model.notes().live().size() == 1);
        r.h.frames(2);
        CHECK(penVertexNear(at(picture, 0.2f, 0.3f))); // stays after the button is up
        CHECK(penVertexNear(at(picture, 0.7f, 0.6f)));
        // Smooth: far fewer points than the pointer's frames.
        CHECK(d->points.size() / 2 <= 12);
    }

    SECTION("a stroke begun with D stays a stroke when D is let go first") {
        pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.7f, 0.6f), false, true);
        REQUIRE(r.model.notes().openDrawings().size() == 1);
        CHECK(std::abs(r.model.notes().openDrawings().front()->points[0] - 0.2f) < 0.02f);
        CHECK(r.viewer.state().view == before);
        CHECK_FALSE(r.notes.composing());
    }

    SECTION("a tap of D, and a click with D, make nothing") {
        r.h.move(at(picture, 0.5f, 0.5f));
        r.h.key(ImGuiKey_D);
        CHECK(r.model.notes().live().empty());
        r.h.keyDown(ImGuiKey_D);
        r.h.press();
        r.h.release();
        r.h.keyUp(ImGuiKey_D);
        CHECK(r.model.notes().live().empty());
        CHECK_FALSE(r.edits->history().canUndo());
    }

    SECTION("a plain drag still pans, and Cmd still notes") {
        r.h.move(at(picture, 0.5f, 0.5f));
        r.h.press();
        r.h.move(at(picture, 0.6f, 0.5f));
        r.h.release();
        CHECK(r.model.notes().live().empty());
        r.h.noteClick(at(picture, 0.3f, 0.3f));
        CHECK(r.notes.composing());
        CHECK(r.model.notes().openDrawings().empty());
    }

    SECTION("Shift+D and a drag draw a straight arrow from the press to the release") {
        pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.7f, 0.6f), true);
        REQUIRE(r.model.notes().openDrawings().size() == 1);
        const Note* d = r.model.notes().openDrawings().front();
        CHECK(d->shape == "arrow");
        REQUIRE(d->points.size() == 4);
        CHECK(std::abs(d->points[0] - 0.2f) < 0.02f);
        CHECK(std::abs(d->points[2] - 0.7f) < 0.02f);
        CHECK(std::abs(d->points[3] - 0.6f) < 0.02f);
        r.h.frames(2);
        CHECK(penVertexNear(at(picture, 0.7f, 0.6f))); // the head sits at the release
        CHECK(r.viewer.state().view == before);
    }

    SECTION("D while a field has the keyboard draws nothing, and D goes into the field") {
        r.typingField = true;
        r.focusTyping = true;
        r.h.frames(3);
        REQUIRE(ImGui::GetIO().WantTextInput);
        const ViewRect pic = r.viewer.panes().front().image;
        r.h.move(at(pic, 0.3f, 0.3f));
        r.h.type("d");
        CHECK(std::string(r.typing) == "d");
        r.h.keyDown(ImGuiKey_D);
        r.h.press();
        r.h.move(at(pic, 0.6f, 0.5f));
        r.h.release();
        r.h.keyUp(ImGuiKey_D);
        CHECK(r.model.notes().openDrawings().empty());
    }

    SECTION("Cmd+D (or Ctrl, Alt) is not the pencil") {
        r.h.move(at(picture, 0.2f, 0.3f));
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        r.h.keyDown(ImGuiKey_D);
        r.h.press();
        r.h.move(at(picture, 0.6f, 0.5f));
        r.h.release();
        r.h.keyUp(ImGuiKey_D);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        r.h.frame();
        CHECK(r.model.notes().openDrawings().empty());
    }
}

TEST_CASE("Pencil: undo and redo are the app's, in one order with a scene edit, and never cross", "[ui][pencil][real-input]") {
    ClipRig r;
    r.wireEdits();
    REQUIRE(r.engine->loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    r.edits->attach(r.engine.get());
    r.h.click(r.centreOf(0));
    r.h.frames(3);
    const ViewRect picture = r.viewer.panes().front().image;
    const std::string path = "scene/volumeDensity";
    REQUIRE(r.engine->params().find(path) != nullptr);
    const float origin = r.engine->params().find(path)->baseComponent(0);
    const auto sceneEdit = [&](float to, float from) {
        ui::EditCommand c("Move Alien");
        r.engine->params().find(path)->setBaseComponent(0, to);
        c.params.push_back(ui::ParamChange{path, {from}, {to}});
        r.edits->history().push(std::move(c));
    };
    const auto strokes = [&] { return r.model.notes().openDrawings().size(); };

    sceneEdit(origin + 0.25f, origin);
    pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.5f, 0.3f));
    pencilStroke(r.h, at(picture, 0.2f, 0.7f), at(picture, 0.6f, 0.7f), true);
    REQUIRE(strokes() == 2);
    sceneEdit(origin + 0.5f, origin + 0.25f);

    // The menu names the action; one order: the scene edit, the arrow, the line, the older scene edit.
    CHECK(r.edits->menuLabel(app::EditAction::Undo) == "Undo Move Alien");
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    CHECK(strokes() == 2); // a scene undo leaves the drawings
    CHECK(r.edits->menuLabel(app::EditAction::Undo) == "Undo Draw Arrow");
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    CHECK(strokes() == 1);
    CHECK(r.engine->params().find(path)->baseComponent(0) == origin + 0.25f); // a stroke undo leaves the scene
    r.h.frames(2);
    CHECK_FALSE(penVertexNear(at(picture, 0.6f, 0.7f))); // gone from the picture
    CHECK(penVertexNear(at(picture, 0.2f, 0.3f)));
    CHECK(r.edits->menuLabel(app::EditAction::Undo) == "Undo Draw");
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    CHECK(strokes() == 0);

    // Redo brings them back, in order, with the focus anywhere (the viewer was not asked).
    REQUIRE(r.edits->execute(app::EditAction::Redo, *r.engine));
    REQUIRE(r.edits->execute(app::EditAction::Redo, *r.engine));
    CHECK(strokes() == 2);
    r.h.frames(2);
    CHECK(penVertexNear(at(picture, 0.6f, 0.7f)));
    REQUIRE(r.edits->execute(app::EditAction::Redo, *r.engine));
    CHECK(r.engine->params().find(path)->baseComponent(0) == origin + 0.5f);
    CHECK(strokes() == 2);

    // A new stroke after an undo drops what could be redone.
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    CHECK(r.edits->history().canRedo());
    pencilStroke(r.h, at(picture, 0.3f, 0.5f), at(picture, 0.5f, 0.5f));
    CHECK_FALSE(r.edits->history().canRedo());

    // The journal follows the undo: the removed stroke is not open after a reopen.
    const auto journal = app::readJournal(app::journalPath(r.dir));
    REQUIRE(journal.has_value());
    std::size_t open = 0;
    for (const app::JournalNote& n : journal->notes) {
        open += n.kind == "drawing" && n.status == "open" ? 1 : 0;
    }
    CHECK(open == strokes());
}

TEST_CASE("Pencil: Erase drawings takes the picture's drawings off in one undoable step", "[ui][pencil][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(0));
    r.h.frames(3);
    const ViewRect picture = r.viewer.panes().front().image;
    CHECK_FALSE(r.notes.hasDrawings("job-still")); // nothing to erase: the item is disabled
    pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.5f, 0.3f));
    pencilStroke(r.h, at(picture, 0.2f, 0.7f), at(picture, 0.6f, 0.7f));
    REQUIRE(r.model.notes().openDrawings().size() == 2);
    CHECK(r.notes.hasDrawings("job-still"));
    CHECK_FALSE(r.notes.hasDrawings("job-clip")); // another picture has none

    r.notes.eraseDrawings("job-still");
    CHECK(r.model.notes().openDrawings().empty());
    CHECK_FALSE(r.notes.hasDrawings("job-still"));
    r.h.frames(2);
    CHECK_FALSE(penVertexNear(at(picture, 0.2f, 0.3f)));
    CHECK(r.edits->menuLabel(app::EditAction::Undo) == "Undo Erase Drawings");
    REQUIRE(r.edits->execute(app::EditAction::Undo, *r.engine));
    CHECK(r.model.notes().openDrawings().size() == 2); // both back, one step
    r.h.frames(2);
    CHECK(penVertexNear(at(picture, 0.2f, 0.3f)));
    CHECK(penVertexNear(at(picture, 0.6f, 0.7f)));
    REQUIRE(r.edits->execute(app::EditAction::Redo, *r.engine));
    CHECK(r.model.notes().openDrawings().empty());
}

TEST_CASE("Pencil: a stroke is anchored to the picture through zoom, pan and A/B", "[ui][pencil][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(0));
    r.h.frames(3);
    ViewRect picture = r.viewer.panes().front().image;
    pencilStroke(r.h, at(picture, 0.3f, 0.4f), at(picture, 0.6f, 0.4f));
    REQUIRE(r.model.notes().openDrawings().size() == 1);

    // Zoom with the wheel at the pointer: the picture moves and grows, the stroke's ends stay on their detail.
    r.h.move(at(picture, 0.5f, 0.5f));
    ImGui::GetIO().AddMouseWheelEvent(0.0f, 3.0f);
    r.h.frames(2);
    ViewRect zoomed = r.viewer.panes().front().image;
    CHECK(zoomed.w > picture.w * 1.2f);
    CHECK(penVertexNear(at(zoomed, 0.3f, 0.4f), 5.0f));
    CHECK(penVertexNear(at(zoomed, 0.6f, 0.4f), 5.0f));

    // Pan with the plain left drag: the stroke goes with the picture.
    r.h.move(at(zoomed, 0.5f, 0.6f));
    r.h.press();
    r.h.move(ImVec2(ImGui::GetIO().MousePos.x - 40.0f, ImGui::GetIO().MousePos.y + 10.0f));
    r.h.release();
    r.h.frames(2);
    const ViewRect panned = r.viewer.panes().front().image;
    CHECK(std::abs(panned.x - zoomed.x) > 10.0f);
    CHECK(penVertexNear(at(panned, 0.3f, 0.4f), 5.0f));
    CHECK(penVertexNear(at(panned, 0.6f, 0.4f), 5.0f));
    CHECK(r.model.notes().openDrawings().size() == 1); // panning drew nothing

    // The line's width on screen is the same at any zoom: one stroke, the same outline thickness in points.
    // (Measured as the height of the dark round cap at its start.)
    const auto thickness = [&](const ViewRect& img) {
        const ImDrawData* data = ImGui::GetDrawData();
        const float cx = img.x + img.w * 0.3f; // the stroke's round start cap
        float lo = 1e9f, hi = -1e9f;
        const ImU32 dark = IM_COL32(kOutlineLevel, kOutlineLevel, kOutlineLevel, 255);
        for (int i = 0; i < data->CmdListsCount; ++i) {
            for (const ImDrawVert& v : data->CmdLists[i]->VtxBuffer) {
                if (v.col == dark && std::abs(v.pos.x - cx) < 20.0f && std::abs(v.pos.y - (img.y + img.h * 0.4f)) < 20.0f) {
                    lo = std::min(lo, v.pos.y);
                    hi = std::max(hi, v.pos.y);
                }
            }
        }
        return hi - lo;
    };
    const float zoomedWidth = thickness(panned);
    r.h.move(at(panned, 0.5f, 0.5f));
    ImGui::GetIO().AddMouseWheelEvent(0.0f, 3.0f);
    r.h.frames(2);
    const float widerWidth = thickness(r.viewer.panes().front().image);
    CHECK(zoomedWidth > 3.0f);
    CHECK(std::abs(zoomedWidth - widerWidth) < 1.5f);
}

TEST_CASE("Pencil: a stroke on a clip shows only at its frame, and its list row goes back to it",
          "[ui][pencil][review-panel][clip-player][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(1));
    REQUIRE(r.settle());
    r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    REQUIRE(r.settle());
    REQUIRE(r.player().frame() == 1);
    const ViewRect picture = r.viewer.panes().front().image;
    pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.7f, 0.5f));
    REQUIRE(r.model.notes().openDrawings().size() == 1);
    const Note* d = r.model.notes().openDrawings().front();
    CHECK(d->outputJob == "job-clip");
    REQUIRE(d->outputFrame.has_value());
    CHECK(*d->outputFrame == 1);
    CHECK(d->outputClipTime.has_value());
    r.h.frames(2);
    CHECK(penVertexNear(at(picture, 0.2f, 0.3f)));

    r.h.move(r.onStage(0.9f, 0.1f));
    r.h.key(ImGuiKey_RightArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 2);
    r.h.frames(2);
    CHECK_FALSE(penVertexNear(at(picture, 0.2f, 0.3f))); // not at this time
    r.h.key(ImGuiKey_LeftArrow);
    REQUIRE(r.settle());
    r.h.frames(2);
    CHECK(penVertexNear(at(picture, 0.2f, 0.3f)));

    // The marked copy of a clip frame has the drawing on it, and the clean frame is written beside it.
    StrokeData data;
    data.shape = d->shape;
    data.points = d->points;
    const auto made = writeMarkedPicture(d->outputFile, d->outputFrame, {data}, r.dir / "references", drawingStem(d->id));
    REQUIRE(made.has_value());
    CHECK(std::filesystem::exists(made->marked));
    CHECK(std::filesystem::exists(made->original));
    CHECK(made->marked != made->original);
    const auto marked = assets::loadImage(made->marked, true);
    REQUIRE(marked.has_value());
    // The line's start on the marked frame is the pencil's red.
    const auto px = [&](float u, float v) {
        const std::size_t x = static_cast<std::size_t>(u * static_cast<float>(marked->width));
        const std::size_t y = static_cast<std::size_t>(v * static_cast<float>(marked->height));
        return &marked->data[(y * marked->width + x) * 4];
    };
    const std::uint8_t* start = px(d->points[0], d->points[1]);
    CHECK(start[0] > 200);
    CHECK(start[1] < 90);

    // The list shows it as a Drawing with its time, and a click on the row puts the playhead back on its frame.
    r.h.move(r.onStage(0.9f, 0.1f));
    r.h.key(ImGuiKey_RightArrow);
    r.h.key(ImGuiKey_RightArrow);
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 3);
    ImGuiWindow* list = nullptr;
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (std::string(w->Name).find("notes-list") != std::string::npos) {
            list = w;
        }
    }
    REQUIRE(list != nullptr);
    r.h.click(ImVec2(list->Pos.x + 12.0f, list->Pos.y + 20.0f));
    REQUIRE(r.settle());
    CHECK(r.player().frame() == 1);
    CHECK(momentLabel(*d).find("frame 1") != std::string::npos);
}

TEST_CASE("Pencil: unsent drawings are kept with the project", "[ui][pencil][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(0));
    r.h.frames(3);
    const ViewRect picture = r.viewer.panes().front().image;
    pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.6f, 0.3f), true);
    pencilStroke(r.h, at(picture, 0.2f, 0.6f), at(picture, 0.7f, 0.7f));
    REQUIRE(r.model.notes().openDrawings().size() == 2);

    studio::StudioStore store2;
    CreateModel again("s-pencil-reload");
    again.store = &store2;
    store2.applyInfo(openProject(r.dir));
    again.update(std::chrono::system_clock::now());
    REQUIRE(again.notes().openDrawings().size() == 2);
    CHECK(again.notes().openDrawings()[0]->shape == "arrow");
    CHECK(again.notes().openDrawings()[1]->shape == "line");
    CHECK(again.notes().openDrawings()[1]->points == r.model.notes().openDrawings()[1]->points);

    // And they are on the picture again: the viewer draws them from the reopened project.
    r.notes.model = &again;
    r.notes.reset();
    r.h.frames(3);
    CHECK(penVertexNear(at(r.viewer.panes().front().image, 0.2f, 0.3f)));
    r.notes.model = &r.model;
}

TEST_CASE("Pencil: the layout holds at 1280x800 and a drawing lists with the open notes", "[ui][pencil][real-input]") {
    ClipRig r;
    r.wireEdits();
    r.h.click(r.centreOf(0));
    r.h.frames(3);
    const ViewRect picture = r.viewer.panes().front().image;
    REQUIRE(picture.w > 100.0f);
    CHECK(picture.x >= 0.0f);
    CHECK(picture.x + picture.w <= 1280.0f);
    CHECK(picture.y + picture.h <= 800.0f);
    CHECK(r.notes.listHeight(200.0f) == 0.0f); // nothing open: no list
    pencilStroke(r.h, at(picture, 0.2f, 0.3f), at(picture, 0.6f, 0.3f));
    r.h.frames(2);
    const float height = r.notes.listHeight(200.0f);
    CHECK(height > 0.0f); // a drawing alone is listed above the message box
    CHECK(height <= 200.0f);
}

namespace {

// Create's viewer and rail over a project folder, the groups made as Create makes them: the outputs as `output.list`
// answers them, and the project's own `references/web` folder read from disk. Results arrive the way they do there.
struct Assistant {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    Assistant() {
        rig.apply(plane, "acc-notes");
        rig.script(std::vector<fake::Turn>{fake::Turn{"Done.", {}, {}, nlohmann::json{{"delayMs", 10}}}});
    }
    ~Assistant() { plane.shutdown(); }
};

struct ArrivalRig {
    Harness h;
    std::filesystem::path dir = scratch("arrival");
    kit::ImageCache cache{std::make_unique<NullSink>()};
    nlohmann::json outputs = nlohmann::json::array();
    std::map<std::string, ResultAttachment> attached;
    std::vector<IterationWindow> windows;
    std::vector<ResultGroup> groups;
    std::map<std::string, ImVec2> cards; // where each card is, by job
    studio::StudioStore store;
    std::unique_ptr<Assistant> assistant;
    CreateWorkspace workspace{"s-arrival"}; // the real one: its wiring of viewer, notes and model, and its Send
    CreateModel& model = workspace.model();
    NotesController& notes = workspace.notes();
    ResultViewer& viewer = workspace.viewer();

    void picture(const std::filesystem::path& file) {
        std::filesystem::create_directories(file.parent_path());
        std::vector<std::uint8_t> rgba(320 * 180 * 4, 128);
        REQUIRE(assets::writePng(file, 320, 180, rgba).has_value());
    }
    void addOutput(const std::string& job, const std::string& iteration, double time) {
        const auto file = dir / "renders" / (job + ".png");
        picture(file);
        outputs.insert(outputs.begin(),
                       nlohmann::json{{"manifest", (dir / (job + ".avgen-render.json")).string()},
                                      {"job", job},
                                      {"tool", "render.capture"},
                                      {"kind", "capture"},
                                      {"state", "completed"},
                                      {"created", "2026-12-06T10:00:00Z"},
                                      {"current", true},
                                      {"files", nlohmann::json::array({nlohmann::json{{"path", file.string()},
                                                                                      {"bytes", 10},
                                                                                      {"sha256", job},
                                                                                      {"present", true}}})}});
        attached[job] = {iteration, "chorus", time};
    }
    void regroup() {
        groups = groupResults(parseOutputs(nlohmann::json{{"outputs", outputs}}), windows, ResultFilter::Everything, {},
                              attached, referenceCards(dir, windows));
    }
    // A newer iteration's render arrives.
    void renderArrives() {
        addOutput("job-new-" + std::to_string(outputs.size()), "it2", 30.0);
        regroup();
        h.frames(4);
    }
    // A reference picture is fetched into the project while iteration 2 runs.
    void referenceArrives(const std::string& name) {
        picture(dir / "references" / "web" / (name + ".png"));
        regroup();
        h.frames(4);
    }

    ArrivalRig() {
        REQUIRE(h.fontsOk);
        const auto now = std::chrono::system_clock::now();
        windows = {{"it1", 1, now - std::chrono::hours(3), now - std::chrono::hours(2)},
                   {"it2", 2, now - std::chrono::hours(1), std::nullopt}};
        addOutput("job-first", "it1", 10.0);
        addOutput("job-second", "it1", 20.0);
        regroup();
        workspace.store = &store;
        store.applyInfo(openProject(dir));
        workspace.update();
        viewer.images = &cache;
        h.body = [this] {
            cache.pump();
            if (assistant) {
                assistant->plane.pump();
            }
            workspace.update();
            viewer.drawControls(groups);
            viewer.draw(groups, ImVec2(0.0f, 480.0f));
            notes.drawViewerField(viewer);
            cards.clear();
            ResultCardEnv env{&cache, &viewer.state(), &notes};
            int i = 0;
            for (const ResultGroup& g : groups) {
                for (const ResultCard& c : g.cards) {
                    ImGui::PushID(c.job.c_str());
                    if (i++ % 6 != 0) {
                        ImGui::SameLine();
                    }
                    drawResultCard(c, 130.0f, env);
                    cards[c.job] = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f,
                                          (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
                    ImGui::PopID();
                }
            }
        };
        for (const ResultCard& c : groups.front().cards) {
            (void)cache.get(c.image, c.imageHash);
        }
        REQUIRE(cache.waitIdle(std::chrono::milliseconds(5000)));
        h.frames(4);
        REQUIRE(viewer.state().a == "job-first");
        REQUIRE(viewer.panes().front().ready);
    }
    ~ArrivalRig() {
        assistant.reset();
        std::filesystem::remove_all(dir);
    }

    void withAssistant() {
        assistant = std::make_unique<Assistant>();
        workspace.plane = &assistant->plane;
        h.frames(2);
    }
    // Send, as the button does it, and everything the assistant was then given.
    std::string send(const std::string& message) {
        workspace.setDraft(message);
        workspace.send();
        for (int i = 0; i < 3000 && assistant->rig.userMessages().empty(); ++i) {
            h.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::string all;
        for (const std::string& text : assistant->rig.userMessages()) {
            all += text + "\n";
        }
        return all;
    }
    void showJob(const std::string& job) {
        h.click(cards.at(job));
        h.frames(4);
        REQUIRE(viewer.state().a == job);
    }
    ViewRect picture_() const { return viewer.panes().front().image; }
    void box(float u0, float v0, float u1, float v1) {
        h.move(at(picture_(), u0, v0));
        h.cmdDown();
        h.press();
        for (int i = 1; i <= 4; ++i) {
            const float k = static_cast<float>(i) / 4.0f;
            h.move(at(picture_(), u0 + (u1 - u0) * k, v0 + (v1 - v0) * k));
        }
        h.release();
        h.cmdUp();
        h.frames(3);
    }
    std::vector<std::string> words() const {
        std::vector<std::string> out;
        for (const Note* n : model.notes().live()) {
            out.push_back(n->outputJob + ": " + n->text);
        }
        return out;
    }
};

} // namespace

TEST_CASE("The viewer always shows Final or Preview, in one place", "[ui][verdict][real-input]") {
    ArrivalRig r;
    const auto say = [&](std::optional<bool> final, std::vector<std::string> why) {
        for (ResultGroup& g : r.groups) {
            for (ResultCard& c : g.cards) {
                c.isFinal = final;
                c.previewReasons = why;
            }
        }
        r.h.frames(2);
        return r.viewer.panes().front();
    };
    CHECK(say(std::nullopt, {}).label.empty()); // an older record
    const ViewerPane full = say(true, {});
    CHECK(full.label == "Final");
    CHECK(full.labelRect.w > 0.0f);
    const ViewerPane quick = say(false, {"mist not fully formed", "small picture"});
    CHECK(quick.label == "Preview: mist not fully formed, small picture");
    CHECK(quick.labelRect.x == full.labelRect.x);
    CHECK(quick.labelRect.y == full.labelRect.y);
    CHECK(quick.labelRect.x + quick.labelRect.w <= quick.pane.x + quick.pane.w);
    // The pointer over it, a zoom: it does not move with the picture.
    r.h.move(ImVec2(quick.labelRect.x + 4.0f, quick.labelRect.y + 4.0f));
    r.viewer.state().view.zoom = 3.0f;
    r.h.frames(2);
    CHECK(r.viewer.panes().front().labelRect.x == quick.labelRect.x);
    CHECK(r.viewer.panes().front().labelRect.y == quick.labelRect.y);
}

namespace {

struct Mark {
    ViewRect ink;      // the box of what it draws: a glyph's quad may have empty strips
    ImVec2 middle{};   // the ink's centre of mass; two arrows that are each other turned round have it in their middle
};

// The glyph drawn in the swap button this frame: the one textured quad whose middle is on it.
Mark swapMark(const ViewRect& button) {
    Mark found;
    const ImTextureData& atlas = *ImGui::GetIO().Fonts->TexData;
    int count = 0;
    for (const ImDrawList* dl : ImGui::GetDrawData()->CmdLists) {
        const ImVector<ImDrawVert>& v = dl->VtxBuffer;
        for (int i = 0; i + 3 < v.Size; ++i) { // a glyph is four corners, clockwise, each with its own place in the atlas
            const ImVec2 lo = v[i].pos;
            const ImVec2 hi = v[i + 2].pos;
            const bool glyph = v[i + 1].pos.y == lo.y && v[i + 1].pos.x == hi.x && v[i + 3].pos.x == lo.x &&
                               v[i + 3].pos.y == hi.y && v[i].uv.x < v[i + 2].uv.x && v[i].uv.y < v[i + 2].uv.y &&
                               v[i + 1].uv.x == v[i + 2].uv.x && v[i + 3].uv.x == v[i].uv.x;
            const float x = (lo.x + hi.x) * 0.5f;
            const float y = (lo.y + hi.y) * 0.5f;
            if (glyph && x > button.x && x < button.x + button.w && y > button.y && y < button.y + button.h) {
                ++count;
                const int x0 = static_cast<int>(std::lround(v[i].uv.x * static_cast<float>(atlas.Width)));
                const int y0 = static_cast<int>(std::lround(v[i].uv.y * static_cast<float>(atlas.Height)));
                const int w = static_cast<int>(std::lround(v[i + 2].uv.x * static_cast<float>(atlas.Width))) - x0;
                const int h = static_cast<int>(std::lround(v[i + 2].uv.y * static_cast<float>(atlas.Height))) - y0;
                const float px = (hi.x - lo.x) / static_cast<float>(w);
                const float py = (hi.y - lo.y) / static_cast<float>(h);
                int l = w, t = h, r = 0, b = 0;
                double mass = 0.0, mx = 0.0, my = 0.0;
                for (int row = 0; row < h; ++row) {
                    for (int col = 0; col < w; ++col) {
                        const unsigned char* p = const_cast<ImTextureData&>(atlas).Pixels + ((y0 + row) * atlas.Width + x0 + col) * atlas.BytesPerPixel;
                        const double a = p[atlas.BytesPerPixel - 1] / 255.0;
                        mass += a;
                        mx += a * (col + 0.5);
                        my += a * (row + 0.5);
                        if (a > 0.1) {
                            l = std::min(l, col);
                            r = std::max(r, col + 1);
                            t = std::min(t, row);
                            b = std::max(b, row + 1);
                        }
                    }
                }
                REQUIRE(mass > 1.0);
                found.ink = {lo.x + px * static_cast<float>(l), lo.y + py * static_cast<float>(t), px * static_cast<float>(r - l), py * static_cast<float>(b - t)};
                found.middle = ImVec2(lo.x + px * static_cast<float>(mx / mass), lo.y + py * static_cast<float>(my / mass));
            }
        }
    }
    CHECK(count == 1);
    return found;
}

} // namespace

TEST_CASE("The swap button's arrows sit in its middle, as far from A as from B, and a click swaps them",
          "[ui][result-viewer][real-input]") {
    ArrivalRig r;
    applyTheme(app::AppearanceTheme::Dark);
    r.viewer.state().a = "job-first";
    r.viewer.state().b = "job-second";
    r.viewer.state().picked = true;
    r.viewer.state().mode = ViewMode::SideBySide;
    const auto right = [](const ViewRect& q) { return q.x + q.w; };

    for (const float scale : {1.0f, 2.0f}) {
        for (const float width : {1280.0f, 700.0f, 420.0f, 300.0f, 230.0f}) { // one line, then the pair on its own, then narrow
            INFO("scale " << scale << ", width " << width);
            ImGui::GetIO().DisplayFramebufferScale = ImVec2(scale, scale);
            ImGui::GetIO().DisplaySize = ImVec2(width, 800.0f);
            r.h.frames(3);
            const CompareRects c = r.viewer.compareRects();
            REQUIRE(c.swap.w > 0.0f);
            const auto [mark, middle] = swapMark(c.swap);
            REQUIRE(mark.w > 0.0f);
            CHECK(mark.x >= c.swap.x);
            CHECK(mark.y >= c.swap.y);
            CHECK(right(mark) <= right(c.swap));
            CHECK(mark.y + mark.h <= c.swap.y + c.swap.h);
            CHECK(std::abs(middle.x - (c.swap.x + c.swap.w * 0.5f)) <= 0.51f); // it sits on whole pixels
            CHECK(std::abs(middle.y - (c.swap.y + c.swap.h * 0.5f)) <= 0.51f);
            const float before = c.swap.x - right(c.a);
            const float after = c.b.x - right(c.swap);
            CHECK(std::abs(before - after) < 0.01f);
            CHECK(before >= 6.0f);
            CHECK(c.a.y == c.b.y);
            CHECK(right(c.b) <= width);
            CHECK((c.zoom.x >= right(c.b) || c.zoom.y >= c.b.y + c.b.h || c.zoom.y + c.zoom.h <= c.a.y)); // never over the pair
        }
    }

    const ViewRect swap = r.viewer.compareRects().swap;
    const ImVec2 middle(swap.x + swap.w * 0.5f, swap.y + swap.h * 0.5f);
    r.h.click(middle);
    CHECK(r.viewer.state().a == "job-second");
    CHECK(r.viewer.state().b == "job-first");
    r.viewer.state().b.clear(); // nothing to swap with
    r.h.frames(2);
    r.h.click(middle);
    CHECK(r.viewer.state().a == "job-second");
    CHECK(r.viewer.state().b.empty());
}

TEST_CASE("Results arriving: a note being written stays on its picture", "[ui][notes][arrival][real-input]") {
    ArrivalRig r;
    r.box(0.2f, 0.2f, 0.6f, 0.6f);
    REQUIRE(r.notes.composing());
    r.h.type("move the tree");

    SECTION("a fetched reference") {
        r.referenceArrives("lake");
        CHECK(r.viewer.state().a == "job-first");
        CHECK(r.notes.composing());
        r.h.type(" left");
        r.h.key(ImGuiKey_Enter);
        CHECK(r.words() == std::vector<std::string>{"job-first: move the tree left"});
        r.h.frames(4);
        CHECK(r.viewer.state().a == "job-first"); // not at that moment
        r.referenceArrives("hill");
        CHECK(r.viewer.state().a != "job-first"); // follows from the next one
    }
    SECTION("a newer render; Esc drops the note and following resumes") {
        r.renderArrives();
        CHECK(r.viewer.state().a == "job-first");
        r.h.key(ImGuiKey_Escape);
        CHECK_FALSE(r.notes.composing());
        CHECK(r.words().empty());
        r.h.frames(4);
        CHECK(r.viewer.state().a == "job-first");
        r.renderArrives();
        CHECK(r.viewer.state().a != "job-first");
    }
    SECTION("another card is clicked, and back") {
        r.h.click(r.cards.at("job-second"));
        r.h.frames(4);
        CHECK(r.viewer.state().a == "job-second");
        CHECK_FALSE(r.notes.composing()); // not shown over another picture
        CHECK(r.words().empty());         // and not turned into a note
        r.renderArrives();
        r.h.click(r.cards.at("job-first"));
        r.h.frames(4);
        REQUIRE(r.notes.composing());
        r.h.key(ImGuiKey_Escape);
        CHECK(r.words().empty());
    }
}

TEST_CASE("Results arriving: a box with no words yet survives a click elsewhere", "[ui][notes][arrival][real-input]") {
    ArrivalRig r;
    r.box(0.2f, 0.2f, 0.6f, 0.6f);
    REQUIRE(r.notes.composing());
    r.h.click(ImVec2(1270.0f, 790.0f));
    r.referenceArrives("lake");
    CHECK(r.notes.composing());
    CHECK(r.viewer.state().a == "job-first");
}

TEST_CASE("Results arriving: a stroke, a zoomed view and a comparison stay as they are",
          "[ui][notes][arrival][real-input]") {
    ArrivalRig r;
    SECTION("the pencil, mid-stroke") {
        r.h.move(at(r.picture_(), 0.2f, 0.3f));
        r.h.keyDown(ImGuiKey_D);
        r.h.press();
        r.h.move(at(r.picture_(), 0.4f, 0.4f));
        r.referenceArrives("lake");
        CHECK(r.viewer.state().a == "job-first");
        r.h.move(at(r.picture_(), 0.6f, 0.5f));
        r.h.release();
        r.h.keyUp(ImGuiKey_D);
        REQUIRE(r.model.notes().openDrawings().size() == 1);
        CHECK(r.model.notes().openDrawings().front()->outputJob == "job-first");
    }
    SECTION("zoomed in") {
        r.h.move(at(r.picture_(), 0.5f, 0.5f));
        ImGui::GetIO().AddMouseWheelEvent(0.0f, 3.0f);
        r.h.frames(3);
        const ViewTransform view = r.viewer.state().view;
        REQUIRE(view.zoom > 1.0f);
        r.renderArrives();
        CHECK(r.viewer.state().a == "job-first");
        CHECK(r.viewer.state().view == view);
        r.h.key(ImGuiKey_F); // fitted again
        r.renderArrives();
        CHECK(r.viewer.state().a != "job-first");
    }
    SECTION("comparing side by side") {
        setMode(r.viewer.state(), ViewMode::Single);
        pickB(r.viewer.state(), "job-second");
        setMode(r.viewer.state(), ViewMode::SideBySide);
        r.h.frames(3);
        r.renderArrives();
        CHECK(r.viewer.state().a == "job-first");
        CHECK(r.viewer.state().b == "job-second");
        CHECK(r.viewer.state().mode == ViewMode::SideBySide);
    }
}

TEST_CASE("Results arriving: a playing clip keeps playing", "[ui][notes][arrival][clip-player][real-input]") {
    ClipRig r;
    r.h.click(r.centreOf(1));
    REQUIRE(r.settle());
    r.h.click(r.inRect(r.viewer.transportRects().play, 0.5f));
    r.h.frames(2);
    REQUIRE(r.player().playing());
    ResultGroup newer = r.groups.front();
    newer.iteration = "it2";
    newer.n = 2;
    newer.cards.resize(1);
    newer.cards.front().job = "job-newer";
    newer.cards.front().iteration = "it2";
    r.groups.insert(r.groups.begin(), newer);
    r.h.frames(3);
    CHECK(r.viewer.state().a == "job-clip");
}

// ---- a clip's sound (ADR-3379): real clicks, a `Pulled` output (no device is opened; the test takes the samples) ----

namespace {

struct SoundRig : ClipRig {
    static constexpr std::size_t kLong = 120; // 4 s
    int toggles = 0;
    bool lastToggle = true;
    bool song = false;
    bool hushed = false;
    bool allowed = true;

    SoundRig() {
        const auto wav = dir / "tone.wav";
        REQUIRE(testing::writeTone(wav, 4.0));
        REQUIRE(testing::writeClip(dir / "tree.mp4", 96, 54, kLong, 30.0, wav));
        REQUIRE(testing::writeClip(dir / "other.mp4", 96, 54, kLong, 30.0, wav));
        REQUIRE(testing::writeClip(dir / "mute.mp4", 96, 54, kLong, 30.0));
        for (const char* name : {"other", "mute"}) {
            ResultCard c = groups[0].cards[1];
            c.job = std::string("job-") + name;
            c.title = name;
            c.video = (dir / (std::string(name) + ".mp4")).string();
            groups[0].cards.push_back(c);
        }
        viewer.sound().makeOutput = [] { return std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled); };
        viewer.soundChanged = [this](bool on) {
            ++toggles;
            lastToggle = on;
        };
        viewer.mayBeHeard = [this] { return allowed; };
        viewer.songPlaying = [this] { return song; };
        viewer.hushSong = [this](bool on) { hushed = on; };
        h.frames(3);
    }
    // Shows a card's clip, decoded: its picture and its sound.
    void open(std::size_t card) {
        h.click(centreOf(card));
        REQUIRE(settle());
        const std::filesystem::path file = groups[0].cards[card].video;
        if (player().hasAudio()) {
            for (int i = 0; i < 4000 && !viewer.sound().ready(file); ++i) {
                h.frame();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            REQUIRE(viewer.sound().ready(file));
        }
    }
    void clickPlay() { h.click(inRect(viewer.transportRects().play, 0.5f)); }
    void clickSpeaker() { h.click(inRect(viewer.transportRects().speaker, 0.5f)); }
    // `n` UI frames, the output taking a sixtieth of a second in each. The largest sample heard.
    float listen(int n) {
        float peak = 0.0f;
        std::vector<float> block(2 * 800);
        for (int i = 0; i < n; ++i) {
            h.frame();
            if (audio::AudioPlayer* out = viewer.sound().output()) {
                out->pull(block);
                for (const float v : block) {
                    peak = std::max(peak, std::abs(v));
                }
            }
        }
        return peak;
    }
    bool sounding() { return viewer.sound().sounding(); }
    // Where the sound is against the picture's clock, seconds.
    double apart() { return std::abs(viewer.sound().output()->positionSeconds() - player().playSeconds()); }
};

} // namespace

TEST_CASE("Clip sound: Play sounds from the playhead; Pause, a step and the end are silent", "[ui][review-panel][clip-sound][real-input]") {
    SoundRig r;
    r.open(1);
    CHECK(r.listen(5) == 0.0f); // standing: silent
    r.player().seek(30);
    REQUIRE(r.settle());
    r.clickPlay();
    CHECK(r.listen(3) > 0.3f);
    REQUIRE(r.sounding());
    r.listen(20);
    CHECK(r.apart() < 0.05);
    CHECK(r.viewer.sound().output()->positionSeconds() > 1.2); // from the playhead (1 s), not from the start
    r.clickPlay();
    CHECK_FALSE(r.player().playing());
    CHECK_FALSE(r.sounding());
    CHECK(r.listen(3) == 0.0f);
    r.h.click(r.inRect(r.viewer.transportRects().forward, 0.5f));
    CHECK(r.listen(5) == 0.0f);
    // A drag of the slider is silent; playing before it, the sound goes on from where it was let go.
    r.clickPlay();
    r.listen(3);
    const ViewRect scrub = r.viewer.transportRects().scrub;
    r.h.move(r.inRect(scrub, 0.2f));
    r.h.press();
    r.h.move(r.inRect(scrub, 0.6f));
    CHECK(r.listen(3) == 0.0f);
    r.h.release();
    CHECK(r.listen(4) > 0.3f);
    CHECK(r.apart() < 0.05);
    CHECK(r.viewer.sound().output()->positionSeconds() > 2.3);
    r.listen(120); // past the end
    CHECK_FALSE(r.player().playing());
    CHECK_FALSE(r.sounding());
}

TEST_CASE("Clip sound: the speaker button turns it off and on, and is disabled with no sound", "[ui][review-panel][clip-sound][real-input]") {
    SoundRig r;
    r.open(1);
    r.clickPlay();
    REQUIRE(r.listen(5) > 0.3f);
    REQUIRE(r.viewer.transportRects().speaker.w > 0.0f);
    r.clickSpeaker();
    CHECK_FALSE(r.viewer.soundOn);
    CHECK(r.toggles == 1);
    CHECK_FALSE(r.lastToggle);
    CHECK(r.player().playing()); // the picture goes on
    CHECK(r.listen(10) == 0.0f);
    r.clickSpeaker();
    CHECK(r.viewer.soundOn);
    CHECK(r.toggles == 2);
    CHECK(r.listen(5) > 0.3f);
    CHECK(r.apart() < 0.05); // back at the picture's place
    // A clip with no sound: the button is there and does nothing.
    r.open(3);
    REQUIRE(r.viewer.transportRects().speaker.w > 0.0f);
    r.clickSpeaker();
    CHECK(r.toggles == 2);
    CHECK(r.viewer.soundOn);
    r.clickPlay();
    CHECK(r.listen(10) == 0.0f);
}

TEST_CASE("Clip sound: another result, a viewer off screen and a show are silent; two side by side sound as one", "[ui][review-panel][clip-sound][real-input]") {
    SoundRig r;
    r.open(1);
    r.clickPlay();
    REQUIRE(r.listen(5) > 0.3f);
    r.open(2); // another clip chosen
    CHECK_FALSE(r.sounding());
    CHECK(r.listen(5) == 0.0f);
    r.clickPlay();
    CHECK(r.listen(5) > 0.3f);
    r.h.click(r.centreOf(0)); // a still
    CHECK(r.listen(5) == 0.0f);
    CHECK_FALSE(r.sounding());

    // Side by side: the first one, whose playhead leads.
    r.open(1);
    pickB(r.viewer.state(), "job-other");
    setMode(r.viewer.state(), ViewMode::SideBySide);
    REQUIRE(r.settle());
    r.clickPlay();
    CHECK(r.listen(10) > 0.3f);
    CHECK(r.apart() < 0.05);

    // A show or a recording: the picture plays, nothing is heard.
    r.allowed = false;
    CHECK(r.listen(5) == 0.0f);
    CHECK(r.player().playing());
    r.allowed = true;
    CHECK(r.listen(5) > 0.3f);

    // The viewer off screen (Create left): the clip stops.
    const auto body = r.h.body;
    r.h.body = [&] { r.viewer.beginFrame(); };
    r.h.frames(3);
    CHECK_FALSE(r.viewer.clip()->playing());
    CHECK_FALSE(r.sounding());
    r.h.body = body;
}

TEST_CASE("Clip sound: of the song and a clip, the one started last is heard", "[ui][review-panel][clip-sound][real-input]") {
    SoundRig r;
    r.song = true;
    r.open(1);
    CHECK_FALSE(r.hushed);
    r.clickPlay();
    CHECK(r.listen(5) > 0.3f);
    CHECK(r.hushed); // the song plays on, unheard
    r.clickPlay();
    r.h.frames(2);
    CHECK_FALSE(r.hushed);
    // The song started over a sounding clip pauses the clip.
    r.song = false;
    r.h.frames(2);
    r.clickPlay();
    r.listen(5);
    REQUIRE(r.sounding());
    r.song = true;
    r.h.frames(2);
    CHECK_FALSE(r.player().playing());
    CHECK_FALSE(r.sounding());
    CHECK_FALSE(r.hushed);
    // With the speaker off the song is left alone.
    r.clickSpeaker();
    r.clickPlay();
    r.listen(5);
    CHECK_FALSE(r.hushed);
}

namespace {
bool says(const std::string& all, const char* words) { return all.find(words) != std::string::npos; }
} // namespace

// ADR-3385: what Create shows of a clip the clean-up removed: one card a marked moment, each opening its own picture.
TEST_CASE("The kept moments of a removed clip open in the viewer, each with its own note", "[ui][review-panel][cleanup][real-input]") {
    ArrivalRig r;
    const auto clip = r.dir / "renders" / "walk.mp4";
    nlohmann::json kept = nlohmann::json::array();
    for (const int ms : {300, 2400}) {
        const auto file = r.dir / ".avgen/studio/kept" / ("mark-" + std::string(32, 'a') + "-" + std::to_string(ms) + ".jpg");
        std::filesystem::create_directories(file.parent_path());
        REQUIRE(assets::writeJpeg(file, 64, 36, std::vector<std::uint8_t>(64 * 36 * 4, static_cast<std::uint8_t>(ms / 10)), 90).has_value());
        kept.push_back(file.string());
    }
    r.outputs.push_back({{"manifest", clip.string() + ".avgen-render.json"}, {"job", "job-walk"}, {"tool", "render.start"}, {"kind", "sequence"},
                         {"state", "completed"}, {"created", "2026-12-06T09:00:00Z"}, {"current", false},
                         {"files", {{{"path", clip.string()}, {"bytes", 10}, {"sha256", "x"}, {"present", false}, {"smallCopies", kept}}}}});
    r.regroup();
    r.h.frames(4);
    std::vector<ResultCard> moments;
    for (const ResultGroup& g : r.groups) {
        for (const ResultCard& c : g.cards) {
            if (c.keptAt) {
                moments.push_back(c);
            }
        }
    }
    REQUIRE(moments.size() == 2);
    REQUIRE(moments[0].job != moments[1].job);
    for (const ResultCard& c : moments) {
        (void)r.cache.get(c.image, c.imageHash);
        REQUIRE(r.cache.waitIdle(std::chrono::milliseconds(5000)));
        r.showJob(c.job);
        REQUIRE(r.viewer.panes().size() == 1);
        CHECK(r.viewer.panes().front().ready);
        REQUIRE(r.viewer.panes().front().card != nullptr);
        CHECK(r.viewer.panes().front().card->image == c.image);
        CHECK(c.title == (*c.keptAt == 300 ? "walk, 0.30 s" : "walk, 2.40 s"));
    }
}

TEST_CASE("Sending a message takes every note still being written", "[ui][notes][send][real-input]") {
    ArrivalRig r;
    r.withAssistant();
    r.box(0.2f, 0.2f, 0.6f, 0.6f);
    r.h.type("alpha words");
    r.showJob("job-second");

    SECTION("one put away on another picture, with no words in the message box") {
        const std::string sent = r.send("");
        CHECK(says(sent, "alpha words"));
        CHECK(r.model.notes().openCount() == 0);
    }
    SECTION("that one and the one on screen, each on its own picture; an empty box is not sent") {
        r.box(0.3f, 0.3f, 0.7f, 0.7f);
        REQUIRE(r.notes.composing());
        r.h.type("beta words");
        r.showJob("job-first"); // puts the second away
        r.showJob("job-second");
        const std::string sent = r.send("do both");
        CHECK(says(sent, "do both"));
        CHECK(says(sent, "alpha words"));
        CHECK(says(sent, "beta words"));
        std::map<std::string, std::string> on;
        for (const Note& n : r.model.notes().all()) {
            on[n.text] = n.outputJob;
        }
        CHECK(on == std::map<std::string, std::string>{{"alpha words", "job-first"}, {"beta words", "job-second"}});
    }
    SECTION("its picture is no longer listed") {
        for (auto it = r.outputs.begin(); it != r.outputs.end(); ++it) {
            if ((*it)["job"] == "job-first") {
                r.outputs.erase(it);
                break;
            }
        }
        r.regroup();
        r.h.frames(4);
        CHECK(says(r.send("go"), "alpha words"));
    }
    SECTION("a second note begun on the picture while the first is still away") {
        r.box(0.3f, 0.3f, 0.7f, 0.7f);
        r.h.type("beta words");
        setMode(r.viewer.state(), ViewMode::SideBySide);
        pickB(r.viewer.state(), "job-first");
        setMode(r.viewer.state(), ViewMode::SideBySide);
        r.h.frames(4);
        REQUIRE(r.viewer.panes().size() == 2);
        // Leave the words' box first: while it is typed in, Cmd makes no mark.
        r.h.click(ImVec2(1270.0f, 790.0f));
        r.h.frames(2);
        const ViewRect other = r.viewer.panes()[1].image;
        r.h.move(at(other, 0.2f, 0.2f));
        r.h.cmdDown();
        r.h.press();
        r.h.move(at(other, 0.5f, 0.5f));
        r.h.release();
        r.h.cmdUp();
        r.h.frames(3);
        REQUIRE(r.words() == std::vector<std::string>{"job-second: beta words"}); // the new mark kept it first
        r.h.type("gamma words");
        setMode(r.viewer.state(), ViewMode::Single);
        r.h.frames(4);
        const std::string sent = r.send("all three");
        CHECK(says(sent, "alpha words"));
        CHECK(says(sent, "beta words"));
        CHECK(says(sent, "gamma words"));
    }
}

TEST_CASE("A note being written is saved when the project changes or Studio closes",
          "[ui][notes][send][real-input]") {
    ArrivalRig r;
    r.box(0.2f, 0.2f, 0.6f, 0.6f);
    r.h.type("alpha words");
    r.showJob("job-second");
    r.box(0.3f, 0.3f, 0.7f, 0.7f);
    r.h.type("beta words");
    const std::vector<std::string> both{"job-first: alpha words", "job-second: beta words"};

    SECTION("another project, and back") {
        const auto elsewhere = scratch("elsewhere");
        r.store.applyInfo(openProject(elsewhere));
        r.h.frames(3);
        CHECK(r.words().empty()); // nothing crossed into the other project
        r.store.applyInfo(openProject(r.dir));
        r.h.frames(3);
        std::vector<std::string> back = r.words();
        std::sort(back.begin(), back.end());
        CHECK(back == both);
        std::filesystem::remove_all(elsewhere);
    }
    SECTION("closing") {
        r.workspace.keepDrafts();
        const auto journal = app::readJournal(app::journalPath(r.dir));
        REQUIRE(journal.has_value());
        std::vector<std::string> saved;
        for (const auto& n : journal->notes) {
            saved.push_back(n.outputJob + ": " + n.text);
        }
        std::sort(saved.begin(), saved.end());
        CHECK(saved == both);
    }
}

// ---- a note's Enter hands the keyboard to the message box (the whole Create workspace, real keys) ---------------------

namespace {

struct ComposerRig : ArrivalRig {
    shell::CommandRegistry commands;
    bool first = true;

    ComposerRig() {
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        ImGui::GetIO().DisplaySize = ImVec2(1600.0f, 1000.0f);
        withAssistant();
        workspace.commands = &commands;
        workspace.registerCommands();
        workspace.images = &cache;
        workspace.viewerImages = &cache;
        workspace.showOutputs(nlohmann::json{{"outputs", outputs}});
        h.bare = true;
        h.body = [this] {
            cache.pump();
            assistant->plane.pump();
            workspace.update();
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            workspace.draw(dock, first);
            first = false;
        };
        h.frames(8);
        REQUIRE_FALSE(viewer.panes().empty());
        REQUIRE(viewer.panes().front().ready);
    }
    void enter() {
        h.key(ImGuiKey_Enter);
        h.frames(4);
    }
    // What the assistant has been sent, after giving a send the time to arrive.
    std::vector<std::string> sent(int wait = 400) {
        for (int i = 0; i < wait && assistant->rig.userMessages().empty(); ++i) {
            h.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        h.frames(10);
        return assistant->rig.userMessages();
    }
    // A note on the picture, its words typed; Enter is left to the test.
    void noteWords(float u, float v, const char* text) {
        h.move(at(picture_(), u, v));
        h.noteClick(at(picture_(), u, v));
        h.frames(3);
        REQUIRE(notes.composing());
        h.type(text);
    }
};

} // namespace

TEST_CASE("Create: Enter adds a note and the next Enter sends it", "[ui][notes][send][note-enter][real-input]") {
    ComposerRig r;
    r.noteWords(0.4f, 0.4f, "alpha words");
    const ViewTransform view = r.viewer.state().view;
    r.enter();
    CHECK_FALSE(r.notes.composing());
    CHECK(r.sent(40).empty()); // the Enter that added it sends nothing
    CHECK(r.viewer.state().view == view);
    r.enter();
    const auto all = r.sent();
    REQUIRE(all.size() == 1);
    CHECK(says(all.front(), "alpha words"));
}

TEST_CASE("Create: a held Enter adds the note and never also sends", "[ui][notes][send][note-enter][real-input]") {
    ComposerRig r;
    r.noteWords(0.4f, 0.4f, "alpha words");
    r.h.keyDown(ImGuiKey_Enter);
    r.h.frames(90); // well past the key's repeat delay
    CHECK(r.sent(40).empty());
    r.h.keyUp(ImGuiKey_Enter);
    r.h.frames(10);
    CHECK(r.sent(40).empty());
    REQUIRE(r.model.notes().openCount() == 1);
    r.enter();
    CHECK(r.sent().size() == 1);
}

TEST_CASE("Create: the message being written is kept and goes with the notes", "[ui][notes][send][note-enter][real-input]") {
    ComposerRig r;
    r.workspace.setDraft("make it darker"); // the keyboard is in the box
    r.h.frames(4);
    r.noteWords(0.3f, 0.3f, "alpha words"); // Cmd + click straight from the box
    CHECK(r.workspace.draft() == "make it darker");
    r.enter();
    r.h.type(" please"); // at the end of what was there
    CHECK(r.workspace.draft() == "make it darker please");
    r.enter();
    const auto all = r.sent();
    REQUIRE(all.size() == 1);
    CHECK(says(all.front(), "make it darker please"));
    CHECK(says(all.front(), "alpha words"));
}

TEST_CASE("Create: two notes in a row, then one Enter sends both", "[ui][notes][send][note-enter][real-input]") {
    ComposerRig r;
    r.noteWords(0.3f, 0.3f, "alpha words");
    r.enter();
    r.noteWords(0.7f, 0.6f, "beta words"); // from the message box
    CHECK(r.workspace.draft().empty());
    r.enter();
    CHECK(r.sent(40).empty());
    r.enter();
    const auto all = r.sent();
    REQUIRE(all.size() == 1);
    CHECK(says(all.front(), "alpha words"));
    CHECK(says(all.front(), "beta words"));
}

TEST_CASE("Create: a time note's Enter hands over too; Escape does not", "[ui][notes][send][note-enter][real-input]") {
    ComposerRig r;
    SECTION("a time note") {
        r.notes.beginTimeNote();
        r.h.frames(3);
        r.h.type("alpha words");
        r.enter();
        REQUIRE(r.model.notes().openCount() == 1);
        r.enter();
        CHECK(r.sent().size() == 1);
    }
    SECTION("Escape leaves the keyboard where it was") {
        r.noteWords(0.4f, 0.4f, "alpha words");
        r.h.key(ImGuiKey_Escape);
        r.h.frames(4);
        r.enter();
        CHECK(r.sent(40).empty());
    }
}

// ---- small pictures are not blown up (ADR-3447) -------------------------------------------------------------------------

namespace {

// Stills of the given sizes in a viewer, as Create draws it. A is the first, B the second.
struct FitRig {
    Harness h;
    std::filesystem::path dir = scratch("fit");
    kit::ImageCache cache;
    std::vector<ResultGroup> groups;
    studio::StudioStore store;
    CreateModel model{"s-fit"};
    NotesController notes;
    ResultViewer viewer;

    static kit::ImageCache::Options viewerOptions() {
        kit::ImageCache::Options o; // as the application sizes the viewer's cache
        o.atlas = 4096;
        o.slotWidth = 1920;
        o.slotHeight = 1080;
        return o;
    }

    FitRig(const std::vector<std::pair<int, int>>& sizes, float scale, ImVec2 display = ImVec2(1280.0f, 800.0f))
        : cache(viewerOptions(), std::make_unique<NullSink>()) {
        REQUIRE(h.fontsOk);
        ImGui::GetIO().DisplaySize = display;
        ImGui::GetIO().DisplayFramebufferScale = ImVec2(scale, scale);
        ResultGroup g;
        g.title = "Iteration 1";
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            const auto [w, hh] = sizes[i];
            ResultCard card;
            card.job = "job-" + std::to_string(i + 1);
            card.title = card.job;
            card.image = (dir / (card.job + ".png")).string();
            card.present = true;
            card.kind = ResultKind::Still;
            std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * static_cast<std::size_t>(hh) * 4, 128);
            REQUIRE(assets::writePng(card.image, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(hh), rgba)
                        .has_value());
            g.cards.push_back(card);
        }
        groups = {g};
        model.store = &store;
        store.applyInfo(openProject(dir));
        model.update(std::chrono::system_clock::now());
        notes.model = &model;
        viewer.images = &cache;
        viewer.overlay = [this](ImDrawList& dl, const ViewerPane& pane) { notes.drawViewerPane(dl, pane); };
        const float height = display.y - 280.0f;
        h.body = [this, height] {
            cache.pump();
            notes.update();
            viewer.drawControls(groups);
            viewer.draw(groups, ImVec2(0.0f, height));
            notes.drawViewerField(viewer);
        };
        for (const ResultCard& c : groups.front().cards) {
            (void)cache.get(c.image, c.imageHash);
        }
        REQUIRE(cache.waitIdle(std::chrono::milliseconds(20000)));
        h.frames(4);
        pickA(viewer.state(), "job-1");
        if (sizes.size() > 1) {
            pickB(viewer.state(), "job-2");
            setMode(viewer.state(), ViewMode::Single);
        }
        h.frames(2);
        REQUIRE(viewer.panes().front().ready);
    }
    ~FitRig() { std::filesystem::remove_all(dir); }

    [[nodiscard]] ViewerPane pane(std::size_t i = 0) const { return viewer.panes().at(i); }
};

// The rect a picture of w x h points must have in `box`: never enlarged, shrunk to fit, centred.
ViewRect unenlarged(const ViewRect& box, float w, float h) {
    const float s = std::min({1.0f, box.w / w, box.h / h});
    return {box.x + (box.w - w * s) * 0.5f, box.y + (box.h - h * s) * 0.5f, w * s, h * s};
}

void checkRect(const ViewRect& got, const ViewRect& want) {
    CHECK(std::abs(got.x - want.x) < 1.0f);
    CHECK(std::abs(got.y - want.y) < 1.0f);
    CHECK(std::abs(got.w - want.w) < 1.0f);
    CHECK(std::abs(got.h - want.h) < 1.0f);
}

} // namespace

TEST_CASE("Viewer: a picture is never enlarged beyond its own size; a bigger one is shrunk to fit",
          "[ui][create][viewer][fit]") {
    const float scale = GENERATE(1.0f, 2.0f);
    const auto size = GENERATE(std::pair{160, 90}, std::pair{960, 540}, std::pair{1920, 1080}, std::pair{3840, 2160});
    const float wide = GENERATE(1280.0f, 2600.0f);
    CAPTURE(scale, size.first, size.second, wide);
    FitRig r({size}, scale, ImVec2(wide, wide * 0.6f));
    const ViewerPane p = r.pane();
    checkRect(p.image, unenlarged(p.pane, static_cast<float>(size.first), static_cast<float>(size.second)));
}

TEST_CASE("Viewer: key 1 is one source pixel to one screen pixel, and the wheel zooms from the fitted size",
          "[ui][create][viewer][fit]") {
    const float scale = GENERATE(1.0f, 2.0f);
    const auto size = GENERATE(std::pair{160, 90}, std::pair{960, 540}, std::pair{3840, 2160});
    CAPTURE(scale, size.first);
    FitRig r({size}, scale);
    const ViewRect fitted = r.pane().image;
    r.h.move(at(fitted, 0.5f, 0.5f));
    r.h.key(ImGuiKey_1);
    r.h.frames(2);
    CHECK(std::abs(r.pane().image.w - static_cast<float>(size.first) / scale) < 1.0f);
    CHECK(std::abs(r.pane().image.h - static_cast<float>(size.second) / scale) < 1.0f);
    r.h.key(ImGuiKey_F);
    r.h.frames(2);
    checkRect(r.pane().image, fitted);
    ImGui::GetIO().AddMouseWheelEvent(0.0f, 1.0f);
    r.h.frames(2);
    CHECK(std::abs(r.pane().image.w - fitted.w * 1.15f) < 1.0f);
}

TEST_CASE("Viewer: a note on a small picture lands on the spot that was clicked, fitted and at 1:1",
          "[ui][create][viewer][fit][notes]") {
    const float scale = GENERATE(1.0f, 2.0f);
    const bool actual = GENERATE(false, true);
    CAPTURE(scale, actual);
    FitRig r({{160, 90}}, scale);
    if (actual) {
        r.h.move(at(r.pane().image, 0.5f, 0.5f));
        r.h.key(ImGuiKey_1);
        r.h.frames(2);
    }
    const ViewRect picture = r.pane().image;
    REQUIRE(picture.w < 200.0f);
    r.h.noteClick(at(picture, 0.30f, 0.60f));
    REQUIRE(r.notes.composing());
    r.h.frames(2);
    r.h.type("here");
    r.h.key(ImGuiKey_Enter);
    REQUIRE(r.model.notes().live().size() == 1);
    const Note* n = r.model.notes().live().front();
    CHECK(std::abs(n->x - 0.30) < 0.02);
    CHECK(std::abs(n->y - 0.60) < 0.02);
}

TEST_CASE("Viewer: two results of one shape line up at the larger one's size in wipe, side by side and flip",
          "[ui][create][viewer][fit]") {
    const float scale = GENERATE(1.0f, 2.0f);
    const bool smallIsA = GENERATE(true, false);
    CAPTURE(scale, smallIsA);
    const std::pair small{160, 90};
    const std::pair large{480, 270};
    FitRig r({smallIsA ? small : large, smallIsA ? large : small}, scale);

    setMode(r.viewer.state(), ViewMode::Wipe);
    r.h.frames(2);
    REQUIRE(r.viewer.panes().size() == 2);
    REQUIRE(r.pane(1).ready);
    checkRect(r.pane(0).image, r.pane(1).image);
    CHECK(std::abs(r.pane(0).image.w - 480.0f) < 1.0f);

    setMode(r.viewer.state(), ViewMode::SideBySide);
    r.h.frames(2);
    checkRect(r.pane(0).image, unenlarged(r.pane(0).pane, 480.0f, 270.0f));
    checkRect(r.pane(1).image, unenlarged(r.pane(1).pane, 480.0f, 270.0f));

    setMode(r.viewer.state(), ViewMode::Flip);
    r.h.frames(2);
    const ViewRect first = r.pane().image;
    toggleFlip(r.viewer.state());
    r.h.frames(2);
    checkRect(r.pane().image, first);
    CHECK(std::abs(first.w - 480.0f) < 1.0f);
}

TEST_CASE("Viewer: two results of different shapes are each shown no larger than their own size",
          "[ui][create][viewer][fit]") {
    FitRig r({{160, 90}, {90, 160}}, 2.0f);
    setMode(r.viewer.state(), ViewMode::SideBySide);
    r.h.frames(2);
    REQUIRE(r.viewer.panes().size() == 2);
    checkRect(r.pane(0).image, unenlarged(r.pane(0).pane, 160.0f, 90.0f));
    checkRect(r.pane(1).image, unenlarged(r.pane(1).pane, 90.0f, 160.0f));
}

TEST_CASE("Viewer: a small clip is shown at its own size from the first frame", "[ui][create][viewer][fit]") {
    ClipRig r; // a 96 x 54 clip
    r.h.frames(2);
    pickA(r.viewer.state(), "job-clip");
    int seen = 0;
    for (int i = 0; i < 1000 && seen < 5; ++i) {
        r.h.frame();
        const auto& panes = r.viewer.panes();
        if (!panes.empty() && panes.front().ready) {
            CHECK(std::abs(panes.front().image.w - 96.0f) < 1.0f);
            CHECK(std::abs(panes.front().image.h - 54.0f) < 1.0f);
            ++seen;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(seen == 5);
}

// `[.small-picture-look]` (hidden) draws a 160 x 90 result and a large one of fine lines in the viewer, at 2x, into PNGs:
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[small-picture-look]'.
TEST_CASE("Viewer: pictures of a small and a large result", "[.small-picture-look]") {
    const char* into = std::getenv("AVGEN_LOOK_DIR");
    if (into == nullptr) {
        SKIP("set AVGEN_LOOK_DIR");
    }
    struct Shot {
        const char* name;
        int w, h;
        ImVec2 display;
    };
    for (const Shot shot : {Shot{"small-160x90", 160, 90, ImVec2(900.0f, 640.0f)},
                            Shot{"lines-1920x1080", 1920, 1080, ImVec2(400.0f, 420.0f)}}) {
        Harness h;
        REQUIRE(h.fontsOk);
        ImGui::GetIO().DisplaySize = shot.display;
        const auto dir = scratch("look");
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(shot.w) * static_cast<std::size_t>(shot.h) * 4, 255);
        for (int y = 0; y < shot.h; ++y) {
            for (int x = 0; x < shot.w; ++x) {
                const float dx = static_cast<float>(x) - shot.w * 0.5f;
                const float dy = static_cast<float>(y) - shot.h * 0.5f;
                const float r = std::sqrt(dx * dx + dy * dy);
                // Rings and a disc: round edges and thin lines show blocks and jaggies.
                const bool ring = shot.w > 200 ? (static_cast<int>(r) % 6) < 2 : (static_cast<int>(r / 3.0f) % 3) == 0;
                std::uint8_t* p = rgba.data() + (static_cast<std::size_t>(y) * shot.w + x) * 4;
                p[0] = ring ? 235 : 24;
                p[1] = ring ? 210 : static_cast<std::uint8_t>(40 + 120 * y / shot.h);
                p[2] = ring ? 90 : static_cast<std::uint8_t>(60 + 160 * x / shot.w);
            }
        }
        ResultCard card;
        card.job = "job-1";
        card.title = shot.name;
        card.image = (dir / "p.png").string();
        card.present = true;
        card.kind = ResultKind::Still;
        REQUIRE(assets::writePng(card.image, static_cast<std::uint32_t>(shot.w), static_cast<std::uint32_t>(shot.h), rgba)
                    .has_value());
        ResultGroup g;
        g.title = "Iteration 1";
        g.cards = {card};
        const std::vector<ResultGroup> groups{g};
        testui::Picture picture;
        picture.open(false);
        h.picture = &picture;
        {
            kit::ImageCache cache(FitRig::viewerOptions(), kit::makeGpuTextureSink(picture.context()));
            ResultViewer viewer;
            viewer.images = &cache;
            h.body = [&] {
                cache.pump();
                viewer.drawControls(groups);
                viewer.draw(groups, ImVec2(0.0f, shot.display.y - 60.0f));
            };
            (void)cache.get(card.image);
            REQUIRE(cache.waitIdle(std::chrono::milliseconds(20000)));
            h.frames(5);
            picture.save(std::filesystem::path(into) / (std::string(shot.name) + ".png"));
            h.picture = nullptr;
        }
        picture.close();
        std::filesystem::remove_all(dir);
    }
}
