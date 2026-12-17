#include "ui/workspace/edit_workspace.hpp"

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

constexpr const char* kOutlineWindow = "Outline###edit.outline";
constexpr const char* kInspectorWindow = "Inspector###edit.inspector";
constexpr const char* kTransportWindow = "Transport###edit.transport";
constexpr const char* kTabWindows[] = {"Timeline###edit.timeline", "Modulation###edit.modulation", "Audio###edit.audio",
                                       "History###edit.history", "Problems###edit.problems"};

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

bool beginRegion(const char* name, bool* visible, ImGuiDockNodeFlags extra = 0) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoWindowMenuButton | extra;
    ImGui::SetNextWindowClass(&cls);
    const bool open = ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse);
    if (visible != nullptr) {
        *visible = open && !ImGui::IsWindowCollapsed();
    }
    return open;
}

} // namespace

const char* editTabName(EditTab tab) {
    switch (tab) {
    case EditTab::Timeline: return "Timeline";
    case EditTab::Modulation: return "Modulation";
    case EditTab::Audio: return "Audio";
    case EditTab::History: return "History";
    case EditTab::Problems: return "Problems";
    }
    return "";
}

EditWorkspace::EditWorkspace(session::SessionClient& client, studio::StudioStore& store, inspect::InspectWorkspace& inspect)
    : client_(&client), store_(&store), inspect_(&inspect), transport_(client, store), reader_(client), gesture_(client),
      search_(inspect.model().cache(), 100), typed_(inspect.model().cache()),
      modulation_(client, store, inspect.model().cache()), documentEditor_(client) {}

EditWorkspace::~EditWorkspace() = default;

void EditWorkspace::showTimelineList(const std::string& name) {
    ensureTabs();
    timeline_->showList(name);
}

void EditWorkspace::ensureTabs() {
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

void EditWorkspace::update(std::chrono::steady_clock::time_point now) {
    now_ = now;
    if (store_->workspace.generation != generation_) {
        // Another project: nothing from the last one is shown (a value from it would be wrong and plausible).
        generation_ = store_->workspace.generation;
        reader_.clear();
        search_.reset();
        typed_.reset();
        searchBuf_[0] = 0;
        browseGroup_.clear();
        lightOp_ = {};
        lightNote_.clear();
        renameFor_.clear();
        problems_.reset();
        focusPath_.clear();
        searchedFor_.clear();
        modulation_.reset();
        routesFrom_ = nullptr;
        routesKey_.reset();
        warningsFrom_ = nullptr;
        history_ = {};
        historyRevision_ = ~std::uint64_t{0};
        transport_.reset();
        goToNote_.clear();
        rowNote_.clear();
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

edit::CheckedAt EditWorkspace::checkedAt() const {
    return {store_->session.generation, store_->session.revisions.project};
}

edit::PointerContext EditWorkspace::pointerContext() const {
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

// ---- layout --------------------------------------------------------------------------------------------------------

void EditWorkspace::buildLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID centre = dockspace;
    ImGuiID left = 0;
    ImGuiID right = 0;
    ImGuiID bottom = 0;
    ImGuiID strip = 0;
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.27f, &bottom, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.19f, &left, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.30f, &right, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.07f, &strip, &centre);
    ImGui::DockBuilderDockWindow(kOutlineWindow, left);
    ImGui::DockBuilderDockWindow(kInspectorWindow, right);
    ImGui::DockBuilderDockWindow("Viewport###edit.canvas", centre);
    ImGui::DockBuilderDockWindow(kTransportWindow, strip);
    for (const char* name : kTabWindows) {
        ImGui::DockBuilderDockWindow(name, bottom);
    }
    ImGui::DockBuilderFinish(dockspace);
}

void EditWorkspace::draw(ImGuiID dockspace, bool rebuildLayout) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    if (rebuildLayout || node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0)) {
        buildLayout(dockspace);
    }
    store_->syncSelection();
    inspect_->syncOutlineSelection();
    drawnRows_.clear();
    extraPolls_.clear();
    inspect::Visible v;

    // The canvas first, so the world is submitted whatever a panel does afterwards. The gizmo is the world editor's: Edit
    // is the workspace where it is not read-only.
    if (host.drawCanvas) {
        host.drawCanvas([this](const CanvasRect& image) {
            inspect_->hostedInEdit = true;
            const bool over = inspect_->drawViewportOverlay(image);
            inspect_->hostedInEdit = false;
            return over;
        });
    }
    bool shown = false;
    if (beginRegion(kOutlineWindow, &shown)) {
        v.outline = shown;
        if (shown) {
            inspect_->drawOutlinePanel();
        }
    }
    ImGui::End();
    if (const auto wanted = inspect_->takeBottomWanted(); wanted && *wanted == inspect::InspectWorkspace::Bottom::Stems) {
        tabWanted_ = EditTab::Audio; // "Audio stems" in the outline
    }
    if (beginRegion(kInspectorWindow, &shown)) {
        v.inspector = shown;
        if (shown) {
            drawInspector();
        }
    }
    ImGui::End();
    if (beginRegion(kTransportWindow, &shown, ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoResize)) {
        drawTransport();
    }
    ImGui::End();
    for (std::size_t i = 0; i < std::size(kTabWindows); ++i) {
        const EditTab tab = static_cast<EditTab>(i);
        if (tabWanted_ && *tabWanted_ == tab) {
            ImGui::SetNextWindowFocus();
        }
        if (beginRegion(kTabWindows[i], &shown) && shown) {
            tab_ = tab;
            drawBottomTab(tab);
        }
        ImGui::End();
    }
    tabWanted_.reset();
    inspect_->noteVisible(v);
    // The rows drawn this frame are the only ones read; none drawn, none read.
    std::vector<std::string> polled = drawnRows_;
    polled.insert(polled.end(), extraPolls_.begin(), extraPolls_.end());
    reader_.update(now_, polled);
}

