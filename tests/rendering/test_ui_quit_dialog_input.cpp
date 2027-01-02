// ADR-3455: quitting while a render runs asks one short question, saved or not, and the main button keeps rendering.
// Real pointer and keys on the real dialog over the real close gate. AVGEN_LOOK_DIR writes its pictures ("[.look]").

#include "ui/kit/fonts.hpp"
#include "ui/unsaved_changes.hpp"
#include "ui_picture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;
using ui::CloseIntent;
using ui::RenderWork;
using State = ui::UnsavedChangesGate::State;

namespace {

struct Quit {
    ui::UnsavedChangesGate gate;
    ImGuiContext* imgui = nullptr;
    testui::Picture picture;
    std::string words;
    ImVec2 min, max; // the dialog's box

    explicit Quit(const char* look = nullptr) {
        imgui = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(900.0f, 560.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        if (look != nullptr) {
            picture.open(std::string(look) == "light");
        }
    }
    ~Quit() {
        picture.close();
        ImGui::DestroyContext(imgui);
    }
    Quit(const Quit&) = delete;
    Quit& operator=(const Quit&) = delete;

    void frame() {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        picture.newFrame();
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        bool answered = false;
        const ui::UnsavedAnswer answer = ui::drawUnsavedChangesModal(gate, "Night garden", &answered);
        words = ImGui::GetCurrentContext()->LogBuffer.c_str();
        ImGui::LogFinish();
        if (answered) {
            gate.answer(answer);
        }
        if (const ImGuiWindow* w = ImGui::FindWindowByName("Unsaved changes##avgen")) {
            min = w->Pos;
            max = ImVec2(w->Pos.x + w->Size.x, w->Pos.y + w->Size.y);
        }
        ImGui::Render();
        if (picture.isOpen()) {
            picture.draw();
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
    void move(ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frames(2);
    }
    void click(ImVec2 at) {
        move(at);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frames(2);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(2);
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frames(2);
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(2);
    }
    void closeMark() { click(ImVec2(max.x - 27.0f, min.y + 29.0f)); }
    // The buttons of the bottom row, left to right: where the pointer finds something to press.
    std::vector<ImVec2> buttons() {
        std::vector<ImVec2> out;
        ImGuiID last = 0;
        float from = 0.0f;
        const float y = max.y - 30.0f;
        for (float x = min.x; x <= max.x; x += 3.0f) {
            move(ImVec2(x, y));
            const ImGuiID id = ImGui::GetCurrentContext()->HoveredId;
            if (id != last) {
                if (last != 0) {
                    out.emplace_back((from + x - 3.0f) * 0.5f, y);
                }
                from = x;
                last = id;
            }
        }
        return out;
    }
    [[nodiscard]] bool says(const char* text) const { return words.find(text) != std::string::npos; }
    void ask(bool dirty, RenderWork renders = {}) {
        gate.reset();
        CHECK_FALSE(gate.requestClose(CloseIntent::Quit, dirty, {}, renders));
        frames(4);
        REQUIRE(gate.state() == State::Prompting);
    }
};

} // namespace

TEST_CASE("Quit: the unsaved question is the shared pop-up", "[ui][quit][real-input]") {
    Quit q;
    q.ask(true);
    INFO(q.words);
    CHECK(q.says("Save changes?"));
    CHECK(q.says("has changes that are not saved."));
    q.closeMark();
    CHECK(q.gate.state() == State::Idle);
    q.ask(true);
    const std::vector<ImVec2> at = q.buttons();
    REQUIRE(at.size() == 3);
    CHECK(at[1].x - at[0].x > at[2].x - at[1].x + 30.0f); // Don't save stands apart, at the left
    q.click(at[0]);
    CHECK(q.gate.state() == State::Ready);
    q.ask(true);
    q.key(ImGuiKey_Enter);
    CHECK(q.gate.state() == State::AwaitingSave);
}

TEST_CASE("Quit: a render under way is asked about, and the main button keeps rendering", "[ui][quit][real-input]") {
    Quit q;
    q.ask(false, {1, 0});
    INFO(q.words);
    CHECK(q.says("Quit while rendering?"));
    CHECK(q.says("1 render is running"));
    CHECK(q.says("Keep rendering"));
    CHECK_FALSE(q.says("not saved"));
    CHECK_FALSE(q.says("Save"));

    q.key(ImGuiKey_Enter);
    CHECK(q.gate.state() == State::Idle);
    q.ask(false, {1, 0});
    q.key(ImGuiKey_Escape);
    CHECK(q.gate.state() == State::Idle);
    q.ask(false, {1, 0});
    q.closeMark();
    CHECK(q.gate.state() == State::Idle);

    q.ask(false, {1, 0});
    const std::vector<ImVec2> at = q.buttons();
    REQUIRE(at.size() == 2);
    q.click(at[1]);
    CHECK(q.gate.state() == State::Idle);
    q.ask(false, {1, 0});
    q.click(at[0]);
    CHECK(q.gate.state() == State::Ready);
    CHECK(q.gate.takeReady());
}

TEST_CASE("Quit: rendering and unsaved work are one question", "[ui][quit][real-input]") {
    Quit q;
    q.ask(true, {1, 2});
    INFO(q.words);
    CHECK(q.says("1 render is running, 2 waiting"));
    CHECK(q.says("has changes that are not saved."));
    CHECK(q.says("Keep rendering"));
    const std::vector<ImVec2> at = q.buttons();
    REQUIRE(at.size() == 3);
    q.click(at[0]); // Quit without saving
    CHECK(q.gate.state() == State::Ready);
    q.ask(true, {1, 2});
    q.click(at[1]); // Save and quit
    CHECK(q.gate.state() == State::AwaitingSave);
    q.ask(true, {1, 2});
    q.click(at[2]);
    CHECK(q.gate.state() == State::Idle);
    q.ask(true, {1, 2});
    q.key(ImGuiKey_Enter); // the main button, never the one that loses work
    CHECK(q.gate.state() == State::Idle);
}

TEST_CASE("Quit: a render that ends while the question is up is no longer called running", "[ui][quit][real-input]") {
    Quit q;
    q.ask(false, {1, 0});
    q.gate.setRenders({});
    q.frames(4);
    INFO(q.words);
    CHECK(q.says("Rendering has finished"));
    CHECK_FALSE(q.says("is running"));
    q.key(ImGuiKey_Escape);
    CHECK(q.gate.state() == State::Idle);
}

TEST_CASE("Quit dialog: pictures", "[ui][quit][.look]") {
    const char* to = std::getenv("AVGEN_LOOK_DIR");
    if (to == nullptr) {
        SKIP("AVGEN_LOOK_DIR is not set");
    }
    for (const char* theme : {"dark", "light"}) {
        Quit q(theme);
        q.ask(false, {1, 0});
        q.frames(20);
        q.picture.save(std::filesystem::path(to) / (std::string("quit-rendering-") + theme + ".png"));
        q.ask(true, {1, 2});
        q.frames(20);
        q.picture.save(std::filesystem::path(to) / (std::string("quit-rendering-unsaved-") + theme + ".png"));
    }
}
