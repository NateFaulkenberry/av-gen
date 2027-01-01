// The Effects section (ADR-702). See effects_panel.hpp for what it is and the two edit paths, and
// effects_panel_logic.hpp for the decisions it draws.
//
// Nothing in this file names an effect type. If a card needs something a type knows, the schema is
// asked; if the schema cannot answer, that is a gap in the registry to report, not a branch to add
// here.

#include "ui/effects_panel.hpp"

#include "app/engine.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "ui/edit_history.hpp"
#include "ui/effects_panel_logic.hpp"
#include "ui/style.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/effect_stack.hpp"
#include "world/effects/field_bus.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui {
namespace {

// The drag-and-drop payload type for reordering a card within its owner's stack.
constexpr const char* kCardPayload = "AVGEN_EFFECT_CARD";

const char* const kGroundGlowNames[] = {"Off", "Subtle", "Strong"};
const char* const kSkyAnchorNames[] = {"A place in the world", "The camera"};
// §68. Index 0 of the Follows combo is always the empty subscription, whatever the scene publishes.
const char* const kNoFieldLabel = "Nothing (still air)";

kit::Tone toneOf(BadgeSeverity s) {
    return s == BadgeSeverity::Ok ? kit::Tone::Good : s == BadgeSeverity::Warning ? kit::Tone::Warning : kit::Tone::Muted;
}

// A few rows that belong together.
void part(const char* name) {
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    kit::strong(name);
}

params::ModRoute* findRoute(params::Modulator& modulator, const std::string& source, const std::string& target) {
    for (params::ModRoute& r : modulator.routes()) {
        if (r.source == source && r.target == target) {
            return &r;
        }
    }
    return nullptr;
}

const char* targetNoun(world::EffectTarget t) {
    switch (t) {
    case world::EffectTarget::World: return "the World";
    case world::EffectTarget::Entity: return "an object";
    case world::EffectTarget::Camera: return "a camera";
    case world::EffectTarget::Light: return "a light";
    }
    return "this";
}

// A queued edit's effect, found again by id inside the list the edit is handed -- never by index,
// because the list the edit sees is a fresh capture, not the one the card was drawn from.
Result<void> withEffect(std::vector<world::EffectInstance>& list, const std::string& id,
                        const std::function<void(world::EffectInstance&)>& edit) {
    const std::size_t at = world::findEffect(list, id);
    if (at == list.size()) {
        return fail("effect '{}' is no longer in this scene", id);
    }
    edit(list[at]);
    return {};
}

} // namespace

// ---- queued structural edits -----------------------------------------------------------------------

void EffectsSection::queue(std::string label, ListEdit edit) {
    // One per frame is all a person can do; a second in the same frame is a double-click that should
    // not become two edits on a list the first one already changed.
    if (pendingEdit_ || pendingAdd_) {
        return;
    }
    pendingLabel_ = std::move(label);
    pendingEdit_ = std::move(edit);
}

void EffectsSection::queueInstance(std::string label, const std::string& id, InstanceEdit edit) {
    queue(std::move(label), [id, edit = std::move(edit)](std::vector<world::EffectInstance>& list) {
        return withEffect(list, id, edit);
    });
}

// ---- parameter undo -------------------------------------------------------------------------------

void EffectsSection::noteParamEdit(app::Engine& engine, const std::string& path, std::vector<float> before,
                                   std::string label) {
    if (paramOpen_ && paramPath_ == path) {
        return; // the same gesture, still going: the record keeps its first `before`
    }
    flushParamEdit(engine);
    paramOpen_ = true;
    paramPath_ = path;
    paramLabel_ = std::move(label);
    paramBefore_ = std::move(before);
}

void EffectsSection::flushParamEdit(app::Engine& engine) {
    if (!paramOpen_) {
        return;
    }
    paramOpen_ = false;
    std::vector<float> after = baseComponents(engine, paramPath_);
    if (history_ == nullptr || after.empty() || after == paramBefore_) {
        return;
    }
    EditCommand command(paramLabel_);
    command.params.push_back(ParamChange{paramPath_, std::move(paramBefore_), std::move(after)});
    history_->push(std::move(command));
}

// ---- the section ----------------------------------------------------------------------------------

