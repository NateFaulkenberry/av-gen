#include "ui/workspace/inspect_editor.hpp"

#include "core/log.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/workspace/edit_audio_tab.hpp"
#include "ui/workspace/transport_strip.hpp"
#include "ui/workspace/edit_direction.hpp"
#include "ui/workspace/edit_timeline_tab.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text, bool wrap = false) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

} // namespace

InspectEditor::InspectEditor(session::SessionClient& client, studio::StudioStore& store, inspect::InspectWorkspace& inspect)
    : client_(&client), store_(&store), inspect_(&inspect), reader_(client), gesture_(client),
      index_(inspect.model().cache()), documentEditor_(client) {}

InspectEditor::~InspectEditor() = default;

void InspectEditor::showTimelineList(const std::string& name) {
    ensureTabs();
    timeline_->showList(name);
}

void InspectEditor::ensureTabs() {
    if (audio_ != nullptr) {
        return;
    }
    TabEnv env;
    env.client = client_;
    env.store = store_;
    env.cache = &inspect_->model().cache();
    env.seek = [this](double seconds) { seek(seconds); };
    env.playhead = [this] { return host.transport ? host.transport().position : 0.0; };
    env.pickAudioFile = [this](std::function<void(std::string)> done) {
        if (host.pickAudioFile) {
            host.pickAudioFile(std::move(done));
        }
    };
    env.openAdvanced = [this] {
        if (host.openAdvanced) {
            host.openAdvanced();
        }
    };
    env.soundRunning = [this] {
        const inspect::InspectHost& studio = inspect_->host;
        return !studio.transportPlaying || studio.transportPlaying() || (studio.liveInputOpen && studio.liveInputOpen());
    };
    env.stemMeter = [this](const std::string& key, double gainDb) { return inspect_->stemMeter(key, gainDb); };
    env.selectStem = [this](const std::string& key) {
        store_->inspect(studio::InspectedSubject{studio::InspectedSubject::Kind::Stem, {}, key, {}});
    };
    env.contactSounds = [this] { return host.contactSounds ? host.contactSounds() : ContactSoundFacts{}; };
    env.focusedRow = [this] { return drawnRows_.empty() ? std::string{} : drawnRows_.front(); };
    env.recut = [this] {
        if (host.recutDirector) {
            host.recutDirector();
        }
    };
    env.recutGate = [this] {
        return host.recutGate ? host.recutGate() : session::Gate{session::GateState::Disabled, "Not available in this session", {}};
    };
    audio_ = std::make_unique<AudioTab>(env);
    timeline_ = std::make_unique<TimelineTab>(env);
    direction_ = std::make_unique<DirectionSection>(env);
}

// ---- per frame -----------------------------------------------------------------------------------------------------

void InspectEditor::update(std::chrono::steady_clock::time_point now) {
    now_ = now;
    if (store_->workspace.generation != generation_) {
        // Another project: nothing from the last one is shown (a value from it would be wrong and plausible).
        generation_ = store_->workspace.generation;
        reader_.clear();
        index_.reset();
        searchBuf_[0] = 0;
        searching_ = false;
        searchOpen_.clear();
        allFor_ = {};
        all_ = {};
        heights_.clear();
        lightOp_ = {};
        lightNote_.clear();
        renameFor_.clear();
        problems_.reset();
        focusPath_.clear();
        routeSourceOf_.clear();
        routesFrom_ = nullptr;
        routesKey_.reset();
        warningsFrom_ = nullptr;
        history_ = {};
        historyRevision_ = ~std::uint64_t{0};
        inspect_->resetTransport();
        goToNote_.clear();
        rowNote_ = {};
        effectsParsed_.reset();
        effects_ = {};
        effectNote_ = {};
        if (audio_ != nullptr) {
            audio_->reset();
            timeline_->reset();
            direction_->reset();
        }
    }
}

edit::CheckedAt InspectEditor::checkedAt() const {
    return {store_->session.generation, store_->session.revisions.project};
}

edit::PointerContext InspectEditor::pointerContext() const {
    edit::PointerContext c;
    c.nodeName = [this](std::size_t i) -> std::optional<std::string> {
        const auto& nodes = inspect_->model().summary().nodes;
        if (i < nodes.size()) {
            return nodes[i].name;
        }
        return std::nullopt;
    };
    c.lightName = [this](std::size_t i) -> std::optional<std::string> {
        const auto& lights = inspect_->model().lights();
        if (i < lights.size()) {
            return lights[i].name;
        }
        return std::nullopt;
    };
    return c;
}

