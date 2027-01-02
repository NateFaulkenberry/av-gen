#include "ui/kit/tree_state.hpp"

#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::ui::kit {

bool TreeState::open(std::string_view key, bool byDefault) const {
    const auto it = said_.find(key);
    return it == said_.end() ? byDefault : it->second;
}

void TreeState::set(const std::string& key, bool open) {
    said_[key] = open;
    ++revision_;
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::MarkIniSettingsDirty();
    }
}

void TreeState::forget(std::string_view prefix) {
    std::erase_if(said_, [&](const auto& e) { return std::string_view(e.first).starts_with(prefix); });
    ++revision_;
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::MarkIniSettingsDirty();
    }
}

bool TreeState::anyOpen(std::string_view prefix) const {
    for (auto it = said_.lower_bound(prefix); it != said_.end() && std::string_view(it->first).starts_with(prefix); ++it) {
        if (it->second) {
            return true;
        }
    }
    return false;
}

void TreeState::readLine(std::string_view line) {
    if (line.size() > 2 && (line[0] == '0' || line[0] == '1') && line[1] == ' ') {
        said_[std::string(line.substr(2))] = line[0] == '1';
        ++revision_;
    }
}

void TreeState::write(const std::function<void(const std::string&)>& out) const {
    for (const auto& [key, open] : said_) {
        if (key.find('\n') == std::string::npos) {
            out((open ? "1 " : "0 ") + key);
        }
    }
}

void TreeState::clear() {
    said_.clear();
    ++revision_;
}

TreeState& treeState() {
    static TreeState state;
    return state;
}

void keepTreeStateInLayout() {
    constexpr const char* kType = "AvgenOpen";
    if (ImGui::FindSettingsHandler(kType) != nullptr) {
        return;
    }
    ImGuiSettingsHandler h;
    h.TypeName = kType;
    h.TypeHash = ImHashStr(kType);
    h.ReadInitFn = [](ImGuiContext*, ImGuiSettingsHandler*) { treeState().clear(); };
    h.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char*) -> void* { return &treeState(); };
    h.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) { treeState().readLine(line); };
    h.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        buf->appendf("[%s][Headings]\n", handler->TypeName);
        treeState().write([&](const std::string& line) { buf->appendf("%s\n", line.c_str()); });
        buf->append("\n");
    };
    ImGui::AddSettingsHandler(&h);
}

} // namespace avgen::ui::kit
