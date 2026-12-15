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
// double-click edits it; Time note (the list's button) opens its field and Enter adds; the viewport's Note mode.
//
// In this binary because it needs the interface fonts (avgen_platform). A headless ImGui context, no window, no GPU:
// the image cache writes to a sink that only hands back a texture id.

#include "assets/image.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/notes_panel.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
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
    std::function<void()> body;

    void frame() {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("host", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        if (body) {
            body();
        }
        ImGui::End();
        ImGui::Render();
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
        // As Create draws them (ADR-2671): the viewer's controls on one row, the picture, then the notes under it.
        viewer.drawControls(groups);
        viewer.draw(groups, ImVec2(0.0f, 520.0f));
        notes.drawViewerField(viewer);
        notes.drawSection(200.0f);
    };
    h.frames(3);
    REQUIRE(viewer.panes().size() == 1);
    REQUIRE(viewer.panes().front().ready);
    const ViewRect picture = viewer.panes().front().image;
    REQUIRE(picture.w > 100.0f);

    const auto liveCount = [&] { return model.notes().live().size(); };

    SECTION("press, release: a pin, its field, typed words, Enter") {
        h.click(at(picture, 0.30f, 0.60f));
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
        h.press();
        for (int i = 1; i <= 6; ++i) {
            const float k = static_cast<float>(i) / 6.0f;
            h.move(at(picture, 0.20f + 0.40f * k, 0.20f + 0.40f * k));
        }
        h.release();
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

    SECTION("right-drag pans and never marks") {
        h.move(at(picture, 0.5f, 0.5f));
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        h.frame();
        h.move(at(picture, 0.6f, 0.5f));
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        h.frame();
        CHECK_FALSE(notes.composing());
        CHECK(liveCount() == 0);
    }

    SECTION("the Time note button opens its field; typing and Enter add a time note") {
        // The notes' header shows once there is a note (ADR-2671): make one the way a person does.
        h.click(at(picture, 0.5f, 0.5f));
        REQUIRE(notes.composing());
        h.frames(2);
        h.type("first");
        h.key(ImGuiKey_Enter);
        REQUIRE(liveCount() == 1);
        h.frames(1);
        const float below = picture.y + picture.h;
        const ImVec2 button = h.find("host", "Time note", ImVec2(0.0f, below), ImVec2(1280.0f, below + 80.0f));
        REQUIRE(button.x >= 0.0f);
        h.press();
        h.release();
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

TEST_CASE("Viewport Note mode: a real click pins and a real drag boxes", "[ui][notes][review-panel][real-input]") {
    Harness h;
    REQUIRE(h.fontsOk);
    CreateModel model("s-viewport-input");
    NotesController notes;
    notes.model = &model;
    notes.setToolActive(true);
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
    h.click(at(r, 0.5f, 0.5f));
    REQUIRE(notes.composing());
    h.frames(2);
    h.type("brighter");
    h.key(ImGuiKey_Enter);
    REQUIRE(model.notes().live().size() == 1);
    CHECK(model.notes().live().front()->kind == "pin");

    h.move(at(r, 0.1f, 0.1f));
    h.press();
    h.move(at(r, 0.3f, 0.3f));
    h.move(at(r, 0.4f, 0.4f));
    h.release();
    REQUIRE(notes.composing());
    h.frames(2);
    h.type("box");
    h.key(ImGuiKey_Enter);
    REQUIRE(model.notes().live().size() == 2);
    CHECK(model.notes().live().back()->kind == "region");
}

namespace {

// Whether this frame's draw data holds an accent-coloured vertex within `tol` points of `p`: the box's outline corner.
bool accentVertexNear(ImVec2 p, float tol = 3.0f) {
    const ImDrawData* data = ImGui::GetDrawData();
    if (data == nullptr) {
        return false;
    }
    for (int i = 0; i < data->CmdListsCount; ++i) {
        for (const ImDrawVert& v : data->CmdLists[i]->VtxBuffer) {
            if (v.col == palette().accent && std::abs(v.pos.x - p.x) <= tol && std::abs(v.pos.y - p.y) <= tol) {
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
        notes.drawSection(200.0f);
    };
    h.frames(3);
    REQUIRE(viewer.panes().size() == 1);
    const ViewRect picture = viewer.panes().front().image;
    const ImVec2 corner0 = at(picture, 0.20f, 0.20f);
    const ImVec2 corner1 = at(picture, 0.60f, 0.60f);

    h.move(corner0);
    h.press();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        h.move(at(picture, 0.20f + 0.40f * k, 0.20f + 0.40f * k));
    }
    h.release();
    REQUIRE(notes.composing());
    // The box is on the picture on every frame the field is open, not only while the pointer is down.
    for (int i = 0; i < 5; ++i) {
        h.frame();
        CHECK(accentVertexNear(corner0));
        CHECK(accentVertexNear(corner1));
    }
    h.type("move the tree left");
    h.key(ImGuiKey_Enter);
    REQUIRE(model.notes().live().size() == 1);
    h.frames(2);
    CHECK(accentVertexNear(corner0)); // the saved note's own box takes over

    // A second box, cancelled with Escape: gone.
    h.move(at(picture, 0.70f, 0.70f));
    h.press();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        h.move(at(picture, 0.70f + 0.20f * k, 0.70f + 0.20f * k));
    }
    h.release();
    REQUIRE(notes.composing());
    h.frame();
    CHECK(accentVertexNear(at(picture, 0.70f, 0.70f)));
    h.frames(2);
    h.key(ImGuiKey_Escape);
    CHECK_FALSE(notes.composing());
    h.frames(2);
    CHECK_FALSE(accentVertexNear(at(picture, 0.70f, 0.70f)));
    std::filesystem::remove_all(dir);
}