// ---- the inspector host ----------------------------------------------------------------------------------------------

void EditWorkspace::readRoutes() {
    const session::ReadCache::Read r = inspect_->model().cache().read(tool::modulation_list, json::object(), session::Refetch::OnProject);
    const session::RevisionKey key = inspect_->model().cache().key();
    if (r.value == nullptr || (r.value == routesFrom_ && (!r.fresh || routesKey_ == key))) {
        return;
    }
    routesFrom_ = r.value;
    routesKey_ = r.fresh ? std::optional<session::RevisionKey>(key) : std::nullopt;
    std::map<std::string, int, std::less<>> counts;
    if (const auto it = r.value->find("routes"); it != r.value->end() && it->is_array()) {
        for (const json& route : *it) {
            if (route.contains("target") && route.at("target").is_string()) {
                ++counts[route.at("target").get<std::string>()];
            }
        }
    }
    reader_.setRoutes(std::move(counts));
}

void EditWorkspace::applyRowAction(kit::RowAction action, const std::string& path) {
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
        modulation_.focus(path);
        tabWanted_ = EditTab::Modulation;
        break;
    case kit::RowAction::AddKey: {
        const double at = host.transport ? host.transport().position : 0.0;
        keyCall_ = client_->call(tool::sequencer_add_keyframe, json{{"target", path}, {"time", at}});
        rowNote_ = fmt::format("Added a key at {}.", edit::clockText(at));
        break;
    }
    case kit::RowAction::Reset:
        break; // the row's own reset button resets through the gesture
    }
}

// ---- the transport strip ---------------------------------------------------------------------------------------------

void EditWorkspace::seek(double seconds) { transport_.seek(seconds); }

void EditWorkspace::drawTransport() {
    transport_.draw({host.transport, host.play, host.pause, host.stop, host.setLoop, host.setRate, host.setVolume});
}

// ---- the bottom tabs -------------------------------------------------------------------------------------------------

void EditWorkspace::drawNotYet(const char* what, const char* where) {
    kit::emptyState(kit::icon::kEdit, what, where);
    if (host.openAdvanced) {
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetContentRegionAvail().x - 150.0f) * 0.5f));
        if (ImGui::Button("Open Advanced", ImVec2(150.0f, 0.0f))) {
            host.openAdvanced();
        }
    }
}

void EditWorkspace::drawBottomTab(EditTab tab) {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to edit it.");
        return;
    }
    switch (tab) {
    case EditTab::Timeline:
        ensureTabs();
        timeline_->draw(now_, host.transport ? host.transport().duration : 0.0);
        break;
    case EditTab::Modulation:
        modulation_.draw(now_);
        break;
    case EditTab::Audio:
        ensureTabs();
        audio_->draw(now_);
        break;
    case EditTab::History: drawHistory(); break;
    case EditTab::Problems: drawProblems(); break;
    }
}

void EditWorkspace::refreshHistory() {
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

void EditWorkspace::drawHistory() {
    if (edits == nullptr) {
        muted("No edit history in this session.");
        return;
    }
    refreshHistory();
    if (history_.empty()) {
        kit::emptyState(kit::icon::kUndo, "Nothing changed yet",
                        "Every change you or Claude make appears here. Click one to go back to it.");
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

void EditWorkspace::readOpenedWarnings() {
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

bool EditWorkspace::validate() {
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

void EditWorkspace::goTo(const edit::Problem& problem) { goToNote_ = open(problem.target); }

std::string EditWorkspace::open(const edit::EditorTarget& target) {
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
        tabWanted_ = plan.tab == edit::Section::Modulation ? EditTab::Modulation
                     : plan.tab == edit::Section::Timeline ? EditTab::Timeline
                                                           : EditTab::Audio;
        break;
    case edit::GoToPlan::Kind::OpenWorkspace:
        if (host.openWorkspace) {
            host.openWorkspace(plan.workspace);
            return {};
        }
        return plan.note.empty() ? "This one is fixed in another workspace." : plan.note;
    }
    return {};
}

void EditWorkspace::drawProblems() {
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
                if (ImGui::SmallButton("Go to")) {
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
