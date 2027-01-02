// Inspect's tree of values (ADR-3443), driven by REAL ImGui mouse, wheel and key events through the real
// `InspectWorkspace` and `InspectEditor`, a real operator session and a real engine, headless. What a person asked for is
// what is checked: a heading opens where it stands and the others stay in view, nothing asks for "show more", a row does
// not repeat its headings, a search leaves the tree as it was, the key mark fills, a narrow panel still works, and what
// was open is open again after a selection and after a restart. On the panel before this one the first case fails: its
// headings were buttons that led to a page with a Back button.
//
// Two hidden cases are for looking and measuring, on a project of the reader's choice (default: an example with thousands
// of values): `[.inspector-look]` draws the panel in use into PNGs in AVGEN_LOOK_DIR (needs the GPU, no window), and
// `[.inspector-cost]` prints what a frame of the panel costs. AVGEN_LOOK_PROJECT=<project .json>.

#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "api/show_state.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/param_picker.hpp"
#include "ui/param_widget.hpp"
#include "ui/kit/tree_state.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/inspect_editor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_impl_wgpu.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;
namespace e2e = avgen::ui::e2e;

namespace {

constexpr const char* kInspector = "###inspect.inspector";

struct Rig {
    fs::path home = fs::temp_directory_path() / ("avgen-inspector-tree-" + std::to_string(::getpid()));
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
    std::unique_ptr<ui::inspect::InspectWorkspace> inspect;
    std::unique_ptr<ui::workspace::InspectEditor> editor;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours{5};