void EffectsSection::draw(app::Engine& engine, const world::EffectOwner& owner, EditHistory* history) {
    history_ = history;
    owner_ = &owner;
    if (paramOpen_ && !ImGui::IsAnyItemActive()) {
        flushParamEdit(engine);
    }

    ImGui::PushID("effects");
    ImGui::PushID(static_cast<int>(owner.kind));
    ImGui::PushID(owner.name.c_str());

    kit::strong("Effects");

    const std::vector<world::EffectInstance>& list = authoredEffects(engine);
    const std::vector<std::size_t> stack = world::effectsOf(list, owner);

    // ---- + Add Effect, from the registry ----
    const std::vector<AddEffectGroup> menu = addEffectMenu(owner.kind);
    kit::sameLineRight(kit::buttonSize("Add effect", {.icon = kit::icon::kAdd}).x);
    const session::Gate can = menu.empty() ? session::Gate{session::GateState::Disabled, std::string("No effect can go on ") + targetNoun(owner.kind) + " yet.", {}}
                                           : session::Gate::ok();
    const std::string adds = "Puts a new effect on " + owner.label() + ", after the others";
    if (kit::button("Add effect", {.icon = kit::icon::kAdd, .tooltip = adds.c_str()}, can)) {
        ImGui::OpenPopup("##addeffect");
    }
    {
        if (const kit::MenuLook look; ImGui::BeginPopup("##addeffect")) {
            for (const AddEffectGroup& group : menu) {
                ImGui::SeparatorText(group.name); // a heading in the menu
                for (const AddEffectEntry& entry : group.entries) {
                    if (ImGui::MenuItem(entry.label)) {
                        pendingAdd_ = entry.kind;
                    }
                    if (entry.tip[0] != '\0' && ImGui::IsItemHovered()) {
                        tooltipUnformatted(entry.tip);
                    }
                }
            }
            ImGui::EndPopup();
        }
    }
    if (!status_.empty()) {
        kit::cardNote(kit::Tone::Warning, status_);
    }

    // §68: a subscription naming a field this scene does not publish, said where the artist is.
    {
        std::vector<std::string> names;
        std::vector<world::fields::Subscription> subs;
        for (const std::size_t i : stack) {
            names.push_back(list[i].name);
            subs.push_back(list[i].flow);
        }
        for (const world::fields::DeadSubscription& d : engine.fieldBus().unresolved(names, subs)) {
            kit::cardNote(kit::Tone::Warning, d.subscriber + " follows a field called " + d.field + ", which is not in this scene, so it stays still.");
        }
    }
    // A cut is what a camera-gated effect activates against; a scene with none never fires one.
    // ADR-947: the cut is the director's schedule or, without one, the authored camera track.
    if (engine.effectShots().empty() &&
        std::any_of(stack.begin(), stack.end(), [&](std::size_t i) { return activationNeedsCut(list[i].activation); })) {
        kit::cardNote(kit::Tone::Warning, "No cut goes to a subject, so an effect that waits for one never starts.");
    }

    if (stack.empty()) {
        kit::muted("None");
    }
    for (const std::size_t i : stack) {
        drawCard(engine, list[i]);
    }

    // The World's section also answers "what in this scene is attached to nothing": an effect whose
    // owner was deleted or renamed has no inspector to appear in, so it is listed here, where it can
    // be removed, rather than drawing nothing with nowhere saying so.
    if (owner.isWorld()) {
        bool header = false;
        for (const world::EffectInstance& e : list) {
            if (engine.effectStatus(e.id) != world::EffectStatus::Orphaned) {
                continue;
            }
            if (!header) {
                kit::cardNote(kit::Tone::Warning, "On something that is not in this scene:");
                header = true;
            }
            ImGui::PushID(e.id.c_str());
            const std::string on = std::string(world::effectTargetName(e.owner.kind)) + " " + e.owner.name;
            const kit::RowMark marks[] = {{.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"}};
            if (kit::listRow("orphan", {.name = e.name, .detail = on, .first = true}, marks) == 0) {
                const std::string id = e.id;
                queue("Remove " + e.name, [id](std::vector<world::EffectInstance>& l) -> Result<void> {
                    if (!world::removeEffect(l, id)) {
                        return fail("effect '{}' is no longer in this scene", id);
                    }
                    return {};
                });
            }
            ImGui::PopID();
        }
    }

    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();

    // ---- apply what this frame asked for, once, after everything that held a parameter ----
    if (pendingAdd_ || pendingEdit_) {
        flushParamEdit(engine); // so the history reads in the order things happened
    }
    if (pendingAdd_) {
        const world::EffectKind kind = *pendingAdd_;
        pendingAdd_.reset();
        if (auto added = addEffectTo(engine, history_, owner, kind); !added) {
            status_ = added.error().message;
        } else {
            status_.clear();
        }
    }
    if (pendingEdit_) {
        ListEdit edit = std::move(pendingEdit_);
        pendingEdit_ = nullptr;
        if (auto ok = commitEffectEdit(engine, history_, std::move(pendingLabel_), edit); !ok) {
            status_ = ok.error().message;
        } else {
            status_.clear();
        }
    }
    if (paramOpen_ && !ImGui::IsAnyItemActive()) {
        flushParamEdit(engine);
    }
    owner_ = nullptr;
}

// ---- one card -------------------------------------------------------------------------------------

void EffectsSection::drawCard(app::Engine& engine, const world::EffectInstance& effect) {
    const std::vector<world::EffectInstance>& list = authoredEffects(engine);
    const StackPosition pos = effectStackPosition(list, effect.id);
    const StatusBadge badge = effectStatusBadge(engine.effectStatus(effect.id));
    const std::string id = effect.id;
    const std::string name = effect.name;

    ImGui::PushID(effect.id.c_str());
    const std::string header = effect.name + "###card";
    if (badge.severity == BadgeSeverity::Warning) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
    }
    const ImVec2 bar = ImGui::GetCursorScreenPos();
    const bool open = kit::sectionBar(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen |
                                                                  ImGuiTreeNodeFlags_AllowOverlap);
    if (badge.severity == BadgeSeverity::Warning) {
        ImGui::PopStyleColor();
    }

    // ---- drag to reorder, within this owner's stack ----
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kCardPayload, id.c_str(), id.size() + 1);
        ImGui::Text("Move %s", name.c_str());
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kCardPayload); payload != nullptr) {
            const std::string dragged(static_cast<const char*>(payload->Data));
            const std::size_t from = world::findEffect(list, dragged);
            // Only a card from this same stack: dropping one owner's effect on another's card is not
            // a reattach, and silently doing nothing is better than doing that.
            if (dragged != id && from < list.size() && list[from].owner == effect.owner) {
                const int to = static_cast<int>(pos.index);
                queue("Move " + list[from].name,
                      [dragged, to](std::vector<world::EffectInstance>& l) -> Result<void> {
                          if (!world::moveEffectTo(l, dragged, to)) {
                              return fail("could not move effect '{}'", dragged);
                          }
                          return {};
                      });
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (ImGui::IsItemHovered() && !ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        const world::EffectSchema* schema = world::effectSchema(effect.kind);
        tooltip("%s", schema != nullptr ? schema->displayName : "AV Gen does not know this effect");
    }

    // ---- the right-hand cluster: status, on/off, menu ----
    const float side = kit::metrics().valueAction;
    const float gap = 8.0f;
    const float barHeight = kit::metrics().listRow;
    const float right = bar.x + ImGui::GetContentRegionAvail().x - 4.0f;
    const float words = ImGui::CalcTextSize(badge.label).x;
    const ImVec2 under = ImGui::GetCursorScreenPos();
    kit::textAt(ImGui::GetWindowDrawList(), right - side - gap - 16.0f - gap - words, bar.y + barHeight * 0.5f, badge.label,
                ImGui::GetColorU32(kit::toneColour(toneOf(badge.severity))));
    if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(right - side - gap * 2.0f - 16.0f - words, bar.y),
                                                               ImVec2(right - side - gap - 20.0f, bar.y + barHeight))) {
        tooltipUnformatted(badge.explanation);
    }
    ImGui::SetCursorScreenPos(ImVec2(right - side - gap - 16.0f, bar.y + (barHeight - ImGui::GetFrameHeight()) * 0.5f));
    drawEnableBox(engine, effect);
    ImGui::SetCursorScreenPos(ImVec2(right - side, bar.y + (barHeight - side) * 0.5f));
    if (kit::iconButton("More", kit::icon::kMore, "More")) {
        ImGui::OpenPopup("##cardmenu");
    }
    ImGui::SetCursorScreenPos(under);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::SetCursorScreenPos(under);
    if (const kit::MenuLook look; ImGui::BeginPopup("##cardmenu")) {
        menuSubject(name);
        if (ImGui::MenuItem("Move up", nullptr, false, pos.canMoveUp)) {
            queue("Move " + name + " up", [id](std::vector<world::EffectInstance>& l) -> Result<void> {
                if (!world::moveEffect(l, id, -1)) {
                    return fail("'{}' is already at the top of its stack", id);
                }
                return {};
            });
        }
        if (ImGui::MenuItem("Move down", nullptr, false, pos.canMoveDown)) {
            queue("Move " + name + " down", [id](std::vector<world::EffectInstance>& l) -> Result<void> {
                if (!world::moveEffect(l, id, 1)) {
                    return fail("'{}' is already at the bottom of its stack", id);
                }
                return {};
            });
        }
        if (ImGui::MenuItem("Duplicate")) {
            queue("Duplicate " + name, [id](std::vector<world::EffectInstance>& l) -> Result<void> {
                auto copied = world::duplicateEffect(l, id);
                if (!copied) {
                    return std::unexpected(copied.error());
                }
                return {};
            });
        }
        if (ImGui::MenuItem("Reset values")) {
            queueInstance("Reset " + name, id, [](world::EffectInstance& e) { resetEffectParameters(e); });
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Every value back as the effect comes. When and where it is stay as they are.");
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Remove")) {
            queue("Remove " + name, [id](std::vector<world::EffectInstance>& l) -> Result<void> {
                if (!world::removeEffect(l, id)) {
                    return fail("effect '{}' is no longer in this scene", id);
                }
                return {};
            });
        }
        ImGui::EndPopup();
    }

    if (open) {
        ImGui::Indent(kit::metrics().valueIndent);
        drawCardBody(engine, effect);
        ImGui::Unindent(kit::metrics().valueIndent);
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
    }
    ImGui::PopID();
}

