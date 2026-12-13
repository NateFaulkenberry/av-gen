#include "e2e_hooks.hpp"

AvgenE2eHooks& avgenE2eHooks() {
    static AvgenE2eHooks hooks;
    return hooks;
}

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item_data) {
    if (avgenE2eHooks().itemAdd != nullptr) {
        avgenE2eHooks().itemAdd(ctx, id, bb, item_data);
    }
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    if (avgenE2eHooks().itemInfo != nullptr) {
        avgenE2eHooks().itemInfo(ctx, id, label, flags);
    }
}

void ImGuiTestEngineHook_Log(ImGuiContext* /*ctx*/, const char* /*fmt*/, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext* ctx, ImGuiID id) {
    return avgenE2eHooks().debugLabel != nullptr ? avgenE2eHooks().debugLabel(ctx, id) : nullptr;
}
