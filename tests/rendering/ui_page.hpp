#pragma once

// A page of Studio drawn by Dear ImGui with no window and no device, its controls found by the words on them
// (ui/e2e/item_registry.hpp) and then pointed at, pressed and typed into. `look.open()` draws it into pictures instead.

#include "rendering/imgui_errors.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <implot.h>

#include <functional>
#include <string>

namespace testui {

class Page {
public:
    std::function<void()> body; // everything of one frame, its windows included
    Picture look;
    std::string text; // the words of the last frame

    explicit Page(ImVec2 size) {
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        plots_ = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = size;
        io.IniFilename = nullptr;
        io.ConfigInputTrickleEventQueue = false;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &text;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) += words;
        };
        avgen::ui::applyTheme(avgen::app::AppearanceTheme::Dark);
        REQUIRE(avgen::ui::kit::loadFonts());
        avgen::ui::e2e::ItemRegistry::get().enable(true);
    }
    ~Page() {
        avgen::ui::e2e::ItemRegistry::get().enable(false);
        look.close();
        ImPlot::DestroyContext(plots_);
        ImGui::DestroyContext(ctx_);
    }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        text.clear();
        if (!look.isOpen()) {
            ImGui::LogToClipboard();
        }
        body();
        ImGui::Render();
        if (look.isOpen()) {
            look.draw();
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
    [[nodiscard]] bool shows(const std::string& words) const { return text.find(words) != std::string::npos; }

    // The nth control whose label, its id included, contains `label`, or is it when `whole`; null when none is in sight.
    [[nodiscard]] const avgen::ui::e2e::Item* find(const std::string& label, int index = 0, bool inSight = true, bool whole = false) const {
        avgen::ui::e2e::Query q;
        q.label = label;
        q.fullLabel = true;
        q.exact = whole;
        q.index = index;
        q.reachableOnly = inSight;
        return avgen::ui::e2e::ItemRegistry::get().find(q);
    }
    // The controls that run over the left or right edge of what holds them, as lines; empty when every one is whole.
    [[nodiscard]] std::string cut() const {
        std::string out;
        for (const avgen::ui::e2e::Item& item : avgen::ui::e2e::ItemRegistry::get().items()) {
            if (item.labelled && item.reachable() && (item.rect.x1 > item.clip.x1 + 1.0f || item.rect.x0 < item.clip.x0 - 1.0f)) {
                out += item.window + " > " + item.label + "\n";
            }
        }
        return out;
    }
    void move(ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frames(2);
    }
    void mouse(bool down) {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        frames(2);
    }
    void click(ImVec2 at) {
        move(at);
        mouse(true);
        mouse(false);
        frames(2); // a field that takes the keyboard does so a frame or two later
    }
    // A field's id is part of the ids of the buttons beside it.
    void clickField(const std::string& id) { press(id, find(id, 0, true, true)); }
    void click(const std::string& label, int index = 0) { press(label, find(label, index)); }
    void press(const std::string& label, const avgen::ui::e2e::Item* item) {
        INFO("looking for " << label << " among " << avgen::ui::e2e::ItemRegistry::get().near("", 80));
        REQUIRE(item != nullptr);
        click(item->centre());
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frames(2);
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(2);
    }
    void type(const char* words) {
        ImGui::GetIO().AddInputCharactersUTF8(words);
        frames(2);
    }

private:
    ImGuiContext* ctx_ = nullptr;
    ImPlotContext* plots_ = nullptr;
};

} // namespace testui