void EffectsSection::drawEnableBox(app::Engine& engine, const world::EffectInstance& effect) {
    const std::string path = world::effectParameterPrefix(effect.id) + "enabled";
    params::IParameter* p = engine.params().find(path);
    if (p == nullptr) {
        ImGui::Dummy(ImVec2(16.0f, ImGui::GetFrameHeight()));
        return;
    }
    std::vector<float> before = baseComponents(engine, path);
    bool on = p->baseComponent(0) >= 0.5f;
    if (kit::check("##on", &on)) {
        p->setBaseComponent(0, on ? 1.0f : 0.0f);
        noteParamEdit(engine, path, std::move(before), (on ? "Enable " : "Disable ") + effect.name);
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted(on ? "On" : "Off");
    }
}

void EffectsSection::drawCardBody(app::Engine& engine, const world::EffectInstance& effect) {
    const StatusBadge badge = effectStatusBadge(engine.effectStatus(effect.id));
    if (badge.severity == BadgeSeverity::Warning) {
        // ADR-703: the builder's own sentence -- which budget, which part -- when it gave one.
        const std::string_view why = engine.effectStatusReason(effect.id);
        kit::cardNote(kit::Tone::Warning, std::string(badge.explanation) + (why.empty() ? "" : " ") + std::string(why));
    }

    const world::EffectSchema* schema = world::effectSchema(effect.kind);
    if (schema == nullptr) {
        // Said out loud rather than drawn as an empty card (ADR-392): a card with nothing in it
        // looks like an effect with no controls, not like a type this build does not know.
        kit::cardNote(kit::Tone::Warning, "AV Gen does not know this effect, so it draws nothing.");
        return;
    }
    if (effect.name != schema->displayName) {
        kit::textRow("Kind", schema->displayName);
    }

    // ---- preset ----
    if (!schema->styles.empty()) {
        int current = -1;
        for (std::size_t s = 0; s < schema->styles.size(); ++s) {
            if (effect.style == schema->styles[s].name) {
                current = static_cast<int>(s);
            }
        }
        (void)kit::fieldRow("Preset");
        const char* preview = current >= 0 ? schema->styles[static_cast<std::size_t>(current)].name : "Your own";
        if (kit::beginCombo("##preset", preview)) {
            for (std::size_t s = 0; s < schema->styles.size(); ++s) {
                const world::EffectStyle& st = schema->styles[s];
                if (ImGui::Selectable(st.name, static_cast<int>(s) == current)) {
                    const std::string styleName = st.name;
                    const auto apply = st.apply;
                    queueInstance("Preset " + styleName + " on " + effect.name, effect.id,
                                  [styleName, apply](world::EffectInstance& e) {
                                      if (apply != nullptr) {
                                          apply(e);
                                      }
                                      e.style = styleName;
                                  });
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Sets the look in one go. Every value stays editable below.");
        }
    }

    const CardRows rows = effectCardRows(*schema, effect);
    for (const world::EffectField* field : rows.main) {
        drawField(engine, effect, *field);
    }

    drawTextRows(engine, effect);

    // ---- ground glow (ADR-230 §6): three words, structural; how much is a parameter ----
    if (schema->groundGlow) {
        int ground = static_cast<int>(effect.ground.mode);
        (void)kit::fieldRow("Ground glow");
        if (kit::combo("##ground", &ground, kGroundGlowNames, 3)) {
            const auto mode = static_cast<world::GroundGlow>(std::clamp(ground, 0, 2));
            queueInstance("Ground glow on " + effect.name, effect.id,
                          [mode](world::EffectInstance& e) { e.ground.mode = mode; });
        }
        if (ImGui::IsItemHovered()) {
            tooltip("How much of this lands on the ground below it: a wash, not a shadow-casting light.");
        }
        for (const world::EffectField* field : rows.groundMain) {
            drawField(engine, effect, *field);
        }
    }

    drawBeatResponse(engine, effect);

    // ADR-939: the routes that move this effect, named on its card. They are the project's and no
    // switch on the card gates them -- the aurora's "Audio response" says so -- so a sky still moving
    // with the music can be traced from here to the Modulation panel.
    {
        const std::vector<EffectRouteLine> routes = effectRoutesOn(engine.modulator().routes(), effect, *schema);
        if (!routes.empty()) {
            part("Moved by");
            constexpr std::size_t kShown = 6;
            for (std::size_t i = 0; i < routes.size() && i < kShown; ++i) {
                const EffectRouteLine& r = routes[i];
                kit::listRow(("route" + std::to_string(i)).c_str(), {.name = r.text, .detail = !r.enabled ? "Off" : r.planned ? "From a plan" : "", .first = i == 0,
                                                                     .tone = kit::Tone::Muted});
            }
            if (routes.size() > kShown) {
                kit::muted("and " + std::to_string(routes.size() - kShown) + " more in Modulation");
            }
        }
    }

    // ---- endpoints: what the effect is about ----
    if (schema->getSource != nullptr && schema->setSource != nullptr) {
        part("Source");
        drawEndpoint(engine, effect, false);
        if (schema->getTarget != nullptr && schema->setTarget != nullptr && schema->hasTarget != nullptr) {
            part("Target");
            drawEndpoint(engine, effect, true);
        }
    }

    // ---- Advanced ----
    const bool hasAdvanced = !rows.advanced.empty() || !rows.groundAdvanced.empty() || !rows.flow.empty() ||
                             effectHasFlowPicker(*schema) ||
                             (schema->anchorSection != nullptr && schema->getAnchor != nullptr);
    if (hasAdvanced && kit::cardPart("Advanced", "More")) {
        if (effectHasFlowPicker(*schema)) {
            drawFlowPicker(engine, effect);
        }
        for (const world::EffectField* field : rows.flow) {
            drawField(engine, effect, *field);
        }
        if (schema->anchorSection != nullptr && schema->getAnchor != nullptr && schema->setAnchor != nullptr) {
            part(schema->anchorSection);
            int anchor = static_cast<int>(schema->getAnchor(effect));
            (void)kit::fieldRow("Anchored to");
            if (kit::combo("##anchor", &anchor, kSkyAnchorNames, 2)) {
                const auto setAnchor = schema->setAnchor;
                const auto value = static_cast<world::SkyAnchor>(std::clamp(anchor, 0, 1));
                queueInstance("Anchor " + effect.name, effect.id,
                              [setAnchor, value](world::EffectInstance& e) { setAnchor(e, value); });
            }
            if (ImGui::IsItemHovered()) {
                tooltip("A world anchor gives real parallax: the effect slides against the stars\n"
                        "as the camera travels, and it can leave frame. A camera anchor keeps its\n"
                        "bearing however far the camera goes.");
            }
        }
        for (const world::EffectField* field : rows.advanced) {
            drawField(engine, effect, *field);
        }
        for (const world::EffectField* field : rows.groundAdvanced) {
            drawField(engine, effect, *field);
        }
    }

    // ---- Timing ----
    if (kit::cardPart("Timing", "When")) {
        const std::span<const char* const> labels = activationLabels();
        int activation = static_cast<int>(effect.activation);
        (void)kit::fieldRow("Activation");
        if (kit::combo("##activation", &activation, labels.data(), static_cast<int>(labels.size()))) {
            const auto value =
                static_cast<world::Activation>(std::clamp(activation, 0, static_cast<int>(labels.size()) - 1));
            queueInstance("Activation of " + effect.name, effect.id,
                          [value](world::EffectInstance& e) { e.activation = value; });
        }
        if (ImGui::IsItemHovered()) {
            tooltip("When the effect exists at all. The camera-gated two need a directed camera.");
        }
        for (const world::EffectField* field : rows.timing) {
            drawField(engine, effect, *field);
        }
    }

}

// ---- one row --------------------------------------------------------------------------------------

void EffectsSection::drawField(app::Engine& engine, const world::EffectInstance& effect,
                               const world::EffectField& field) {
    if (field.section != nullptr && field.section[0] != '\0') {
        part(field.section);
    }
    const std::string path = world::effectParameterPrefix(effect.id) + field.leaf;
    params::IParameter* p = engine.params().find(path);
    if (p == nullptr) {
        // A row naming a parameter nobody registered is said, not drawn as an empty box (ADR-392).
        (void)kit::fieldRow(field.label);
        ImGui::AlignTextToFramePadding();
        kit::fitText("Not there", palette().warning);
        return;
    }
    std::vector<float> before = baseComponents(engine, path);
    const std::string undoLabel = std::string(field.label) + " of " + effect.name;

    ImGui::PushID(field.leaf);
    bool changed = false;
    switch (field.type) {
    case world::FieldType::Float: {
        float v = p->baseComponent(0);
        (void)kit::fieldRow(field.label);
        const ImGuiSliderFlags flags = field.logarithmic ? ImGuiSliderFlags_Logarithmic : 0;
        const char* format = field.format[0] != '\0' ? field.format : "%.2f";
        if (kit::slider("##v", &v, p->softMin(0), p->softMax(0), format, flags, {p->hardMin(0), p->hardMax(0)})) {
            p->setBaseComponent(0, v);
            changed = true;
        }
        break;
    }
    case world::FieldType::Choice: {
        if (field.choices == nullptr || field.choiceCount <= 0) {
            break;
        }
        int index = std::clamp(static_cast<int>(p->baseComponent(0) + 0.5f), 0, field.choiceCount - 1);
        (void)kit::fieldRow(field.label);
        if (kit::combo("##v", &index, field.choices, field.choiceCount)) {
            p->setBaseComponent(0, static_cast<float>(index));
            changed = true;
        }
        break;
    }
    case world::FieldType::Color: {
        float rgb[3] = {p->baseComponent(0), p->baseComponent(1), p->baseComponent(2)};
        (void)kit::fieldRow(field.label);
        if (ImGui::ColorEdit3("##v", rgb,
                              ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_NoOptions)) {
            for (std::size_t i = 0; i < 3; ++i) {
                p->setBaseComponent(i, rgb[i]);
            }
            changed = true;
        }
        break;
    }
    case world::FieldType::Bool: {
        bool b = p->baseComponent(0) >= 0.5f;
        (void)kit::fieldRow(field.label);
        if (kit::check("##v", &b)) {
            p->setBaseComponent(0, b ? 1.0f : 0.0f);
            changed = true;
        }
        break;
    }
    }
    if (field.tip != nullptr && field.tip[0] != '\0') {
        kit::rowTip(field.tip);
    }
    // The same right-click the Inspector's rows and the Parameters panel offer.
    if (const kit::MenuLook look; ImGui::BeginPopupContextItem("##rowmenu")) {
        menuSubject(path);
        if (ImGui::MenuItem("Reset to default")) {
            noteParamEdit(engine, path, before, "Reset " + undoLabel);
            p->resetToDefault();
            flushParamEdit(engine);
        }
        if (ImGui::MenuItem("Key at current time")) {
            engine.recordKey(path);
        }
        ImGui::EndPopup();
    }
    // What the routes and the timeline made of it this frame, when that is not simply the base.
    if (field.type == world::FieldType::Float) {
        const float finalValue = p->finalComponent(0);
        if (std::abs(finalValue - p->baseComponent(0)) > 1e-4f) {
            kit::textRow("Now", fmt::format("{:.2f}", finalValue), kit::Tone::Muted);
        }
    }
    ImGui::PopID();
    if (changed) {
        noteParamEdit(engine, path, std::move(before), undoLabel);
    }
}

// ---- beat response --------------------------------------------------------------------------------

void EffectsSection::drawBeatResponse(app::Engine& engine, const world::EffectInstance& effect) {
    const world::EffectSchema* schema = world::effectSchema(effect.kind);
    if (schema == nullptr) {
        return;
    }
    const std::string target = beatResponseTarget(effect.id, *schema);
    if (target.empty()) {
        return;
    }
    params::IParameter* driven = engine.params().find(target);
    params::Modulator& modulator = engine.modulator();
    params::ModRoute* route = findRoute(modulator, beatResponseSource(), target);
    const float softRange = driven != nullptr ? std::max(driven->softMax(0) - driven->softMin(0), 1e-3f) : 1.0f;
    float amount = route != nullptr ? std::clamp(route->amount / softRange, 0.0f, 1.0f) : 0.0f;
    (void)kit::fieldRow("Beat response");
    if (kit::slider("##beat", &amount, 0.0f, 1.0f, amount > 0.0f ? "%.2f" : "Off")) {
        if (amount <= 0.0f) {
            std::erase_if(modulator.routes(), [&](const params::ModRoute& r) {
                return r.source == beatResponseSource() && r.target == target;
            });
            engine.rebind();
        } else if (route != nullptr) {
            route->amount = beatResponseDepth(amount, softRange);
        } else {
            params::ModRoute r;
            r.source = beatResponseSource();
            r.target = target;
            r.amount = beatResponseDepth(amount, softRange);
            // A pulse with no decay is a step; these are the shape of a beat, not a gate.
            r.chain.attackMs = 10.0f;
            r.chain.decayMs = 260.0f;
            modulator.addRoute(r);
            engine.rebind();
        }
    }
    if (ImGui::IsItemHovered()) {
        tooltip("How far the beat moves it. It is a route in Modulation like any other.");
    }
}

// ---- the name rows (ADR-3176) ---------------------------------------------------------------------

void EffectsSection::drawTextRows(app::Engine& engine, const world::EffectInstance& effect) {
    const world::EffectSchema* schema = world::effectSchema(effect.kind);
    if (schema == nullptr) {
        return;
    }
    for (const world::EffectTextField& row : schema->texts) {
        ImGui::PushID(row.leaf);
        // A name is a name, so a picker over what exists rather than a text box: a typo and a grid nobody has made yet
        // look the same in a text box (the deformer and field-subscription pickers make the same choice).
        const std::vector<std::string> names = gridFieldNames(engine.scene().fields);
        const std::string held = effectTextValue(effect, *schema, row);
        std::vector<const char*> labels{"None"};
        int current = 0;
        for (std::size_t i = 0; i < names.size(); ++i) {
            labels.push_back(names[i].c_str());
            if (names[i] == held) {
                current = static_cast<int>(i) + 1;
            }
        }
        std::string dead;
        if (!held.empty() && current == 0) {
            dead = held + " (not in this scene)";
            labels.push_back(dead.c_str());
            current = static_cast<int>(labels.size()) - 1;
        }
        (void)kit::fieldRow(row.label);
        if (kit::combo("##text", &current, labels.data(), static_cast<int>(labels.size()))) {
            std::string chosen;
            if (current > 0 && current <= static_cast<int>(names.size())) {
                chosen = names[static_cast<std::size_t>(current) - 1];
            } else if (current > static_cast<int>(names.size())) {
                chosen = held; // re-picking the dead entry changes nothing
            }
            if (chosen != held) {
                const world::EffectTextField picked = row;
                queueInstance(std::string(row.label) + " of " + effect.name, effect.id,
                              [picked, chosen](world::EffectInstance& e) {
                                  if (const world::EffectSchema* s = world::effectSchema(e.kind)) {
                                      setEffectText(e, *s, picked, chosen);
                                  }
                              });
            }
        }
        if (ImGui::IsItemHovered() && row.tip[0] != '\0') {
            tooltip("%s", row.tip);
        }
        ImGui::PopID();
    }
}

// ---- the field subscription (§68) -----------------------------------------------------------------

void EffectsSection::drawFlowPicker(app::Engine& engine, const world::EffectInstance& effect) {
    part("Field");
    const std::vector<std::string_view> published = engine.fieldBus().names();
    std::vector<std::string> storage(published.begin(), published.end());
    std::vector<const char*> labels;
    labels.push_back(kNoFieldLabel);
    int current = 0;
    for (std::size_t i = 0; i < storage.size(); ++i) {
        labels.push_back(storage[i].c_str());
        if (storage[i] == effect.flow.field) {
            current = static_cast<int>(i) + 1;
        }
    }
    // A name this scene does not publish is offered as its own marked entry and selected: showing
    // "nothing" would be a lie an artist could not act on.
    std::string dead;
    if (!effect.flow.field.empty() && current == 0) {
        dead = effect.flow.field + " (not in this scene)";
        labels.push_back(dead.c_str());
        current = static_cast<int>(labels.size()) - 1;
    }
    (void)kit::fieldRow("Follows");
    if (kit::combo("##flowfield", &current, labels.data(), static_cast<int>(labels.size()))) {
        std::string chosen;
        if (current > 0 && current <= static_cast<int>(storage.size())) {
            chosen = storage[static_cast<std::size_t>(current) - 1];
        } else if (current > static_cast<int>(storage.size())) {
            chosen = effect.flow.field; // re-picking the dead entry changes nothing
        }
        if (chosen != effect.flow.field) {
            queueInstance("Field of " + effect.name, effect.id,
                          [chosen](world::EffectInstance& e) { e.flow.field = chosen; });
        }
    }
    if (ImGui::IsItemHovered()) {
        tooltip("The spatial field this effect's motion follows: the world's wind, or the medium inside a cosmic "
                "vortex. Effects that follow the same field move together.");
    }
}

// ---- source / target ------------------------------------------------------------------------------

void EffectsSection::drawEndpoint(app::Engine& engine, const world::EffectInstance& effect, bool target) {
    const world::EffectSchema* schema = world::effectSchema(effect.kind);
    if (schema == nullptr) {
        return;
    }
    ImGui::PushID(target ? "target" : "source");
    const bool has = target ? schema->hasTarget(effect) : true;
    const world::EffectEndpoint ep = target ? schema->getTarget(effect) : schema->getSource(effect);
    const auto setSource = schema->setSource;
    const auto setTarget = schema->setTarget;
    const auto commit = [&](std::string what, bool hasValue, world::EffectEndpoint value) {
        queueInstance(what + " of " + effect.name, effect.id,
                      [target, hasValue, value, setSource, setTarget](world::EffectInstance& e) {
                          if (target) {
                              setTarget(e, hasValue, value);
                          } else {
                              setSource(e, value);
                          }
                      });
    };

    if (target) {
        bool want = has;
        (void)kit::fieldRow("Has one");
        if (kit::check("##aims", &want)) {
            commit("Target", want, ep);
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Something for the effect to point towards");
        }
        if (!has) {
            ImGui::PopID();
            return;
        }
    }

    // Kind.
    const std::span<const world::SourceKind> kinds = endpointKinds();
    int current = 0;
    std::vector<const char*> kindLabels;
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        kindLabels.push_back(endpointKindLabel(kinds[i]));
        if (kinds[i] == ep.kind) {
            current = static_cast<int>(i);
        }
    }
    (void)kit::fieldRow(target ? "Target" : "Source");
    if (kit::combo("##kind", &current, kindLabels.data(), static_cast<int>(kindLabels.size()))) {
        world::EffectEndpoint next = ep;
        next.kind = kinds[static_cast<std::size_t>(current)];
        commit(target ? "Target" : "Source", true, next);
    }
    if (ep.kind == world::SourceKind::Owner && owner_ != nullptr && owner_->isWorld()) {
        kit::cardNote(kit::Tone::Warning, "The world has no place of its own, so this never starts.");
    }

    // Name: a combo of the things that exist, never a text box -- a typo and a thing nobody has
    // made yet look the same in a text box.
    if (endpointNeedsName(ep.kind)) {
        std::vector<std::string> names;
        if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
            if (ep.kind == world::SourceKind::Hero) {
                for (const world::HeroPoint& h : comp->heroes()) {
                    names.push_back(h.name);
                }
            } else {
                for (const auto& node : comp->nodes()) {
                    names.push_back(node->name);
                }
            }
        }
        const bool missing = !ep.name.empty() && std::find(names.begin(), names.end(), ep.name) == names.end();
        const std::string preview = ep.name.empty() ? std::string("Choose one")
                                    : missing       ? ep.name + " (not in this scene)"
                                                    : ep.name;
        (void)kit::fieldRow(ep.kind == world::SourceKind::Hero ? "Hero" : "Node");
        if (kit::beginCombo("##name", preview.c_str())) {
            for (const std::string& n : names) {
                if (ImGui::Selectable(n.c_str(), n == ep.name) && n != ep.name) {
                    world::EffectEndpoint next = ep;
                    next.name = n;
                    commit(target ? "Target" : "Source", true, next);
                }
            }
            if (names.empty()) {
                kit::muted("None in this scene");
            }
            ImGui::EndCombo();
        }
        if (missing) {
            kit::cardNote(kit::Tone::Warning, ep.name + " is not in this scene.");
        }
    }

    // Position, committed on release.
    const std::string key = effect.id + (target ? "/target" : "/source");
    if (endpointNeedsPosition(ep.kind)) {
        glm::vec3 v = dragKey_ == key + "/pos" ? dragValue_ : ep.position;
        (void)kit::fieldRow("Position");
        if (kit::numbers("##pos", &v.x, 3, -1.0e6f, 1.0e6f, "%.1f", 0.5f)) {
            dragKey_ = key + "/pos";
            dragValue_ = v;
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && dragKey_ == key + "/pos") {
            world::EffectEndpoint next = ep;
            next.position = dragValue_;
            dragKey_.clear();
            commit(target ? "Target position" : "Source position", true, next);
        }
    }
    {
        float offset = dragKey_ == key + "/drop" ? dragValue_.x : ep.groundOffset;
        (void)kit::fieldRow("Lower by");
        if (kit::slider("##drop", &offset, -20.0f, 40.0f, "%.2f m")) {
            dragKey_ = key + "/drop";
            dragValue_.x = offset;
        }
        if (ImGui::IsItemHovered()) {
            tooltip("For a thing whose own middle is up its stem");
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && dragKey_ == key + "/drop") {
            world::EffectEndpoint next = ep;
            next.groundOffset = dragValue_.x;
            dragKey_.clear();
            commit(target ? "Target offset" : "Source offset", true, next);
        }
    }
    ImGui::PopID();
}

} // namespace avgen::ui