// ---- the frame ---------------------------------------------------------------------------------------------------

void InspectEditor::beginFrame() {
    drawnRows_.clear();
    extraPolls_.clear();
}

void InspectEditor::endFrame() {
    // The rows drawn this frame are the only ones read; none drawn, none read.
    std::vector<std::string> polled = drawnRows_;
    polled.insert(polled.end(), extraPolls_.begin(), extraPolls_.end());
    reader_.update(now_, polled);
}

void InspectEditor::drawStems() {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to see its stems.");
        return;
    }
    ensureTabs();
    audio_->draw(now_);
}

void InspectEditor::drawTimeline() {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to edit it.");
        return;
    }
    ensureTabs();
    timeline_->draw(now_, host.transport ? host.transport().duration : 0.0);
}

// ---- the inspector host ----------------------------------------------------------------------------------------------

void InspectEditor::readRoutes() {
    const session::ReadCache::Read r = inspect_->model().cache().read(tool::modulation_list, json::object(), session::Refetch::OnProject);
    const session::RevisionKey key = inspect_->model().cache().key();
    if (r.value == nullptr || (r.value == routesFrom_ && (!r.fresh || routesKey_ == key))) {
        return;
    }
    routesFrom_ = r.value;
    routesKey_ = r.fresh ? std::optional<session::RevisionKey>(key) : std::nullopt;
    std::map<std::string, int, std::less<>> counts;
    routeSourceOf_.clear();
    if (const auto it = r.value->find("routes"); it != r.value->end() && it->is_array()) {
        for (const json& route : *it) {
            if (route.contains("target") && route.at("target").is_string()) {
                const std::string target = route.at("target").get<std::string>();
                ++counts[target];
                if (route.contains("source") && route.at("source").is_string()) {
                    routeSourceOf_.emplace(target, route.at("source").get<std::string>());
                }
            }
        }
    }
    reader_.setRoutes(std::move(counts));
}

void InspectEditor::applyRowAction(kit::RowAction action, const std::string& path) {
    switch (action) {
    case kit::RowAction::CopyPath:
        if (host.copy) {
            host.copy(path);
        }
        break;
    case kit::RowAction::MidiLearn:
        if (host.midiLearn) {
            host.midiLearn(path);
        }
        break;
    case kit::RowAction::ShowInModulation:
        // The routes are edited in Advanced's Modulation panel: it opens on the first route into this value.
        if (host.openModulation) {
            const auto it = routeSourceOf_.find(path);
            host.openModulation(it != routeSourceOf_.end() ? it->second : std::string{}, path);
        }
        break;
    case kit::RowAction::ShowInMidi:
        if (host.openMidi) {
            host.openMidi(path);
        }
        break;
    case kit::RowAction::AddKey: {
        // The key mark fills when the key is there; only a refusal needs words.
        const double at = host.transport ? host.transport().position : 0.0;
        session::CallSpec spec;
        spec.onDone = [this](const api::CallResult& r) {
            if (!r.success) {
                rowNote_.set("No key was added: " + (r.error ? r.error->message : std::string("refused")), false, now_);
            }
        };
        keyCall_ = client_->call(tool::sequencer_add_keyframe, json{{"target", path}, {"time", at}}, std::move(spec));
        break;
    }
    case kit::RowAction::Reset:
        break; // the row's own reset button resets through the gesture
    }
}

// ---- seeks (the Timeline tab's) ----------------------------------------------------------------------------------

void InspectEditor::seek(double seconds) {
    inspect_->seek(seconds); // the transport strip under the viewport sends it
}

void InspectEditor::refreshHistory() {
    if (edits == nullptr) {
        return;
    }
    const std::optional<std::uint64_t> saved = edits->savedState();
    if (edits->history().revision() == historyRevision_ && saved == historySaved_) {
        return;
    }
    historyRevision_ = edits->history().revision();
    historySaved_ = saved;
    history_ = edit::buildHistoryView(edits->history(), saved);
}

