#include "ui/param_picker.hpp"

#include "app/engine.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/tree_state.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <vector>

namespace avgen::ui {

void ParamPicker::open(app::Engine& engine) {
    search_[0] = 0;
    std::vector<edit::ParamEntry> entries;
    for (const params::IParameter* p : engine.params().ordered()) {
        if (p->flags().exposed && p->flags().modulatable) {
            entries.push_back({p->path(), p->label()});
        }
    }
    tree_ = edit::ParamTree::build(entries);
}

void ParamPicker::search(const char* hint) {
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##picker-search", hint, search_, sizeof(search_));
}

std::optional<std::string> ParamPicker::tree(app::Engine& engine, const std::string& chosen,
                                             const std::function<std::string(const std::string& path)>& note) {
    std::optional<std::string> picked;
    const kit::Metrics& m = kit::metrics();
    edit::TreeLinesOptions o;
    o.keyPrefix = "pick/";
    o.search = search_;
    o.switchesAsRows = true;
    const bool searching = search_[0] != 0;
    if (!searching) {
        o.isOpen = [](const std::string& key, bool byDefault) { return kit::treeState().open(key, byDefault); };
    }
    const edit::TreeLines all = edit::treeLines(tree_, o);
    if (all.values == 0 && searching) {
        kit::muted("Nothing matches.");
        return picked;
    }
    kit::PropertyRowEnv env;
    env.left = ImGui::GetCursorPosX();
    env.width = ImGui::GetContentRegionAvail().x;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(all.lines.size()), m.valueRowPitch());
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const edit::TreeLine& line = all.lines[static_cast<std::size_t>(i)];
            const float y = ImGui::GetCursorPosY();
            const float indent = static_cast<float>(line.depth) * m.valueIndent;
            ImGui::SetCursorPosX(env.left + indent);
            if (line.kind == edit::TreeLine::Kind::Heading) {
                kit::HeadingSpec h;
                h.id = line.key.c_str();
                h.title = line.title;
                h.open = line.open;
                h.strong = line.depth == 0;
                h.count = line.count;
                if (kit::propertyHeading(h, env).toggled && !searching) {
                    kit::treeState().set(line.key, !line.open);
                }
            } else {
                ImGui::PushID(line.row.path.c_str());
                ImGui::SetCursorPosX(env.left + indent + ImGui::GetFontSize() + 6.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
                if (ImGui::Selectable((line.row.label + "###value").c_str(), line.row.path == chosen, ImGuiSelectableFlags_None,
                                      ImVec2(0.0f, m.valueRowHeight))) {
                    picked = line.row.path;
                }
                ImGui::PopStyleVar();
                const params::IParameter* p = engine.params().find(line.row.path);
                std::string value = p == nullptr ? std::string{} : kit::formatRowValues({p->baseComponent(0)});
                const std::string said = note ? note(line.row.path) : std::string{};
                if (ImGui::IsItemHovered()) {
                    ui::tooltip("%s%s%s", line.row.path.c_str(), said.empty() ? "" : "\nOnly in ", said.c_str());
                }
                if (!said.empty()) {
                    value = said + "   " + value;
                }
                const ImVec2 a = ImGui::GetItemRectMin();
                const ImVec2 b = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddText(ImVec2(b.x - ImGui::CalcTextSize(value.c_str()).x - m.itemSpacingX,
                                                           a.y + (b.y - a.y - ImGui::GetFontSize()) * 0.5f),
                                                    said.empty() ? palette().textMuted : palette().warning, value.c_str());
                ImGui::PopID();
            }
            ImGui::SetCursorPos(ImVec2(env.left, y + m.valueRowPitch()));
        }
    }
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    return picked;
}

bool ParamPicker::field(const char* id, app::Engine& engine, std::string& path, const char* nothing) {
    bool changed = false;
    const std::string shown = !path.empty() ? path : nothing != nullptr ? std::string(nothing) : std::string("Choose a value");
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f, 240.0f), ImVec2(640.0f, 560.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, path.empty() ? palette().textMuted : palette().text);
    const bool opened = kit::beginCombo(id, shown, ImGuiComboFlags_HeightLargest);
    ImGui::PopStyleColor();
    if (!opened) {
        if (!path.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ui::tooltip("%s", path.c_str());
        }
        return false;
    }
    if (ImGui::IsWindowAppearing()) {
        open(engine);
    }
    search();
    if (nothing != nullptr && ImGui::Selectable(nothing, path.empty())) {
        changed = !path.empty();
        path.clear();
    }
    ImGui::BeginChild("##tree", ImVec2(0.0f, 380.0f));
    const std::optional<std::string> picked = tree(engine, path);
    ImGui::EndChild();
    if (picked) {
        changed = *picked != path;
        path = *picked;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndCombo();
    return changed;
}

} // namespace avgen::ui
