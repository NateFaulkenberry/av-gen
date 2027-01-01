#include "ui/e2e/item_registry.hpp"

#include "imgui_hooks/e2e_hooks.hpp"

#include <algorithm>

namespace avgen::ui::e2e {

ItemRegistry& ItemRegistry::get() {
    static ItemRegistry r;
    return r;
}

void ItemRegistry::enable(bool on) {
    enabled_ = on;
    AvgenE2eHooks& h = avgenE2eHooks();
    h = AvgenE2eHooks{};
    if (on) {
        h.itemAdd = [](ImGuiContext* c, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* d) { get().add(c, id, bb, d); };
        h.itemInfo = [](ImGuiContext* c, ImGuiID id, const char* l, ImGuiItemStatusFlags f) { get().info(c, id, l, f); };
        h.debugLabel = [](ImGuiContext*, ImGuiID id) -> const char* {
            const Item* it = get().findId(id);
            return it != nullptr ? it->label.c_str() : nullptr;
        };
    }
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = on;
    }
}

void ItemRegistry::add(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* data) {
    if (!enabled_ || ctx == nullptr || id == 0) {
        return;
    }
    if (ctx->FrameCount != building_) {
        building_ = ctx->FrameCount;
        current_.clear();
    }
    ImGuiWindow* w = ctx->CurrentWindow;
    // ButtonBehavior re-registers an item its caller did not ItemAdd; the same ID twice in a frame is one item.
    for (auto it = current_.rbegin(); it != current_.rend() && it - current_.rbegin() < 4; ++it) {
        if (it->id == id) {
            return;
        }
    }
    Item item;
    item.id = id;
    const ImRect r = data != nullptr ? data->Rect : bb;
    item.rect = Rect{r.Min.x, r.Min.y, r.Max.x, r.Max.y};
    if (w != nullptr) {
        item.window = w->Name;
        item.windowId = w->ID;
        ImGuiWindow* root = w->RootWindow != nullptr ? w->RootWindow : w;
        item.rootWindow = root->Name;
        item.rootWindowId = root->ID;
        item.clip = Rect{w->ClipRect.Min.x, w->ClipRect.Min.y, w->ClipRect.Max.x, w->ClipRect.Max.y};
    }
    const ImGuiItemFlags flags = data != nullptr ? data->ItemFlags : ctx->CurrentItemFlags;
    item.disabled = (flags & ImGuiItemFlags_Disabled) != 0;
    item.order = static_cast<int>(current_.size());
    current_.push_back(std::move(item));
}

void ItemRegistry::info(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    if (!enabled_ || ctx == nullptr || ctx->FrameCount != building_) {
        return;
    }
    for (auto it = current_.rbegin(); it != current_.rend(); ++it) {
        if (it->id != id) {
            continue;
        }
        it->labelled = true;
        it->label = label != nullptr ? label : "";
        it->checkable = (flags & ImGuiItemStatusFlags_Checkable) != 0;
        it->checked = (flags & ImGuiItemStatusFlags_Checked) != 0;
        it->openable = (flags & ImGuiItemStatusFlags_Openable) != 0;
        it->opened = (flags & ImGuiItemStatusFlags_Opened) != 0;
        it->inputable = (flags & ImGuiItemStatusFlags_Inputable) != 0;
        return;
    }
}

std::vector<const Item*> ItemRegistry::findAll(const Query& q) const {
    std::vector<const Item*> out;
    const LabelQuery lq{q.label, q.exact, q.fullLabel};
    for (const Item& it : current_) {
        if (!windowMatches(it.window, it.rootWindow, q.window)) {
            continue;
        }
        if (!labelMatches(it.label, lq)) {
            // A widget that reports no label to the hooks (BeginCombo, in this Dear ImGui) is still found by its whole
            // id string when it was submitted straight into its window, outside any PushID: its id is that string
            // hashed with the window's id.
            const bool byHash = !it.labelled && q.fullLabel && q.exact && !q.label.empty() &&
                                ImHashStr(q.label.c_str(), 0, it.windowId) == it.id;
            if (!byHash) {
                continue;
            }
        }
        if (q.reachableOnly && !it.reachable()) {
            continue;
        }
        out.push_back(&it);
    }
    // A window is an item too, under its title: a dialog called "Go live" comes after its button of that name.
    std::stable_partition(out.begin(), out.end(), [](const Item* it) { return it->id != it->windowId; });
    return out;
}

const Item* ItemRegistry::find(const Query& q) const {
    const std::vector<const Item*> all = findAll(q);
    return q.index >= 0 && static_cast<std::size_t>(q.index) < all.size() ? all[static_cast<std::size_t>(q.index)] : nullptr;
}

const Item* ItemRegistry::findId(ImGuiID id) const {
    for (const Item& it : current_) {
        if (it.id == id) {
            return &it;
        }
    }
    return nullptr;
}

std::string ItemRegistry::near(const std::string& window, std::size_t max) const {
    std::string out;
    std::size_t n = 0;
    for (const Item& it : current_) {
        if (!it.labelled || !windowMatches(it.window, it.rootWindow, window)) {
            continue;
        }
        const std::string s = it.shown();
        if (s.empty()) {
            continue;
        }
        out += (out.empty() ? "" : ", ") + ("\"" + s + "\"");
        if (++n >= max) {
            out += ", ...";
            break;
        }
    }
    return out.empty() ? "(nothing labelled)" : out;
}

} // namespace avgen::ui::e2e