    explicit Rig(const fs::path& project = {}) {
        fs::remove_all(home);
        fs::create_directories(home);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        us::OperatorRoots roots;
        roots.granted = {home};
        if (!project.empty()) {
            roots.granted.push_back(project.parent_path());
        }
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        const auto created = project.empty()
                                 ? op->session().call("project.create", json{{"path", (home / "show" / "show.json").string()}, {"scene", "empty"}})
                                 : op->session().call("project.open", json{{"path", project.string()}});
        INFO((created.error ? created.error->message : std::string{}));
        REQUIRE(created.success);
        client = std::make_unique<us::SessionClient>(op->session());
        poller = std::make_unique<us::InfoPoller>(*client);
        store.availability = us::AvailabilityCache(op->session());
        inspect = std::make_unique<ui::inspect::InspectWorkspace>(*client, store);
        editor = std::make_unique<ui::workspace::InspectEditor>(*client, store, *inspect);
        editor->edits = &edits;
        editor->host.transport = [] { return ui::edit::TransportFacts{}; };
        inspect->editor = editor.get();
    }
    ~Rig() {
        editor.reset();
        inspect.reset();
        poller.reset();
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(home, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // One frame of Studio's service half: the session, the info poll, Inspect's reads.
    void service() {
        now += std::chrono::milliseconds{16};
        op->session().pump();
        client->beginFrame();
        if (poller->tick(now) && poller->latest()) {
            (void)store.applyInfo(*poller->latest());
        }
        inspect->update(now);
        editor->update(now);
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
};

class Screen {
public:
    // `layout`: the layout file of an earlier session, as Studio reads it at its start.
    explicit Screen(Rig& rig, float width = 1600.0f, const std::string& layout = {}, std::optional<app::AppearanceTheme> drawn = {})
        : rig_(&rig) {
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ui::kit::keepTreeStateInLayout();
        ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());
        first_ = layout.empty();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(width, 1200.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        if (drawn) {
            ui::applyTheme(*drawn);
            io.DisplayFramebufferScale = ImVec2(2.0f, 2.0f);
        }
        fontsOk = ui::kit::loadFonts();
        if (drawn) {
            startPictures();
        }
        e2e::ItemRegistry::get().enable(true);
    }
    ~Screen() {
        e2e::ItemRegistry::get().enable(false);
        if (gpu_) {
            ImGui_ImplWGPU_Shutdown();
        }
        ImGui::DestroyContext(ctx_);
    }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    bool fontsOk = false;
    std::function<void()> also; // a window of the case's own
    double lastFrameMs = 0.0; // the interface's own part of the last frame

    // The panel as drawn, cut out of the last frame.
    void savePanel(const fs::path& file, const char* window = kInspector) {
        frames(3);
        auto image = gpu::readTexture8(*gpu_, picture_, wide(), high(), false);
        REQUIRE(image.has_value());
        const ImGuiWindow* w = ImGui::FindWindowByName(window);
        REQUIRE(w != nullptr);
        const auto x0 = static_cast<std::uint32_t>(std::max(0.0f, w->Pos.x * 2.0f));
        const auto y0 = static_cast<std::uint32_t>(std::max(0.0f, w->Pos.y * 2.0f));
        const std::uint32_t cw = std::min(image->width - x0, static_cast<std::uint32_t>(w->Size.x * 2.0f));
        const std::uint32_t ch = std::min(image->height - y0, static_cast<std::uint32_t>(w->Size.y * 2.0f));
        std::vector<std::uint8_t> cut;
        cut.reserve(static_cast<std::size_t>(cw) * ch * 4);
        for (std::uint32_t y = 0; y < ch; ++y) {
            const auto row = image->rgba.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(y0 + y) * image->width + x0) * 4);
            cut.insert(cut.end(), row, row + static_cast<std::ptrdiff_t>(cw) * 4);
        }
        REQUIRE(assets::writePng(file, cw, ch, cut).has_value());
    }

    void frame() {
        rig_->service();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        if (gpu_) {
            ImGui_ImplWGPU_NewFrame();
        }
        const auto began = std::chrono::steady_clock::now();
        ImGui::NewFrame();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        rig_->inspect->draw(dock, first_);
        if (also) {
            also();
        }
        first_ = false;
        ImGui::Render();
        lastFrameMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        if (gpu_) {
            drawPicture();
            return;
        }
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
    template <typename Pred>
    bool until(Pred done, int maxFrames = 600) {
        for (int i = 0; i < maxFrames && !done(); ++i) {
            frame();
        }
        return done();
    }
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void press(ImVec2 p) {
        move(p);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
    }
    void release() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    void click(ImVec2 p) {
        press(p);
        release();
        frames(2);
    }
    void wheel(ImVec2 at, float lines) {
        move(at);
        ImGui::GetIO().AddMouseWheelEvent(0.0f, lines);
        frames(2);
    }
    void type(const std::string& text) {
        ImGui::GetIO().AddInputCharactersUTF8(text.c_str());
        frames(3);
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(3);
    }
    bool shows(const std::string& label) { return centreOf(kInspector, label).x >= 0.0f; }
    // The centre of the nth reachable item with this shown label in a window ({-1,-1} when it is not drawn).
    ImVec2 centreOf(const std::string& window, const std::string& label, int index = 0, bool exact = true,
                    bool fullLabel = false) {
        e2e::Query q;
        q.window = window;
        q.label = label;
        q.exact = exact;
        q.fullLabel = fullLabel;
        q.index = index;
        const e2e::Item* it = e2e::ItemRegistry::get().find(q);
        return it != nullptr ? it->centre() : ImVec2(-1.0f, -1.0f);
    }
    // Waits (drawing frames) for the item, then clicks it.
    bool clickItem(const std::string& window, const std::string& label, int index = 0) {
        ImVec2 at(-1.0f, -1.0f);
        if (!until([&] {
                at = centreOf(window, label, index);
                return at.x >= 0.0f;
            })) {
            return false;
        }
        click(at);
        return true;
    }

private:
    [[nodiscard]] static std::uint32_t wide() { return static_cast<std::uint32_t>(ImGui::GetIO().DisplaySize.x * 2.0f); }
    [[nodiscard]] static std::uint32_t high() { return static_cast<std::uint32_t>(ImGui::GetIO().DisplaySize.y * 2.0f); }
    void startPictures() {
        gpu::ContextDesc desc;
        auto made = gpu::Context::create(desc);
        REQUIRE(made.has_value());
        gpu_ = std::move(*made);
        ImGui_ImplWGPU_InitInfo info;
        info.Device = gpu_->device().Get();
        info.NumFramesInFlight = 3;
        info.RenderTargetFormat = WGPUTextureFormat_RGBA8Unorm;
        REQUIRE(ImGui_ImplWGPU_Init(&info));
        wgpu::TextureDescriptor t{};
        t.size = {wide(), high(), 1};
        t.format = wgpu::TextureFormat::RGBA8Unorm;
        t.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
        picture_ = gpu_->device().CreateTexture(&t);
    }
    void drawPicture() {
        wgpu::CommandEncoder encoder = gpu_->device().CreateCommandEncoder();
        wgpu::RenderPassColorAttachment color{};
        color.view = picture_.CreateView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), rp.Get());
        rp.End();
        const wgpu::CommandBuffer commands = encoder.Finish();
        gpu_->queue().Submit(1, &commands);
    }