void InspectEditor::drawHistory() {
    if (edits == nullptr) {
        muted("No edit history in this session.");
        return;
    }
    refreshHistory();
    if (history_.empty()) {
        kit::emptyState(kit::icon::kUndo, "Nothing changed yet",
                        "Every change you or the assistant make appears here. Click one to go back to it.");
        return;
    }
    const std::string refusal = edits->writeRefusal();
    const Palette& p = palette();
    if (ImGui::BeginChild("##history-list", ImVec2(0, 0), false)) {
        for (std::size_t i = 0; i < history_.rows.size(); ++i) {
            const edit::HistoryRow& row = history_.rows[i];
            ImGui::PushID(static_cast<int>(i));
            const bool future = row.kind == edit::HistoryRow::Kind::Future;
            const edit::JumpGate gate = edit::jumpGate(row, refusal);
            ImGui::BeginDisabled(!gate.allowed && !row.current);
            if (ImGui::Selectable("##row", row.current, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap) &&
                gate.allowed && host.jumpTo) {
                host.jumpTo(row.depth);
                historyRevision_ = ~std::uint64_t{0};
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                if (!gate.allowed && !row.current) {
                    ImGui::SetTooltip("%s", gate.reason.c_str());
                } else if (!row.affectedText.empty()) {
                    ImGui::SetTooltip("%s", row.affectedText.c_str());
                }
            }
            ImGui::SameLine(8.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, future ? p.textDisabled : p.text);
            ImGui::TextUnformatted(row.label.c_str());
            ImGui::PopStyleColor();
            if (!row.author.empty()) {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, row.byAgent ? p.agent : p.textMuted);
                ImGui::Text("  %s", row.author.c_str());
                ImGui::PopStyleColor();
            }
            const char* marker = row.current && row.saved ? "now, saved" : row.current ? "now" : row.saved ? "saved" : "";
            if (marker[0] != '\0') {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, row.current ? p.accent : p.textMuted);
                ImGui::Text("  %s", marker);
                ImGui::PopStyleColor();
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void InspectEditor::readOpenedWarnings() {
    const session::ReadCache::Read r = inspect_->model().cache().read(tool::project_get_state, json::object(), session::Refetch::OnOpen);
    if (r.value == nullptr || (r.value == warningsFrom_ && warningsGeneration_ == store_->session.generation)) {
        return;
    }
    warningsFrom_ = r.value;
    warningsGeneration_ = store_->session.generation;
    std::vector<std::string> warnings;
    if (const auto it = r.value->find("warnings"); it != r.value->end() && it->is_array()) {
        for (const json& w : *it) {
            if (w.is_string()) {
                warnings.push_back(w.get<std::string>());
            }
        }
    }
    problems_.setOpened(warnings);
}

bool InspectEditor::validate() {
    if (!store_->availability.gate(tool::project_validate).enabled() || (validateCall_.valid() && validateCall_.pending())) {
        return false;
    }
    const edit::CheckedAt at = checkedAt();
    session::CallSpec spec;
    spec.onDone = [this, at](const api::CallResult& result) {
        if (result.success) {
            problems_.setValidate(result.result, at);
        }
    };
    validateCall_ = client_->call(tool::project_validate, json::object(), std::move(spec));
    return true;
}

void InspectEditor::goTo(const edit::Problem& problem) { goToNote_ = open(problem.target); }

std::string InspectEditor::open(const edit::EditorTarget& target) {
    const edit::GoToPlan plan = edit::planGoTo(target);
    switch (plan.kind) {
    case edit::GoToPlan::Kind::None: return plan.note;
    case edit::GoToPlan::Kind::SelectNode: store_->select({SelectionRef{SelectionRef::Kind::Node, plan.name}}); break;
    case edit::GoToPlan::Kind::SelectLight:
        selectFromOutline(*store_, SelectionRef{SelectionRef::Kind::Light, plan.name}, PickModifier::Replace);
        break;
    case edit::GoToPlan::Kind::SelectEnvironment:
        selectWorld(*store_, WorldSelection{WorldSelection::Kind::Environment, ""});
        break;
    case edit::GoToPlan::Kind::SelectCamera: selectWorld(*store_, WorldSelection{WorldSelection::Kind::Camera, ""}); break;
    case edit::GoToPlan::Kind::FocusParameter: focusPath_ = plan.name; break;
    case edit::GoToPlan::Kind::ShowTab:
        inspect_->showBottom(plan.tab == edit::Section::Timeline ? inspect::InspectWorkspace::Bottom::Timeline
                                                                 : inspect::InspectWorkspace::Bottom::Stems);
        break;
    case edit::GoToPlan::Kind::OpenModulation:
        if (host.openModulation) {
            std::string source;
            std::string target;
            // The pointer names a route by its index in the project's list; the panel finds it by what it connects.
            if (!plan.name.empty() && routesFrom_ != nullptr) {
                if (const auto it = routesFrom_->find("routes"); it != routesFrom_->end() && it->is_array()) {
                    const std::size_t at = static_cast<std::size_t>(std::strtoull(plan.name.c_str(), nullptr, 10));
                    if (at < it->size() && (*it)[at].is_object()) {
                        source = (*it)[at].value("source", std::string{});
                        target = (*it)[at].value("target", std::string{});
                    }
                }
            }
            host.openModulation(source, target);
            return {};
        }
        return plan.note.empty() ? "Routes are edited in Advanced, in the Modulation panel." : plan.note;
    case edit::GoToPlan::Kind::OpenWorkspace:
        if (host.openWorkspace) {
            host.openWorkspace(plan.workspace);
            return {};
        }
        return plan.note.empty() ? "This one is fixed in another workspace." : plan.note;
    }
    return {};
}

void InspectEditor::drawProblems() {
    readOpenedWarnings();
    const edit::CheckedAt at = checkedAt();
    const session::Gate gate = store_->availability.gate(tool::project_validate);
    const bool running = validateCall_.valid() && validateCall_.pending();
    ImGui::BeginDisabled(running);
    if (kit::gatedButton(running ? "Checking..." : "Check Project", gate)) {
        (void)validate();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const std::string counts = edit::countsText(problems_.counts(at), problems_.validated());
    muted(counts);
    if (problems_.validated() && problems_.stale(at)) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted("  The project has changed since this check.");
        ImGui::PopStyleColor();
    }
    if (!gate.enabled() && !gate.reason.empty()) {
        muted(gate.reason + (gate.retry.empty() ? std::string{} : " (" + gate.retry + ")"), true);
    }
    if (!goToNote_.empty()) {
        muted(goToNote_, true);
    }
    ImGui::Separator();
    const std::vector<edit::Problem> list = problems_.problems(at, pointerContext());
    if (list.empty()) {
        muted(problems_.validated() ? "Nothing to fix." : "Press Check Project to look for broken links, missing files and dead routes.", true);
        return;
    }
    const Palette& p = palette();
    if (ImGui::BeginChild("##problems-list", ImVec2(0, 0), false)) {
        // One row per problem (problemRows): the kind and Go to on one line, the sentence and the detail each on their own
        // wrapped line, so nothing runs on beside the next row or off the panel's edge. The route audit is its own group.
        bool header = false;
        int id = 0;
        for (const edit::ProblemRow& row : edit::problemRows(list)) {
            if (row.audit && !header) {
                header = true;
                ImGui::Spacing();
                muted("Route audit: routes that cannot reach the picture, or may not do what they say", true);
            }
            ImGui::PushID(id++);
            const bool error = row.severity == edit::Severity::Error;
            const bool note = row.severity == edit::Severity::Note;
            ImGui::PushStyleColor(ImGuiCol_Text, error ? p.error : note ? p.textMuted : p.warning);
            ImGui::TextUnformatted(error ? kit::icon::kError : note ? kit::icon::kInfo : kit::icon::kWarning);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, row.stale ? p.textDisabled : p.text);
            ImGui::TextUnformatted(row.kind.c_str());
            ImGui::PopStyleColor();
            if (row.goTo) {
                ImGui::SameLine();
                if (ImGui::Button("Go to")) {
                    goTo(list[row.problem]);
                }
                if (ImGui::IsItemHovered() && !list[row.problem].target.say.empty()) {
                    ImGui::SetTooltip("%s", list[row.problem].target.say.c_str());
                }
            }
            ImGui::Indent(18.0f);
            muted(row.message, true);
            if (!row.detail.empty()) {
                kit::MonoScope mono;
                muted(row.detail, true);
            }
            ImGui::Unindent(18.0f);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

} // namespace avgen::ui::workspace
