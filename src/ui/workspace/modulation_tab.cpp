#include "ui/workspace/modulation_tab.hpp"

#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstring>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(const std::string& text, bool wrap = false) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.c_str());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

void coloured(ImU32 colour, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
}

// A text box over a std::string.
bool inputText(const char* id, std::string& value, const char* hint = nullptr, float width = -1.0f) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
    ImGui::SetNextItemWidth(width);
    const bool changed = hint != nullptr ? ImGui::InputTextWithHint(id, hint, buffer, sizeof(buffer)) : ImGui::InputText(id, buffer, sizeof(buffer));
    if (changed) {
        value = buffer;
    }
    return changed;
}

} // namespace

ModulationTab::ModulationTab(session::SessionClient& client, studio::StudioStore& store, session::ReadCache& cache)
    : client_(&client), store_(&store), cache_(&cache), depth_(client), writes_(client), targets_(cache) {
    targets_.setModulatableOnly(true, Clock::now());
}

void ModulationTab::focus(const std::string& path) {
    focus_ = path;
    // The form starts where the person is looking, unless they already chose another target by hand.
    if (!editing_ && !path.empty() && (draft_.target.empty() || draft_.target == autoTarget_)) {
        draft_.target = path;
        autoTarget_ = path;
    }
}

void ModulationTab::reset() {
    focus_.clear();
    filter_.clear();
    expanded_.clear();
    confirm_.cancel();
    routesFrom_ = nullptr;
    routesKey_.reset();
    list_ = {};
    visible_.clear();
    signalsFrom_ = nullptr;
    signals_.clear();
    draft_ = {};
    editing_.reset();
    autoTarget_.clear();
    targetQuery_.clear();
    sourceQuery_.clear();
    targets_.reset();
    writes_.clear();
}

void ModulationTab::readRoutes() {
    const session::ReadCache::Read r = cache_->read(tool::modulation_list, json::object(), session::Refetch::OnProject);
    const session::RevisionKey key = cache_->key();
    if (r.value == nullptr || (r.value == routesFrom_ && (!r.fresh || routesKey_ == key))) {
        return;
    }
    routesFrom_ = r.value;
    routesKey_ = r.fresh ? std::optional<session::RevisionKey>(key) : std::nullopt;
    list_ = edit::parseRouteList(*r.value);
    confirm_.reconcile(list_.rows);
    std::set<int> still;
    for (const edit::RouteRow& row : list_.rows) {
        if (expanded_.count(row.index) != 0) {
            still.insert(row.index);
        }
    }
    expanded_ = std::move(still);
}

void ModulationTab::draw(Clock::time_point now) {
    now_ = now;
    if (store_->workspace.generation != generation_) {
        generation_ = store_->workspace.generation;
        reset();
    }
    readRoutes();
    writes_.poll(now_);
    depth_.poll(now_);
    if (writes_.takeCreated()) {
        draft_.source.clear(); // the next route starts clean; the target stays (the person is often making several)
        draft_.chain = json::object();
        draft_.amount = 1.0;
    }
    if (writes_.takeEdited()) {
        editing_.reset();
        draft_ = {};
        chainOpen_ = false;
    }
    if (editing_) { // the route moved or went away under the form (another edit, an agent): the form lets go of it
        const auto it = std::find_if(list_.rows.begin(), list_.rows.end(), [&](const edit::RouteRow& r) { return r.index == editing_->index; });
        if (it == list_.rows.end() || it->identity() != editing_->identity()) {
            editing_.reset();
            draft_ = {};
        }
    }
    visible_ = edit::visibleRoutes(list_.rows, focus_, filter_);
    shown_ = visible_.size();

    drawHeader();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float formWidth = std::clamp(avail * 0.36f, 300.0f, 460.0f);
    const bool twoColumns = avail > formWidth + 360.0f;
    if (twoColumns) {
        ImGui::BeginChild("##routes", ImVec2(avail - formWidth - ImGui::GetStyle().ItemSpacing.x, 0.0f), false);
        drawList(avail - formWidth);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##newroute", ImVec2(0.0f, 0.0f), true);
        drawForm();
        ImGui::EndChild();
    } else {
        drawList(avail);
        ImGui::Separator();
        drawForm();
    }
}

