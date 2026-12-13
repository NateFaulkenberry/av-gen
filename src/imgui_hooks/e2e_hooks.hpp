#pragma once

// ADR-2690: Dear ImGui's test-engine hook points, forwarded. This file pair is compiled INTO the imgui
// library (cmake/Dependencies.cmake; src/imgui_hooks is outside every glob on purpose), so every target that links imgui has the four functions IMGUI_ENABLE_TEST_ENGINE
// asks for; they forward to whatever the Studio E2E suite installed (ui/e2e/item_registry.cpp), and do nothing when it
// installed nothing. The hooks are only called while GImGui->TestEngineHookItems is true.

#include <imgui.h>
#include <imgui_internal.h>

struct AvgenE2eHooks {
    void (*itemAdd)(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) = nullptr;
    void (*itemInfo)(ImGuiContext*, ImGuiID, const char*, ImGuiItemStatusFlags) = nullptr;
    const char* (*debugLabel)(ImGuiContext*, ImGuiID) = nullptr;
};
AvgenE2eHooks& avgenE2eHooks();
