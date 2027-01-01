// The Edit inspector's Effects section (ADR-2462; plan Phase E, E-14): the effect stack of what is selected.
//
// What decides the stack and the edits is ui/edit/effects_logic.*; this file draws it. A value on an effect is a
// property row (`fx/<id>/<leaf>`: the kit's gesture, one history entry, the live-show refusal), and add, remove and
// reorder are one `document.patch {project}` of the `effects` block each. The pointer table's `/effects` lands here.

#include "ui/effects_panel_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/inspect_editor.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

void InspectEditor::applyEffectPatch(const edit::EffectPatch& patch) {
    if (!patch.error.empty()) {
        effectNote_.set(patch.error, false, now_);
        return;
    }
    const session::Gate gate = edit::wrappedGate(store_->availability, tool::document_patch);
    const edit::EditOutcome out = documentEditor_.patch(gate, patch.label, patch.ops, patch.id.empty() ? std::vector<std::string>{} : std::vector<std::string>{patch.id});
    effectNote_.set(out.ok ? patch.label + ". Cmd+Z takes it back." : out.say, out.ok, now_);
}

// ADR-3176: an effect's name rows (a placed volume's grids). A name is not a parameter, so it is not a property row: it is a
// picker over what the scene has, and a pick is one `document.patch` of the effects block like any structural edit.
void InspectEditor::drawEffectTextRows(const world::EffectInstance& effect, kit::PropertyRowEnv& env,
                                       const session::Gate& gate) {
    const std::vector<edit::EffectTextRow> rows = edit::effectTextRows(effect);
    if (rows.empty()) {
        return;
    }
    session::ReadCache& cache = inspect_->model().cache();
    const session::ReadCache::Read scene = cache.read(tool::document_get, json{{"document", "scene"}}, session::Refetch::OnProject);
    const session::ReadCache::Read project = cache.read(tool::document_get, json{{"document", "project"}}, session::Refetch::OnProject);
    const auto content = [](const session::ReadCache::Read& r) -> const json* {
        if (r.value == nullptr) {
            return nullptr;
        }
        const auto c = r.value->find("content");
        return c == r.value->end() ? nullptr : &*c;
    };
    const std::vector<std::string> names = edit::gridFieldNames(content(scene), content(project));
    const kit::Metrics& m = kit::metrics();
    const kit::RowColumns c = kit::rowColumns(env.width);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(m.framePadX, (m.valueRowHeight - ImGui::GetFontSize()) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.valueRowGap));
    for (const edit::EffectTextRow& row : rows) {
        ImGui::PushID(row.leaf.c_str());
        const float x = env.left + rowX(2);
        ImGui::SetCursorPosX(x);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(row.label.c_str());
        if (ImGui::IsItemHovered() && !row.tip.empty()) {
            ImGui::SetTooltip("%s", row.tip.c_str());
        }
        const float control = c.stacked ? x : env.left + c.controlX;
        if (!c.stacked) {
            ImGui::SameLine();
        }
        ImGui::SetCursorPosX(control);
        const bool known = row.value.empty() || std::find(names.begin(), names.end(), row.value) != names.end();
        const std::string shown = row.value.empty() ? std::string("(none)")
                                  : known            ? row.value
                                                     : row.value + "  (not a grid in this scene)";
        ImGui::SetNextItemWidth(env.left + c.controlEnd - control);
        ImGui::BeginDisabled(!gate.enabled());
        if (kit::beginCombo("##grid", shown.c_str())) {
            if (ImGui::Selectable("(none)", row.value.empty()) && !row.value.empty()) {
                applyEffectPatch(edit::setEffectTextPatch(effects_, effect.id, row.leaf, std::string()));
            }
            for (const std::string& name : names) {
                if (ImGui::Selectable(name.c_str(), name == row.value) && name != row.value) {
                    applyEffectPatch(edit::setEffectTextPatch(effects_, effect.id, row.leaf, name));
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!known) {
            ImGui::SetCursorPosX(x);
            kit::muted("That name is not a grid field of this scene, so the volume draws nothing for it.");
        }
        ImGui::PopID();
    }
    ImGui::PopStyleVar(2);
}

// One effect: its heading with its switch, and open, its values and what can be done with it.
void InspectEditor::drawEffect(const edit::EffectEntry& entry, kit::PropertyRowEnv& env, const session::Gate& gate) {
    const auto at = std::find_if(effects_.list.begin(), effects_.list.end(), [&](const auto& e) { return e.id == entry.id; });
    if (at == effects_.list.end()) {
        return;
    }
    ImGui::PushID(entry.id.c_str());
    std::vector<edit::TreeLine> lines(1);
    lines[0].kind = edit::TreeLine::Kind::Heading;
    lines[0].depth = 1;
    lines[0].key = "effect/" + entry.id;
    lines[0].title = entry.name == entry.kind ? entry.name : entry.name + " (" + entry.kind + ")";
    lines[0].open = openNow(lines[0].key, false);
    std::vector<edit::TreeLine> values;
    for (const edit::EffectRow& r : edit::effectRows(*at)) {
        if (r.path.ends_with("/enabled")) {
            lines[0].gate = r.path;
            continue;
        }
        edit::TreeLine& l = values.emplace_back();
        l.depth = 2;
        l.row.path = r.path;
        l.row.label = r.label;
        l.gatedBy = lines[0].gate;
    }
    drawLines(lines, env);
    if (lines[0].open) {
        // What it draws comes first: a volume with no grid named draws nothing, so the name is the row to see.
        drawEffectTextRows(*at, env, gate);
        drawLines(values, env);
        const auto within = [&](bool can, const char* why) {
            return !gate.enabled() || can ? gate : session::Gate{session::GateState::Disabled, why, {}};
        };
        ImGui::SetCursorPosX(env.left + rowX(2));
        if (kit::gatedButton("Move up", within(entry.canMoveUp, "Already at the top"))) {
            applyEffectPatch(edit::moveEffectPatch(effects_, entry.id, -1));
        }
        ImGui::SameLine();
        if (kit::gatedButton("Move down", within(entry.canMoveDown, "Already at the bottom"))) {
            applyEffectPatch(edit::moveEffectPatch(effects_, entry.id, +1));
        }
        ImGui::SameLine();
        if (kit::gatedButton("Remove", gate)) {
            applyEffectPatch(edit::removeEffectPatch(effects_, entry.id));
        }
        kit::gap(kit::Gap::Group);
    }
    ImGui::PopID();
}

void InspectEditor::drawEffectsSection(const edit::Owner& subject, kit::PropertyRowEnv& env) {
    const std::optional<world::EffectOwner> owner = edit::effectOwnerOf(subject);
    if (!owner) {
        return;
    }
    session::ReadCache& cache = inspect_->model().cache();
    const session::ReadCache::Read read = cache.read(tool::document_get, json{{"document", "project"}}, session::Refetch::OnProject);
    effects_ = effectsParsed_.get(read, cache.key(), [](const json& r) {
        const auto c = r.find("content");
        return c == r.end() ? edit::EffectsParsed{} : edit::parseEffects(*c);
    });
    const bool known = effectsParsed_.has() && read.value != nullptr;

    ImGui::PushID("effects");
    // Open while the owner has any (what is on it is what a person came to see); an empty stack is one closed line.
    const std::vector<edit::EffectEntry> stack = known ? edit::stackOf(effects_, *owner) : std::vector<edit::EffectEntry>{};
    if (drawHeading("Effects", "section/effects", stack.size(), env, !stack.empty())) {
        const float inner = env.left + rowX(1);
        if (!known) {
            ImGui::SetCursorPosX(inner);
            kit::muted("Reading the project...");
        } else {
            const session::Gate gate = edit::wrappedGate(store_->availability, tool::document_patch);
            for (const edit::EffectEntry& entry : stack) {
                drawEffect(entry, env, gate);
            }
            ImGui::SetCursorPosX(inner);
            if (kit::gatedButton("Add Effect...", gate)) {
                ImGui::OpenPopup("##addeffect");
            }
            if (const kit::MenuLook look; ImGui::BeginPopup("##addeffect")) {
                for (const ui::AddEffectGroup& group : ui::addEffectMenu(owner->kind)) {
                    if (ImGui::BeginMenu(group.name)) {
                        for (const ui::AddEffectEntry& entry : group.entries) {
                            if (ImGui::MenuItem(entry.label)) {
                                applyEffectPatch(edit::addEffectPatch(effects_, *owner, entry.kind));
                            }
                            if (ImGui::IsItemHovered() && entry.tip[0] != 0) {
                                ImGui::SetTooltip("%s", entry.tip);
                            }
                        }
                        ImGui::EndMenu();
                    }
                }
                ImGui::EndPopup();
            }
        }
        if (const std::string* say = effectNote_.live(now_)) {
            ImGui::SetCursorPosX(inner);
            ImGui::PushStyleColor(ImGuiCol_Text, effectNote_.good ? palette().success : palette().warning);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(say->c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
    }
    ImGui::PopID();
}

} // namespace avgen::ui::workspace