void ModulationTab::drawHeader() {
    const Palette& pal = palette();
    ImGui::AlignTextToFramePadding();
    inputText("##modfilter", filter_, "Filter by signal or parameter", 220.0f);
    ImGui::SameLine();
    if (!focus_.empty()) {
        muted("Routes for " + focus_);
        ImGui::SameLine();
        if (ImGui::SmallButton("Show all")) {
            focus_.clear();
        }
        ImGui::SameLine();
    }
    muted(fmt::format("{} of {} route{}", shown_, list_.total, list_.total == 1 ? "" : "s"));
    if (const std::string* n = writes_.notice(now_)) {
        ImGui::SameLine();
        coloured(writes_.noticeIsError() ? pal.warning : pal.textMuted, *n);
    } else if (const std::string* d = depth_.notice(now_)) {
        ImGui::SameLine();
        coloured(pal.warning, *d);
    }
}

void ModulationTab::drawList(float) {
    const Palette& pal = palette();
    if (list_.rows.empty()) {
        kit::emptyState("", "No routes yet", "Make one on the right: pick the signal that moves a parameter, and the parameter.");
        return;
    }
    if (visible_.empty()) {
        kit::emptyState("", "No route matches", "Clear the filter, or choose Show all.");
        return;
    }
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp |
                                      ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##routetable", 4, flags)) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 34.0f);
    ImGui::TableSetupColumn("Route", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn("Depth", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 200.0f);
    ImGui::TableHeadersRow();
    for (const std::size_t i : visible_) {
        drawRow(list_.rows[i]);
    }
    (void)pal;
    ImGui::EndTable();
}

void ModulationTab::drawRow(const edit::RouteRow& row) {
    const Palette& pal = palette();
    ImGui::PushID(row.index);
    ImGui::TableNextRow();

    // on / off
    ImGui::TableSetColumnIndex(0);
    const session::Gate setGate = client_ != nullptr ? store_->availability.gate(tool::modulation_set_depth) : session::Gate::ok();
    bool on = row.enabled;
    ImGui::BeginDisabled(!setGate.enabled() || writes_.busy());
    if (ImGui::Checkbox("##on", &on)) {
        (void)writes_.setEnabled(setGate, row, on, now_);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !setGate.enabled()) {
        kit::gateTooltip(setGate);
    }

    // source -> target, and what the route audit says
    ImGui::TableSetColumnIndex(1);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, row.enabled ? pal.text : pal.textDisabled);
    ImGui::TextUnformatted(row.title().c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s, %s%s%s", row.polarity.c_str(), row.op.c_str(),
                          row.component >= 0 ? fmt::format(", component {}", row.component).c_str() : "",
                          row.owner.empty() ? "" : fmt::format("\nMade by a {}", row.owner).c_str());
    }
    if (!row.bound) {
        ImGui::SameLine();
        coloured(pal.error, "not bound");
    }
    if (const std::string verdict = edit::verdictText(row); !verdict.empty()) {
        ImGui::SameLine();
        coloured(row.verdict == "dead" ? pal.error : pal.warning, "[" + row.verdict + "]");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", verdict.c_str());
        }
    }
    if (!row.owner.empty()) {
        ImGui::SameLine();
        muted("(" + row.owner + ")");
    }

    // depth: one gesture
    ImGui::TableSetColumnIndex(2);
    const session::Gate gate = edit::depthGate(store_->availability);
    const bool mine = depth_.active() && depth_.index() == row.index;
    float value = static_cast<float>(row.amount);
    if (mine && depth_.phase() == edit::DepthGesture::Phase::Dragging) {
        value = static_cast<float>(depth_.latest());
    } else if (mine && depth_.snapBack() != nullptr) {
        value = static_cast<float>(*depth_.snapBack());
    }
    ImGui::BeginDisabled(!gate.enabled());
    ImGui::SetNextItemWidth(-1.0f);
    const bool changed = ImGui::SliderFloat("##depth", &value, static_cast<float>(edit::kDepthMin), static_cast<float>(edit::kDepthMax),
                                            "%+.2f", ImGuiSliderFlags_AlwaysClamp);
    const bool activated = ImGui::IsItemActivated();
    const bool deactivated = ImGui::IsItemDeactivated();
    const bool active = ImGui::IsItemActive();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !gate.enabled()) {
        kit::gateTooltip(gate);
    }
    if (activated || (changed && !depth_.active())) {
        (void)depth_.press(gate, row, now_);
    }
    if (changed && mine) {
        depth_.drag(static_cast<double>(value));
    }
    const bool open = depth_.active() && depth_.index() == row.index && depth_.phase() == edit::DepthGesture::Phase::Dragging;
    if (open && active && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        depth_.cancel();
        ImGui::ClearActiveID();
    } else if (open && deactivated) {
        (void)depth_.release(now_);
    } else if (mine && depth_.phase() == edit::DepthGesture::Phase::Refused && (deactivated || !ImGui::IsAnyItemActive())) {
        (void)depth_.release(now_);
    }

    // actions
    ImGui::TableSetColumnIndex(3);
    if (confirm_.armedFor(row)) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Remove?");
        ImGui::SameLine();
        const session::Gate ed = edit::editGate(store_->availability);
        const bool canEdit = row.removable() && ed.enabled();
        ImGui::BeginDisabled(!canEdit);
        if (ImGui::SmallButton("Edit")) {
            editing_ = row;
            draft_ = edit::draftFromRow(row);
            autoTarget_.clear();
            chainOpen_ = !draft_.chain.empty();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!row.removable()) {
                ImGui::SetTooltip("This route belongs to a %s, which would make it again. Change that instead.", row.owner.c_str());
            } else if (!canEdit) {
                kit::gateTooltip(ed);
            } else {
                ImGui::SetTooltip("Change this route's source, op, polarity or chain in place. One Cmd+Z takes it back.");
            }
        }
        ImGui::SameLine();
        const session::Gate rm = edit::removeGate(store_->availability);
        if (kit::gatedButton("Yes", rm)) {
            if (const auto index = confirm_.confirm(row)) {
                (void)writes_.remove(rm, row, now_);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("No")) {
            confirm_.cancel();
        }
    } else {
        if (ImGui::SmallButton(expanded_.count(row.index) != 0 ? "Hide chain" : "Chain")) {
            if (!expanded_.erase(row.index)) {
                expanded_.insert(row.index);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Copy")) {
            draft_ = edit::draftFromRow(row);
            autoTarget_.clear();
            chainOpen_ = !draft_.chain.empty();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Copy to a new route: the form on the right starts from this route and makes a twin.");
        }
        ImGui::SameLine();
        const session::Gate rm = edit::removeGate(store_->availability);
        const bool canRemove = row.removable() && rm.enabled();
        ImGui::BeginDisabled(!canRemove);
        if (ImGui::SmallButton("Remove")) {
            confirm_.arm(row);
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !canRemove) {
            if (!row.removable()) {
                ImGui::SetTooltip("This route belongs to a %s, which would make it again. Change that instead.", row.owner.c_str());
            } else {
                kit::gateTooltip(rm);
            }
        }
    }

    if (expanded_.count(row.index) != 0) {
        drawChain(row);
    }
    ImGui::PopID();
}

