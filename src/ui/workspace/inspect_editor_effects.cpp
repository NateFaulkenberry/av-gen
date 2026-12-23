// The Edit inspector's Effects section (ADR-2462; plan Phase E, E-14): the effect stack of what is selected.
//
// What decides the stack and the edits is ui/edit/effects_logic.*; this file draws it. A value on an effect is a
// property row (`fx/<id>/<leaf>`: the kit's gesture, one history entry, the live-show refusal), and add, remove and
// reorder are one `document.patch {project}` of the `effects` block each. The pointer table's `/effects` lands here.

#include "ui/effects_panel_logic.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/inspect_editor.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cfloat>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

} // namespace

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
    for (const edit::EffectTextRow& row : rows) {
        ImGui::PushID(row.leaf.c_str());
        const float rowStart = ImGui::GetCursorPosX();
        const float rowWidth = ImGui::GetContentRegionAvail().x;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(row.label.c_str());
        if (ImGui::IsItemHovered() && !row.tip.empty()) {
            ImGui::SetTooltip("%s", row.tip.c_str());
        }
        // The label column the property rows use: `labelWidth`, or 38% of the width when it is 0.
        ImGui::SameLine(rowStart + (env.labelWidth > 0.0f ? env.labelWidth : 0.38f * rowWidth));
        const bool known = row.value.empty() || std::find(names.begin(), names.end(), row.value) != names.end();
        const std::string shown = row.value.empty() ? std::string("(none)")
                                  : known            ? row.value
                                                     : row.value + "  (not a grid in this scene)";
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::BeginDisabled(!gate.enabled());
        if (ImGui::BeginCombo("##grid", shown.c_str())) {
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
            muted("That name is not a grid field of this scene, so the volume draws nothing for it.");
        }
        ImGui::PopID();
    }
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
    // Open the first time the owner has any (what is selected is the stack's, so a person sees what is already on it);
    // an empty stack is one closed line, so the values below it stay in view.
    const std::size_t count = known ? edit::stackOf(effects_, *owner).size() : 0;
    if (count > 0) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    }
    const std::string title = known ? fmt::format("Effects ({})###effects", count) : std::string("Effects###effects");
    if (ImGui::CollapsingHeader(title.c_str())) {
        muted(fmt::format("The effects on {}, drawn top first. Their values are the same ones the Modulation tab can route to.",
                          edit::ownerPhrase(*owner)));
        if (!known) {
            muted("Reading the project...");
        } else {
            const session::Gate gate = edit::wrappedGate(store_->availability, tool::document_patch);
            const std::vector<edit::EffectEntry> stack = edit::stackOf(effects_, *owner);
            if (stack.empty()) {
                muted("No effects here yet. Add one below.");
            }
            for (const edit::EffectEntry& entry : stack) {
                const world::EffectInstance* effect = nullptr;
                for (const world::EffectInstance& e : effects_.list) {
                    if (e.id == entry.id) {
                        effect = &e;
                    }
                }
                ImGui::PushID(entry.id.c_str());
                const std::string head = fmt::format("{}  ({}){}###fx", entry.name, entry.kind, entry.enabled ? "" : "  off");
                const bool open = ImGui::TreeNodeEx(head.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
                ImGui::SameLine();
                const session::Gate up = !gate.enabled() ? gate : entry.canMoveUp ? gate : session::Gate{session::GateState::Disabled, "Already at the top", {}};
                const session::Gate down = !gate.enabled() ? gate : entry.canMoveDown ? gate : session::Gate{session::GateState::Disabled, "Already at the bottom", {}};
                if (kit::gatedButton("Up", up)) {
                    applyEffectPatch(edit::moveEffectPatch(effects_, entry.id, -1));
                }
                ImGui::SameLine();
                if (kit::gatedButton("Down", down)) {
                    applyEffectPatch(edit::moveEffectPatch(effects_, entry.id, +1));
                }
                ImGui::SameLine();
                if (kit::gatedButton("Remove", gate)) {
                    applyEffectPatch(edit::removeEffectPatch(effects_, entry.id));
                }
                if (open) {
                    if (effect != nullptr) {
                        float widest = 0.0f;
                        const std::vector<edit::EffectRow> rows = edit::effectRows(*effect);
                        for (const edit::EffectRow& r : rows) {
                            widest = std::max(widest, ImGui::CalcTextSize(r.label.c_str()).x);
                        }
                        const float saved = env.labelWidth;
                        env.labelWidth = widest + 2.0f * kit::metrics().itemSpacingX + ImGui::GetStyle().IndentSpacing;
                        // What it draws comes first: a volume with no grid named draws nothing, so the name is the row to see.
                        drawEffectTextRows(*effect, env, gate);
                        for (const edit::EffectRow& r : rows) {
                            edit::RowSpec spec;
                            spec.path = r.path;
                            spec.label = r.label;
                            drawRowSpec(spec, env);
                        }
                        env.labelWidth = saved;
                    }
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }
            if (kit::gatedButton("Add Effect...", gate)) {
                ImGui::OpenPopup("##addeffect");
            }
            if (ImGui::BeginPopup("##addeffect")) {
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
            if (!gate.enabled()) {
                muted(gate.reason + (gate.retry.empty() ? std::string{} : " (" + gate.retry + ")"));
            }
        }
        if (const std::string* say = effectNote_.live(now_)) {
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
