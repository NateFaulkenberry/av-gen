#pragma once

// Dear ImGui repairs a Begin without its End, or a Pop without its Push, and shows the person a red box about it.
// A test that draws with it fails instead.

#include "rendering/imgui_errors.hpp"
#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

namespace testui {

// Call once, straight after `ImGui::CreateContext()`.
inline void failOnImGuiErrors() {
    ImGui::GetCurrentContext()->ErrorCallback = [](ImGuiContext* ctx, void*, const char* message) {
        FAIL_CHECK("Dear ImGui, in \"" << (ctx->CurrentWindow != nullptr ? ctx->CurrentWindow->Name : "no window") << "\": " << message);
    };
}

} // namespace testui