void ModulationTab::drawChain(const edit::RouteRow& row) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(1);
    const std::vector<edit::ChainStage> stages = edit::chainStages(row.chain);
    if (stages.empty()) {
        muted("A straight line: the signal as it is, times the depth.");
    }
    for (const edit::ChainStage& stage : stages) {
        ImGui::TextUnformatted(stage.name.c_str());
        ImGui::SameLine(110.0f);
        muted(stage.values);
    }
    if (const std::string verdict = edit::verdictText(row); !verdict.empty()) {
        coloured(palette().warning, verdict);
    }
    muted(row.removable() ? "Edit changes the chain in place." : "This route's owner makes it again; change that instead.", true);
}

// ---- the form ------------------------------------------------------------------------------------------------------

void ModulationTab::drawForm() {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(editing_ ? fmt::format("Edit route #{}", editing_->index).c_str() : "New route");
    const float labelW = 64.0f;

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Source");
    ImGui::SameLine(labelW);
    drawSourcePicker();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Target");
    ImGui::SameLine(labelW);
    if (editing_) {
        ImGui::TextUnformatted(draft_.target.c_str()); // the target stays: a route that moves another parameter is a new route
    } else {
        drawTargetPicker();
    }

    if (!editing_) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Depth");
        ImGui::SameLine(labelW);
        float amount = static_cast<float>(draft_.amount);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat("##newdepth", &amount, static_cast<float>(edit::kDepthMin), static_cast<float>(edit::kDepthMax), "%+.2f",
                               ImGuiSliderFlags_AlwaysClamp)) {
            draft_.amount = static_cast<double>(amount);
        }

    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Op");
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(90.0f);
    if (ImGui::BeginCombo("##op", draft_.op.c_str())) {
        for (const std::string& name : edit::opNames()) {
            if (ImGui::Selectable(name.c_str(), name == draft_.op)) {
                draft_.op = name;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::BeginCombo("##polarity", draft_.polarity.c_str())) {
        for (const std::string& name : edit::polarityNames()) {
            if (ImGui::Selectable(name.c_str(), name == draft_.polarity)) {
                draft_.polarity = name;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Bipolar maps the signal's 0..1 to -1..1 first.");
    }

    if (ImGui::TreeNodeEx("Chain (optional)", chainOpen_ ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None)) {
        drawChainForm();
        ImGui::TreePop();
    }

    const edit::DraftCheck check = edit::checkDraft(draft_);
    if (editing_) {
        const session::Gate gate = edit::editGate(store_->availability);
        session::Gate shown = gate;
        const bool changed = edit::setRouteArgs(*editing_, draft_).changed;
        if (gate.enabled() && !check.ok) {
            shown.state = session::GateState::Disabled;
            shown.reason = check.problem;
        } else if (gate.enabled() && !changed) {
            shown.state = session::GateState::Disabled;
            shown.reason = "Nothing changed yet.";
        }
        if (kit::gatedButton("Apply", shown)) {
            (void)writes_.edit(gate, *editing_, draft_, now_);
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            editing_.reset();
            draft_ = {};
            chainOpen_ = false;
        }
        ImGui::SameLine();
        if (!check.ok) {
            muted(check.problem, true);
        }
        return;
    }
    const session::Gate gate = edit::createGate(store_->availability);
    session::Gate shown = gate;
    if (gate.enabled() && !check.ok) {
        shown.state = session::GateState::Disabled;
        shown.reason = check.problem;
    }
    if (kit::gatedButton("Make route", shown)) {
        (void)writes_.create(gate, draft_, now_);
    }
    ImGui::SameLine();
    if (!check.ok) {
        muted(check.problem, true);
    }
}

void ModulationTab::drawSourcePicker() {
    const std::string label = draft_.source.empty() ? "Pick a signal..." : draft_.source;
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Button((label + "###source").c_str(), ImVec2(-1.0f, 0.0f))) {
        ImGui::OpenPopup("##sourcepicker");
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 120.0f), ImVec2(520.0f, 460.0f));
    if (!ImGui::BeginPopup("##sourcepicker")) {
        return;
    }
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    inputText("##sourcequery", sourceQuery_, "Search signals (bass, kick, stem...)", -1.0f);
    json args = json{{"limit", 200}};
    if (!sourceQuery_.empty()) {
        args["query"] = sourceQuery_;
    }
    const session::ReadCache::Read r = cache_->read(tool::signal_list, args, session::Refetch::OnProject);
    if (r.value != nullptr && r.value != signalsFrom_) {
        signalsFrom_ = r.value;
        signals_ = edit::groupSignals(*r.value);
    }
    if (r.value == nullptr) {
        muted(r.error ? r.error->message : std::string("Reading the signals..."));
    } else if (edit::signalCount(signals_) == 0) {
        muted("No signal matches.");
    }
    ImGui::BeginChild("##signals", ImVec2(0.0f, 0.0f), false);
    for (const edit::SignalGroup& group : signals_) {
        const bool open = ImGui::CollapsingHeader(fmt::format("{} ({})", group.name, group.rows.size()).c_str(),
                                                  sourceQuery_.empty() ? ImGuiTreeNodeFlags_None : ImGuiTreeNodeFlags_DefaultOpen);
        if (!open) {
            continue;
        }
        for (const edit::SignalRow& row : group.rows) {
            const std::string text = row.isEvent ? row.name + "  (event)" : row.name;
            if (ImGui::Selectable(text.c_str(), row.name == draft_.source)) {
                draft_.source = row.name;
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered() && !row.label.empty()) {
                ImGui::SetTooltip("%s", row.label.c_str());
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

void ModulationTab::drawTargetPicker() {
    const std::string label = draft_.target.empty() ? "Pick a parameter..." : draft_.target;
    if (ImGui::Button((label + "###target").c_str(), ImVec2(-1.0f, 0.0f))) {
        ImGui::OpenPopup("##targetpicker");
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f, 120.0f), ImVec2(560.0f, 460.0f));
    if (!ImGui::BeginPopup("##targetpicker")) {
        return;
    }
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    if (inputText("##targetquery", targetQuery_, "Search parameters that can be modulated", -1.0f)) {
        targets_.setQuery(targetQuery_, now_);
    }
    targets_.update(now_);
    if (targetQuery_.empty()) {
        muted("Type part of a name: fog, exposure, nodes/...");
    } else if (targets_.hits().empty()) {
        muted(targets_.pending() ? "Searching..." : "No modulatable parameter matches.");
    }
    ImGui::BeginChild("##targets", ImVec2(0.0f, 0.0f), false);
    for (const edit::ParamHit& hit : targets_.hits()) {
        if (ImGui::Selectable(hit.path.c_str(), hit.path == draft_.target)) {
            draft_.target = hit.path;
            autoTarget_.clear(); // chosen by hand: the focus no longer replaces it
            ImGui::CloseCurrentPopup();
        }
    }
    if (targets_.more() && ImGui::SmallButton("Show more")) {
        targets_.loadMore();
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

bool ModulationTab::chainFloat(const char* key, const char* label, float lo, float hi, const char* format) {
    const json current = draft_.chain.contains(key) ? draft_.chain.at(key) : edit::chainDefault(key);
    float v = current.is_number() ? current.get<float>() : 0.0f;
    ImGui::PushID(key);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(110.0f);
    ImGui::SetNextItemWidth(-40.0f);
    const bool changed = ImGui::SliderFloat("##v", &v, lo, hi, format);
    if (changed) {
        draft_.setChain(key, static_cast<double>(v));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!draft_.chain.contains(key));
    if (ImGui::SmallButton("x")) {
        draft_.clearChain(key);
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

bool ModulationTab::chainBool(const char* key, const char* label) {
    const json current = draft_.chain.contains(key) ? draft_.chain.at(key) : edit::chainDefault(key);
    bool v = current.is_boolean() && current.get<bool>();
    ImGui::PushID(key);
    const bool changed = ImGui::Checkbox(label, &v);
    if (changed) {
        draft_.setChain(key, v);
    }
    ImGui::PopID();
    return changed;
}

bool ModulationTab::chainChoice(const char* key, const char* label, const std::vector<std::string>& names) {
    const json current = draft_.chain.contains(key) ? draft_.chain.at(key) : edit::chainDefault(key);
    const std::string text = current.is_string() ? current.get<std::string>() : std::string{};
    bool changed = false;
    ImGui::PushID(key);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(110.0f);
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##c", text.c_str())) {
        for (const std::string& name : names) {
            if (ImGui::Selectable(name.c_str(), name == text)) {
                draft_.setChain(key, name);
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!draft_.chain.contains(key));
    if (ImGui::SmallButton("x")) {
        draft_.clearChain(key);
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

// The stages in the order the engine runs them. The rest of the chain's settings (springs, normalising, trend,
// integrating) are in the project file; this form offers the ones a person reaches for.
void ModulationTab::drawChainForm() {
    chainFloat("delayMs", "Delay (ms)", 0.0f, 4000.0f, "%.0f");
    chainFloat("gain", "Gain", -8.0f, 8.0f, "%.2f");
    chainFloat("offset", "Offset", -2.0f, 2.0f, "%.2f");
    chainChoice("curve", "Curve", edit::curveNames());
    chainFloat("curveAmount", "Curve amount", 0.0f, 8.0f, "%.2f");
    chainBool("clampEnabled", "Clamp");
    chainFloat("clampMin", "Clamp min", -2.0f, 2.0f, "%.2f");
    chainFloat("clampMax", "Clamp max", -2.0f, 2.0f, "%.2f");
    chainChoice("threshold", "Threshold", edit::thresholdNames());
    chainFloat("thresholdLevel", "Level", 0.0f, 1.0f, "%.2f");
    chainFloat("attackMs", "Attack (ms)", 0.0f, 2000.0f, "%.0f");
    chainFloat("decayMs", "Decay (ms)", 0.0f, 4000.0f, "%.0f");
    chainChoice("envelope", "Envelope", edit::envelopeNames());
    chainBool("remapEnabled", "Remap");
    chainFloat("remapOutMin", "Remap out min", -8.0f, 8.0f, "%.2f");
    chainFloat("remapOutMax", "Remap out max", -8.0f, 8.0f, "%.2f");
}

} // namespace avgen::ui::workspace
