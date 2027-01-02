#include "ui/workspace/inspect_editor.hpp"

#include "core/log.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/workspace/edit_audio_tab.hpp"
#include "ui/workspace/transport_strip.hpp"
#include "ui/workspace/edit_direction.hpp"
#include "ui/workspace/edit_timeline_tab.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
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
    const kit::Metrics& m = kit::metrics();
    const auto wide = [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; };
    (void)kit::beginRows("##history-list", ImGui::GetContentRegionAvail().y);
    for (std::size_t i = 0; i < history_.rows.size(); ++i) {
        const edit::HistoryRow& row = history_.rows[i];
        ImGui::PushID(static_cast<int>(i));
        const bool future = row.kind == edit::HistoryRow::Kind::Future;
        const edit::JumpGate gate = edit::jumpGate(row, refusal);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (i > 0) {
            dl->AddLine(at, ImVec2(at.x + width, at.y), p.line);
        }
        ImGui::BeginDisabled(!gate.allowed && !row.current);
        if (ImGui::InvisibleButton((row.label + "###row").c_str(), ImVec2(width, m.listRow), ImGuiButtonFlags_EnableNav) && gate.allowed && host.jumpTo) {
            host.jumpTo(row.depth);
            historyRevision_ = ~std::uint64_t{0};
        }
        ImGui::EndDisabled();
        const bool hot = gate.allowed && ImGui::IsItemHovered();
        if (row.current || hot) {
            dl->AddRectFilled(ImVec2(at.x - 6.0f, at.y + 1.0f), ImVec2(at.x + width + 6.0f, at.y + m.listRow), row.current ? p.selected : p.raised, m.radiusMark);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!gate.allowed && !row.current) {
                ui::tooltip("%s", gate.reason.c_str());
            } else if (!row.affectedText.empty()) {
                ui::tooltip("%s", row.affectedText.c_str());
            }
        }
        const float midY = at.y + m.listRow * 0.5f;
        const float author = at.x + std::round(width * 0.47f);
        const char* marker = row.current && row.saved ? "Now, saved" : row.current ? "Now" : row.saved ? "Saved" : "";
        const float right = at.x + width - wide(marker);
        kit::textAt(dl, at.x, midY, kit::ellipsize(row.label, author - at.x - 12.0f, wide), future ? p.textMuted : p.text);
        if (!row.author.empty()) {
            kit::textAt(dl, author, midY, kit::ellipsize(row.author, std::max(1.0f, right - author - 12.0f), wide), row.byAgent ? p.agent : p.textMuted);
        }
        kit::textAt(dl, right, midY, marker, row.current ? p.text : p.textMuted);
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(ImVec2(width, m.listRow - ImGui::GetStyle().ItemSpacing.y));
        ImGui::PopID();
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
    const session::Gate can = running ? session::Gate{session::GateState::Disabled, "Checking now", {}} : gate;
    if (kit::button(running ? "Checking...###check" : "Check project###check", {.width = kit::buttonSize("Check project").x}, can)) {
        (void)validate();
    }
    const bool stale = problems_.validated() && problems_.stale(at);
    std::string counts = edit::countsText(problems_.counts(at), problems_.validated());
    if (stale) {
        counts += ", before the last changes";
    }
    kit::sameLineRight(ImGui::CalcTextSize(counts.c_str()).x);
    kit::row();
    ImGui::PushStyleColor(ImGuiCol_Text, stale ? palette().warning : palette().textMuted);
    ImGui::TextUnformatted(counts.c_str());
    ImGui::PopStyleColor();
    if (!goToNote_.empty()) {
        muted(goToNote_, true);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    const std::vector<edit::Problem> list = problems_.problems(at, pointerContext());
    if (list.empty()) {
        if (problems_.validated()) {
            muted("Nothing to fix.");
        }
        return;
    }
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    (void)kit::beginRows("##problems-list", ImGui::GetContentRegionAvail().y);
    // One row per problem (problemRows): its kind, the sentence beside it, or under it when it is longer than the line, the
    // detail under both, and Go to at the end. The reactions' own check is a group of its own.
    bool header = false;
    bool first = true;
    int id = 0;
    for (const edit::ProblemRow& row : edit::problemRows(list)) {
        if (row.audit && !header) {
            header = true;
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            muted("Reactions that do nothing, or may not do what they say", true);
            first = true;
        }
        ImGui::PushID(id++);
        const ImVec2 from = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (!first) {
            dl->AddLine(from, ImVec2(from.x + width, from.y), p.line);
        }
        first = false;
        const float line = 32.0f;
        const float midY = from.y + line * 0.5f;
        const bool error = row.severity == edit::Severity::Error;
        const bool note = row.severity == edit::Severity::Note;
        kit::markAt(dl, ImVec2(from.x + 8.0f, midY), error ? kit::icon::kError : note ? kit::icon::kInfo : kit::icon::kWarning,
                    error ? p.error : note ? p.textMuted : p.warning);
        const float x = from.x + 24.0f;
        kit::textAt(dl, x, midY, row.kind, row.stale ? p.textDisabled : p.text);
        const kit::ButtonLook go{.kind = kit::ButtonKind::Quiet, .tooltip = list[row.problem].target.say.empty() ? nullptr : list[row.problem].target.say.c_str()};
        const float goWidth = row.goTo ? kit::buttonSize("Go to", go).x : 0.0f;
        const float said = x + ImGui::CalcTextSize(row.kind.c_str()).x + 12.0f;
        const float room = from.x + width - goWidth - 12.0f - said;
        const bool beside = ImGui::CalcTextSize(row.message.c_str()).x <= room && row.message.find('\n') == std::string::npos;
        if (beside) {
            kit::textAt(dl, said, midY, row.message, p.textMuted);
        }
        if (row.goTo) {
            ImGui::SetCursorScreenPos(ImVec2(from.x + width - goWidth, from.y + (line - m.fieldHeight) * 0.5f));
            if (kit::button("Go to", go)) {
                goTo(list[row.problem]);
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(from.x, from.y));
        ImGui::Dummy(ImVec2(width, line - ImGui::GetStyle().ItemSpacing.y));
        if (!row.engine.empty() && ImGui::IsItemHovered()) {
            tooltip("%s", row.engine.c_str());
        }
        ImGui::Indent(24.0f);
        if (!beside) {
            muted(row.message, true);
        }
        if (!row.detail.empty()) {
            kit::MonoScope mono;
            muted(row.detail, true);
        }
        ImGui::Unindent(24.0f);
        if (!beside || !row.detail.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
}

} // namespace avgen::ui::workspace