    std::unique_ptr<gpu::Context> gpu_; // only when the frames are drawn to a picture
    wgpu::Texture picture_;
    Rig* rig_;
    ImGuiContext* ctx_ = nullptr;
    bool first_ = true;
};

// A project open and Inspect current, the rows read.
bool ready(Rig& rig, Screen& screen) {
    if (!screen.until([&] { return rig.store.session.projectOpen(); })) {
        return false;
    }
    (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
    screen.frames(30);
    return rig.store.workspace.current == ui::shell::WorkspaceId::Inspect;
}

} // namespace


namespace {

std::vector<e2e::Item> inspectorItems() {
    std::vector<e2e::Item> out;
    for (const e2e::Item& it : e2e::ItemRegistry::get().items()) {
        if (it.reachable() && e2e::windowMatches(it.window, it.rootWindow, kInspector)) {
            out.push_back(it);
        }
    }
    return out;
}

std::string shownNow() { return "inspector has: " + e2e::ItemRegistry::get().near(kInspector, 80); }

// Clicks the panel's search field and types.
void searchFor(Screen& screen, const std::string& words) {
    const std::vector<e2e::Item> items = inspectorItems();
    const auto box = std::find_if(items.begin(), items.end(), [](const e2e::Item& it) { return it.inputable; });
    REQUIRE(box != items.end());
    screen.click(box->centre());
    screen.type(words);
}

// The middle of the item `id` ("key", "reset") on the row with this label.
const e2e::Item* onRow(const std::vector<e2e::Item>& items, const std::string& label, const std::string& id) {
    const auto row = std::find_if(items.begin(), items.end(), [&](const e2e::Item& it) { return it.shown() == label; });
    if (row == items.end()) {
        return nullptr;
    }
    for (const e2e::Item& it : items) {
        if (it.label == id && it.rect.y0 < row->rect.y1 && it.rect.y1 > row->rect.y0) {
            return &it;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Inspector: a heading opens in place, and the headings beside it stay", "[ui][inspect][inspector-tree][adr3443]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(ready(rig, screen));
    REQUIRE(screen.until([&] { return screen.shows("Post-processing"); }));
    CHECK(screen.shows("Main camera"));
    CHECK(screen.shows("Environment"));
    REQUIRE(screen.clickItem(kInspector, "Post-processing"));
    INFO(shownNow());
    REQUIRE(screen.until([&] { return screen.shows("Bloom"); }));
    CHECK(screen.shows("Main camera")); // still there: nothing to go back to
    for (const e2e::Item& it : inspectorItems()) {
        INFO(it.label);
        CHECK(it.shown() != "Back");
        CHECK_FALSE(it.shown().starts_with("Show "));
        CHECK_FALSE(it.shown().starts_with("post"));
    }
    REQUIRE(screen.clickItem(kInspector, "Bloom"));
    REQUIRE(screen.until([&] { return screen.shows("Intensity") && screen.shows("Threshold"); }));
    for (const e2e::Item& it : inspectorItems()) { // the headings say it once
        INFO(it.label);
        CHECK_FALSE(it.shown().starts_with("Bloom "));
    }
    // A second group opens beside it; a click on the heading closes it again.
    REQUIRE(screen.clickItem(kInspector, "Main camera"));
    screen.frames(4);
    CHECK(screen.shows("Post-processing"));
    REQUIRE(screen.clickItem(kInspector, "Main camera"));
    screen.frames(4);
    CHECK(screen.shows("Intensity"));
    REQUIRE(screen.clickItem(kInspector, "Bloom"));
    screen.frames(4);
    CHECK_FALSE(screen.shows("Threshold"));
}

TEST_CASE("Inspector: every value is reached by scrolling, and only the rows in view are drawn", "[ui][inspect][inspector-tree][adr3443]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(ready(rig, screen));
    REQUIRE(screen.clickItem(kInspector, "Environment"));
    REQUIRE(screen.clickItem(kInspector, "Post-processing"));
    REQUIRE(screen.until([&] { return screen.shows("Bloom"); }));
    // Open what is inside, from the bottom up so that what is still to be clicked does not move.
    for (const char* group : {"Lens", "Grade", "Bloom"}) {
        if (screen.shows(group)) {
            REQUIRE(screen.clickItem(kInspector, group));
        }
    }
    screen.frames(10);
    const std::size_t drawn = rig.editor->rowsDrawn();
    INFO("rows drawn " << drawn);
    CHECK(drawn < 60);
    std::set<std::string> seen;
    const ImVec2 over = screen.centreOf(kInspector, "Main camera");
    for (int i = 0; i < 400; ++i) {
        const std::size_t before = seen.size();
        for (const e2e::Item& it : inspectorItems()) {
            seen.insert(it.shown());
        }
        screen.wheel(over, -2.0f);
        if (i > 40 && seen.size() == before) {
            break;
        }
    }
    CHECK(rig.editor->rowsDrawn() < 60);
    CHECK_FALSE(seen.contains("Back"));
    // The last top-level heading is at the end of the same list.
    CHECK(seen.contains("Environment"));
    CHECK(seen.size() > 40);
    CHECK_FALSE(screen.shows("Main camera")); // scrolled away
}

TEST_CASE("Inspector: a search opens its matches where they are, and clearing it brings the tree back", "[ui][inspect][inspector-tree][adr3443]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(ready(rig, screen));
    REQUIRE(screen.clickItem(kInspector, "Main camera"));
    screen.frames(6);
    searchFor(screen, "bloom threshold");
    INFO(shownNow());
    REQUIRE(screen.until([&] { return screen.shows("Threshold"); }));
    CHECK(screen.shows("Post-processing"));
    CHECK(screen.shows("Bloom"));
    CHECK_FALSE(screen.shows("Main camera"));
    screen.key(ImGuiKey_Escape);
    REQUIRE(screen.until([&] { return screen.shows("Main camera"); }));
    CHECK_FALSE(screen.shows("Threshold")); // closed as it was
    CHECK_FALSE(screen.shows("Bloom"));
    // By the name the Environment's section gives it, which is the name it has here.
    searchFor(screen, "fog density");
    REQUIRE(screen.until([&] { return screen.shows("Fog density"); }));
}

TEST_CASE("Inspector: the key mark adds a key at the playhead and then shows it", "[ui][inspect][inspector-tree][adr3443]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(ready(rig, screen));
    searchFor(screen, "bloom threshold");
    std::vector<e2e::Item> items;
    const auto mark = [&]() -> const e2e::Item* {
        items = inspectorItems();
        return onRow(items, "Threshold", "key");
    };
    REQUIRE(screen.until([&] { return mark() != nullptr; }));
    CHECK_FALSE(mark()->checked);
    const std::string path = rig.editor->firstRowPath(static_cast<int>(rig.editor->rowsDrawn()) - 1);
    CHECK_FALSE(rig.engine.timeline().isAutomated(path));
    const std::size_t undo = rig.edits.history().undoSize();
    screen.click(mark()->centre());
    REQUIRE(screen.until([&] { return rig.engine.timeline().isAutomated(path); }));
    CHECK(rig.edits.history().undoSize() == undo + 1);
    CHECK(screen.until([&] { const e2e::Item* it = mark(); return it != nullptr && it->checked; }));
}

TEST_CASE("Inspector: a narrow panel keeps every control inside it and none on another", "[ui][inspect][inspector-tree][adr3443]") {
    for (const float width : {1600.0f, 900.0f, 640.0f}) {
        Rig rig;
        Screen screen(rig, width);
        REQUIRE(ready(rig, screen));
        INFO("at " << width << ", " << shownNow());
        std::string heading = "Post-processing"; // the name of a heading may be cut short too
        for (const e2e::Item& it : inspectorItems()) {
            if (it.shown().starts_with("Post-")) {
                heading = it.shown();
            }
        }
        REQUIRE(screen.clickItem(kInspector, heading));
        REQUIRE(screen.clickItem(kInspector, "Bloom"));
        INFO("at " << width << ", " << shownNow());
        REQUIRE(screen.until([&] { // its rows: their names may be cut short
            const std::vector<e2e::Item> now = inspectorItems();
            return std::count_if(now.begin(), now.end(), [](const e2e::Item& it) { return it.label == "key"; }) > 5;
        }));
        screen.frames(10);
        const std::vector<e2e::Item> items = inspectorItems();
        std::vector<const e2e::Item*> controls;
        for (const e2e::Item& it : items) {
            if (it.label == "##v" || it.label == "key" || it.label == "reset" || it.label.ends_with("###label")) {
                controls.push_back(&it);
                INFO("at " << width << ": " << it.label << " " << it.rect.x0 << ".." << it.rect.x1 << " in " << it.clip.x0 << ".." << it.clip.x1);
                CHECK(it.rect.x0 >= it.clip.x0 - 1.0f);
                CHECK(it.rect.x1 <= it.clip.x1 + 1.0f);
                CHECK((it.rect.x1 - it.rect.x0 >= 16.0f || it.label.ends_with("###label")));
            }
        }
        CHECK(controls.size() >= 8);
        for (std::size_t i = 0; i < controls.size(); ++i) {
            for (std::size_t j = i + 1; j < controls.size(); ++j) {
                const e2e::Rect both = e2e::intersect(controls[i]->rect, controls[j]->rect);
                INFO("at " << width << ": " << controls[i]->label << " over " << controls[j]->label);
                CHECK((both.x1 - both.x0 < 1.0f || both.y1 - both.y0 < 1.0f || controls[i]->id == controls[j]->id));
            }
        }
    }
}

TEST_CASE("Inspector: what is open is open again after a selection and after a restart", "[ui][inspect][inspector-tree][adr3443]") {
    std::string layout;
    {
        Rig rig;
        Screen screen(rig);
        REQUIRE(ready(rig, screen));
        REQUIRE(screen.clickItem(kInspector, "Post-processing"));
        REQUIRE(screen.clickItem(kInspector, "Bloom"));
        REQUIRE(screen.until([&] { return screen.shows("Threshold"); }));
        REQUIRE(screen.clickItem(kInspector, "Add Light..."));
        REQUIRE(screen.clickItem("", "Point"));
        REQUIRE(screen.until([&] { return rig.store.workspace.project.selection.refs().size() == 1; }));
        screen.frames(10);
        CHECK_FALSE(screen.shows("Threshold")); // the light's own values are what shows
        rig.store.select({});
        CHECK(screen.until([&] { return screen.shows("Threshold"); }));
        std::size_t size = 0;
        const char* text = ImGui::SaveIniSettingsToMemory(&size);
        layout.assign(text, size);
    }
    Rig rig;
    Screen screen(rig, 1600.0f, layout);
    REQUIRE(ready(rig, screen));
    CHECK(screen.until([&] { return screen.shows("Threshold"); }));
}

namespace {

// The picker as the MIDI panel and the Modulation panel hold it: the search, then the tree in a part that scrolls.
struct PickerWindow {
    ui::ParamPicker picker;
    std::string chosen;
    bool open = false;

    void draw(app::Engine& engine) {
        if (!open) {
            picker.open(engine);
            open = true;
        }
        ImGui::SetNextWindowPos(ImVec2(300.0f, 100.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(420.0f, 560.0f), ImGuiCond_Always);
        if (ImGui::Begin("Picker", nullptr, ImGuiWindowFlags_NoDocking)) {
            picker.search();
            ImGui::BeginChild("##tree");
            if (const auto picked = picker.tree(engine, chosen)) {
                chosen = *picked;
            }
            ImGui::EndChild();
        }
        ImGui::End();
    }
};

} // namespace

TEST_CASE("The value picker: open the headings, click a value, and search for one", "[ui][inspector-tree][adr3443]") {
    Rig rig;
    Screen screen(rig);
    PickerWindow window;
    screen.also = [&] { window.draw(rig.engine); };
    screen.frames(3);
    REQUIRE(screen.clickItem("Picker", "Post-processing"));
    REQUIRE(screen.clickItem("Picker", "Bloom"));
    REQUIRE(screen.clickItem("Picker", "Threshold"));
    CHECK(window.chosen == "post/bloom/threshold");
    REQUIRE(screen.clickItem("Picker", "Enabled")); // a switch can be moved by a control too: a value like the rest
    CHECK(window.chosen == "post/bloom/enabled");
    const std::vector<e2e::Item>& items = e2e::ItemRegistry::get().items();
    const auto box = std::find_if(items.begin(), items.end(), [](const e2e::Item& it) { return it.label == "##picker-search"; });
    REQUIRE(box != items.end());
    screen.click(box->centre());
    screen.type("grade contrast");
    REQUIRE(screen.clickItem("Picker", "Contrast"));
    CHECK(window.chosen == "post/grade/contrast");
    CHECK(screen.centreOf("Picker", "Bloom").x < 0.0f);
}

namespace {

fs::path lookProject() {
    const char* named = std::getenv("AVGEN_LOOK_PROJECT");
    return named != nullptr ? fs::path(named) : fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "landscape" / "glowmere-valley-2-multicam.json";
}

// Clicks what the panel shows, when it shows it.
void clickIfShown(Screen& screen, const std::string& label) {
    if (screen.shows(label)) {
        screen.click(screen.centreOf(kInspector, label));
        screen.frames(20);
    }
}

} // namespace

TEST_CASE("Inspector: pictures of the panel in use", "[.inspector-look]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(dir != nullptr);
    const fs::path out(dir);
    for (const bool light : {false, true}) {
        Rig rig(lookProject());
        Screen screen(rig, 1600.0f, {}, light ? app::AppearanceTheme::Light : app::AppearanceTheme::Dark);
        REQUIRE(ready(rig, screen));
        screen.frames(60);
        const std::string theme = light ? "light" : "dark";
        const auto save = [&](const std::string& name) { screen.savePanel(out / (name + "-" + theme + ".png")); };
        save("01-nothing-selected");
        clickIfShown(screen, "Post-processing");
        clickIfShown(screen, "Bloom");
        clickIfShown(screen, "Grade");
        save("02-post-open");
        const ImGuiWindow* w = ImGui::FindWindowByName(kInspector);
        screen.wheel(ImVec2(w->Pos.x + 60.0f, w->Pos.y + w->Size.y * 0.6f), -6.0f);
        screen.frames(20);
        save("03-scrolled");
        screen.wheel(ImVec2(w->Pos.x + 60.0f, w->Pos.y + w->Size.y * 0.6f), 60.0f);
        searchFor(screen, "fog");
        screen.frames(30);
        save("04-search-fog");
        screen.key(ImGuiKey_Escape);
        rig.store.select({ui::SelectionRef{ui::SelectionRef::Kind::Node, rig.inspect->model().tree().node(0).name}});
        screen.frames(60);
        save("05-object-selected");
        ui::selectWorld(rig.store, ui::WorldSelection{ui::WorldSelection::Kind::Camera, ""});
        screen.frames(60);
        save("06-camera-selected");
        ui::selectWorld(rig.store, ui::WorldSelection{ui::WorldSelection::Kind::Environment, ""});
        screen.frames(60);
        save("07-environment-selected");
        const ImVec2 middle(w->Pos.x + 60.0f, w->Pos.y + w->Size.y * 0.6f);
        screen.wheel(middle, -300.0f);
        screen.frames(20);
        clickIfShown(screen, "All values");
        clickIfShown(screen, "Objects");
        screen.wheel(middle, -8.0f);
        screen.frames(20);
        save("08-all-values-under-a-selection");
    }
    Rig rig(lookProject());
    Screen screen(rig, 760.0f, {}, app::AppearanceTheme::Dark);
    REQUIRE(ready(rig, screen));
    clickIfShown(screen, "Post-processing");
    clickIfShown(screen, "Bloom");
    screen.frames(30);
    screen.savePanel(out / "09-narrow-dark.png");

    // The picker, and the World panel's rows.
    PickerWindow window;
    window.chosen = "post/bloom/threshold";
    screen.also = [&] {
        window.draw(rig.engine);
        ImGui::SetNextWindowPos(ImVec2(0.0f, 100.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(300.0f, 400.0f), ImGuiCond_Always);
        if (ImGui::Begin("Rows", nullptr, ImGuiWindowFlags_NoDocking)) {
            for (const char* path : {"post/bloom/enabled", "post/bloom/intensity", "post/bloom/levels", "post/grade/lift", "scene/fogColor"}) {
                if (params::IParameter* p = rig.engine.params().find(path)) {
                    ImGui::PushID(path);
                    (void)ui::drawParameterValue(rig.engine, *p);
                    ImGui::PopID();
                }
            }
        }
        ImGui::End();
    };
    screen.frames(5);
    REQUIRE(screen.clickItem("Picker", "Post-processing"));
    REQUIRE(screen.clickItem("Picker", "Bloom"));
    screen.savePanel(out / "10-picker-dark.png", "Picker");
    screen.savePanel(out / "11-world-rows-dark.png", "Rows");
}

TEST_CASE("Inspector: what a frame of the panel costs", "[.inspector-cost]") {
    Rig rig(lookProject());
    Screen screen(rig);
    REQUIRE(ready(rig, screen));
    screen.frames(120);
    const auto measure = [&](const char* what) {
        std::vector<double> ms;
        for (int i = 0; i < 400; ++i) {
            screen.frame();
            ms.push_back(screen.lastFrameMs);
        }
        std::sort(ms.begin(), ms.end());
        std::printf("inspector-cost: %-28s median %.3f ms, p99 %.3f ms, %zu rows drawn\n", what, ms[ms.size() / 2],
                    ms[ms.size() * 99 / 100], rig.editor->rowsDrawn());
    };
    std::printf("inspector-cost: %zu parameters\n", rig.engine.params().ordered().size());
    measure("closed");
    clickIfShown(screen, "Objects");
    clickIfShown(screen, "Post-processing");
    clickIfShown(screen, "Bloom");
    measure("objects and post open");
    searchFor(screen, "a");
    screen.frames(30);
    measure("a search matching nearly all");
}
