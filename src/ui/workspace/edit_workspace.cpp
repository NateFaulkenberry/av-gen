#include "ui/workspace/edit_workspace.hpp"

#include "core/log.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/workspace/edit_audio_tab.hpp"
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
constexpr std::size_t kMaxRows = 60;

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

enum class Glyph { Play, Pause, Stop, StepBack, StepForward, Loop };

void drawGlyph(ImDrawList* list, Glyph glyph, ImVec2 c, float r, ImU32 colour) {
    switch (glyph) {
    case Glyph::Play:
        list->AddTriangleFilled(ImVec2(c.x - r * 0.6f, c.y - r), ImVec2(c.x - r * 0.6f, c.y + r), ImVec2(c.x + r, c.y), colour);
        break;
    case Glyph::Pause:
        list->AddRectFilled(ImVec2(c.x - r * 0.8f, c.y - r), ImVec2(c.x - r * 0.15f, c.y + r), colour);
        list->AddRectFilled(ImVec2(c.x + r * 0.15f, c.y - r), ImVec2(c.x + r * 0.8f, c.y + r), colour);
        break;
    case Glyph::Stop:
        list->AddRectFilled(ImVec2(c.x - r * 0.8f, c.y - r * 0.8f), ImVec2(c.x + r * 0.8f, c.y + r * 0.8f), colour);
        break;
    case Glyph::StepBack:
        list->AddRectFilled(ImVec2(c.x - r * 0.9f, c.y - r * 0.9f), ImVec2(c.x - r * 0.55f, c.y + r * 0.9f), colour);
        list->AddTriangleFilled(ImVec2(c.x + r * 0.8f, c.y - r * 0.9f), ImVec2(c.x + r * 0.8f, c.y + r * 0.9f),
                                ImVec2(c.x - r * 0.35f, c.y), colour);
        break;
    case Glyph::StepForward:
        list->AddRectFilled(ImVec2(c.x + r * 0.55f, c.y - r * 0.9f), ImVec2(c.x + r * 0.9f, c.y + r * 0.9f), colour);
        list->AddTriangleFilled(ImVec2(c.x - r * 0.8f, c.y - r * 0.9f), ImVec2(c.x - r * 0.8f, c.y + r * 0.9f),
                                ImVec2(c.x + r * 0.35f, c.y), colour);
        break;
    case Glyph::Loop:
        list->AddRect(ImVec2(c.x - r * 0.9f, c.y - r * 0.6f), ImVec2(c.x + r * 0.9f, c.y + r * 0.6f), colour, r * 0.5f, 0, 1.6f);
        list->AddTriangleFilled(ImVec2(c.x + r * 0.05f, c.y - r * 0.6f - r * 0.45f), ImVec2(c.x + r * 0.05f, c.y - r * 0.6f + r * 0.45f),
                                ImVec2(c.x + r * 0.55f, c.y - r * 0.6f), colour);
        break;
    }
}

// A small button drawn with a glyph; true when clicked.
bool glyphButton(const char* id, Glyph glyph, const char* tip, bool enabled = true, bool lit = false) {
    const float h = ImGui::GetFrameHeight();
    const ImVec2 size(h * 1.2f, h);
    const ImVec2 lo = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::Button((std::string("##") + id).c_str(), size);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    if (hovered && tip != nullptr) {
        tooltipUnformatted(tip);
    }
    const Palette& p = palette();
    ImU32 colour = lit ? p.accent : (hovered && enabled ? p.text : p.textMuted);
    if (!enabled) {
        colour = p.textDisabled;
    }
    drawGlyph(ImGui::GetWindowDrawList(), glyph, ImVec2(lo.x + size.x * 0.5f, lo.y + size.y * 0.5f), h * 0.24f, colour);
    return clicked;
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
    : client_(&client), store_(&store), inspect_(&inspect), reader_(client), gesture_(client),
      search_(inspect.model().cache()) {}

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
    audio_ = std::make_unique<AudioTab>(env);
    timeline_ = std::make_unique<TimelineTab>(env);
}

// ---- per frame -----------------------------------------------------------------------------------------------------

void EditWorkspace::update(std::chrono::steady_clock::time_point now) {
    now_ = now;
    if (store_->workspace.generation != generation_) {
        // Another project: nothing from the last one is shown (a value from it would be wrong and plausible).
        generation_ = store_->workspace.generation;
        reader_.clear();
        search_.reset();
        problems_.reset();
        focusPath_.clear();
        searchedFor_.clear();
        modulationFocus_.clear();
        routesFrom_ = nullptr;
        routesKey_.reset();
        warningsFrom_ = nullptr;
        history_ = {};
        historyRevision_ = ~std::uint64_t{0};
        seeks_.clear();
        goToNote_.clear();
        rowNote_.clear();
        transportNote_.clear();
        if (audio_ != nullptr) {
            audio_->reset();
            timeline_->reset();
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
    inspect::Visible v;

    // The canvas first, so the world is submitted whatever a panel does afterwards. The gizmo is the world editor's: Edit
    // is the workspace where it is not read-only.
    if (host.drawCanvas) {
        host.drawCanvas([this](const CanvasRect& image) { return inspect_->drawViewportOverlay(image); });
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
    reader_.update(now_, drawnRows_);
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

// What the inspector's parameter feed is aimed at: the selection's own parameters.
void EditWorkspace::aimSearch() {
    const studio::ProjectWorkspaceState& project = store_->workspace.project;
    std::string query;
    std::string group;
    std::string key;
    const SelectionRef& primary = project.selection.primaryRef();
    if (!project.selection.empty() && primary.kind == SelectionRef::Kind::Node) {
        query = "nodes/" + primary.name + "/";
        key = "node:" + primary.name;
    } else if (!project.selection.empty() && primary.kind == SelectionRef::Kind::Light) {
        query = primary.name;
        key = "light:" + primary.name;
    } else if (!project.selection.empty() && primary.kind == SelectionRef::Kind::Camera) {
        group = "camera";
        key = "camera";
    } else if (project.subject.kind == studio::InspectedSubject::Kind::Element && project.subject.element == "environment") {
        group = "env";
        key = "environment";
    } else if (project.subject.kind == studio::InspectedSubject::Kind::Element && project.subject.element == "camera") {
        group = "camera";
        key = "camera";
    }
    if (key == searchedFor_) {
        return;
    }
    searchedFor_ = key;
    search_.setQuery(query, now_);
    search_.setGroup(group, now_);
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
        modulationFocus_ = path;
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

void EditWorkspace::drawValueRows() {
    kit::PropertyRowEnv env;
    env.gesture = &gesture_;
    env.reader = &reader_;
    env.editGate = kit::rowEditGate(store_->availability);
    env.gates.edit = env.editGate;
    env.gates.addKey = store_->availability.gate(tool::sequencer_add_keyframe);
    env.gates.midiAvailable = host.midiAvailable ? host.midiAvailable() : false;
    env.now = now_;
    readRoutes();
    aimSearch();
    search_.update(now_);

    std::vector<std::string> paths;
    if (!focusPath_.empty()) {
        paths.push_back(focusPath_);
    }
    for (const edit::ParamHit& hit : search_.hits()) {
        if (paths.size() >= kMaxRows) {
            break;
        }
        if (hit.path != focusPath_) {
            paths.push_back(hit.path);
        }
    }
    if (paths.empty()) {
        if (search_.pending()) {
            muted("Looking for values...");
        } else if (searchedFor_.empty()) {
            muted("Pick something in the outline or in the picture to see its values.", true);
        } else {
            muted("Nothing here has values to set yet.", true);
        }
        return;
    }
    if (!focusPath_.empty()) {
        muted("Opened from Problems");
    }
    for (const std::string& path : paths) {
        const kit::RowFacts* facts = reader_.facts(path);
        if (facts == nullptr) {
            const std::size_t slash = path.rfind('/');
            muted(slash == std::string::npos ? path : path.substr(slash + 1));
            drawnRows_.push_back(path); // asked for, so the first answer arrives
            continue;
        }
        drawnRows_.push_back(path);
        const kit::PropertyRowResult result = kit::propertyRow(path.c_str(), *facts, env);
        if (result.action) {
            applyRowAction(*result.action, path);
        }
    }
    if (search_.more() && paths.size() < kMaxRows && ImGui::SmallButton("Show more")) {
        search_.loadMore();
    }
    if (search_.matched() > kMaxRows) {
        muted(fmt::format("Showing the first {} of {}. Search every value in Advanced.", kMaxRows, search_.matched()), true);
    }
    if (!rowNote_.empty()) {
        muted(rowNote_, true);
    }
}

void EditWorkspace::drawInspector() {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to edit it.");
        return;
    }
    const studio::ProjectWorkspaceState& project = store_->workspace.project;
    if (project.selection.empty() && project.subject.kind != studio::InspectedSubject::Kind::Element) {
        kit::emptyState(kit::icon::kEdit, "Nothing selected",
                        "Pick something in the outline or click it in the picture. Its values show here.");
        return;
    }
    std::string name;
    std::string kind;
    if (!project.selection.empty()) {
        const SelectionRef& primary = project.selection.primaryRef();
        name = primary.name;
        kind = selectionKindName(primary.kind);
        if (project.selection.size() > 1) {
            kind += fmt::format(" (and {} more)", project.selection.size() - 1);
        }
        if (const auto& facts = inspect_->model().nodeFacts(); facts && facts->name == name && !facts->kind.empty() &&
                                                                primary.kind == SelectionRef::Kind::Node) {
            kind = facts->kind;
        }
    } else {
        name = project.subject.element == "environment" ? "Environment" : project.subject.id;
        kind = project.subject.element;
    }
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(name.c_str());
    }
    ImGui::SameLine();
    muted(kind);
    ImGui::Separator();
    if (const std::string* notice = gesture_.notice(now_)) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(notice->c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    drawValueRows();
}

// ---- the transport strip ---------------------------------------------------------------------------------------------

void EditWorkspace::seek(double seconds) {
    seeks_.want(seconds);
}

void EditWorkspace::drawTransport() {
    if (!store_->session.projectOpen() || !host.transport) {
        muted("Open a project to play it.");
        return;
    }
    // Send the newest wanted position once the last answer is in.
    if (const auto at = seeks_.next(seekCall_.valid() && seekCall_.pending())) {
        seekCall_ = client_->call(tool::sequencer_set_playhead, json{{"seconds", *at}});
    }
    const edit::TransportFacts facts = host.transport();
    const session::Gate seekGate = store_->availability.gate(tool::sequencer_set_playhead);
    const float h = ImGui::GetFrameHeight();
    ImGui::AlignTextToFramePadding();
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), (ImGui::GetWindowHeight() - h) * 0.5f));

    if (facts.playing) {
        if (glyphButton("pause", Glyph::Pause, "Pause (Space)", true, true) && host.pause) {
            host.pause();
        }
    } else if (glyphButton("play", Glyph::Play, "Play (Space)") && host.play) {
        host.play();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("stop", Glyph::Stop, "Stop and go back to the start") && host.stop) {
        host.stop();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("back", Glyph::StepBack, seekGate.enabled() ? "Back one frame" : seekGate.reason.c_str(), seekGate.enabled())) {
        seek(edit::stepTarget(facts.position, -1, facts.fps, facts.duration));
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("forward", Glyph::StepForward, seekGate.enabled() ? "Forward one frame" : seekGate.reason.c_str(),
                    seekGate.enabled())) {
        seek(edit::stepTarget(facts.position, 1, facts.fps, facts.duration));
    }
    ImGui::SameLine(0.0f, 10.0f);
    {
        kit::MonoScope mono;
        const std::string text = edit::positionText({facts.playing, scrubbing_ ? scrubSeconds_ : facts.position, facts.duration});
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text.c_str());
    }
    ImGui::SameLine(0.0f, 10.0f);

    // Loop, rate and volume sit at the right; the scrub bar takes what is left.
    const float rightWidth = h * 1.2f + 10.0f + 62.0f + 10.0f + 90.0f + 8.0f;
    const float barWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - rightWidth);
    {
        const ImVec2 lo = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(!seekGate.enabled() || facts.duration <= 0.0);
        ImGui::InvisibleButton("##scrub", ImVec2(barWidth, h));
        ImGui::EndDisabled();
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        if (!seekGate.enabled() && hovered) {
            kit::gateTooltip(seekGate);
        } else if (facts.duration <= 0.0 && hovered) {
            tooltipUnformatted("This project has no stated length to scrub.");
        }
        if (ImGui::IsItemActive() && seekGate.enabled() && facts.duration > 0.0) {
            const double fraction = (static_cast<double>(ImGui::GetIO().MousePos.x) - lo.x) / std::max(1.0f, barWidth);
            scrubbing_ = true;
            scrubSeconds_ = edit::scrubSeconds(fraction, facts.duration);
            seek(scrubSeconds_);
        } else {
            scrubbing_ = false;
        }
        const Palette& p = palette();
        ImDrawList* list = ImGui::GetWindowDrawList();
        const float midY = lo.y + h * 0.5f;
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(lo.x + barWidth, midY + 2.0f), p.control, 2.0f);
        const double at = scrubbing_ ? scrubSeconds_ : facts.position;
        const float x = lo.x + static_cast<float>(edit::scrubFraction(at, facts.duration)) * barWidth;
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(x, midY + 2.0f), p.accentMuted, 2.0f);
        list->AddCircleFilled(ImVec2(x, midY), 5.0f, p.playhead);
    }
    ImGui::SameLine(0.0f, 10.0f);
    if (glyphButton("loop", Glyph::Loop, facts.loop ? "Looping: playing the piece over and over" : "Loop the piece", true,
                    facts.loop) && host.setLoop) {
        host.setLoop(!facts.loop);
    }
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::SetNextItemWidth(62.0f);
    if (ImGui::BeginCombo("##rate", edit::rateLabel(facts.rate).c_str())) {
        for (const double rate : edit::kRates) {
            if (ImGui::Selectable(edit::rateLabel(rate).c_str(), std::abs(rate - facts.rate) < 1e-6) && host.setRate) {
                host.setRate(rate);
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Playback speed");
    }
    ImGui::SameLine(0.0f, 10.0f);
    float volume = facts.volume;
    ImGui::SetNextItemWidth(90.0f);
    if (ImGui::SliderFloat("##volume", &volume, 0.0f, 1.0f, "vol %.2f") && host.setVolume) {
        host.setVolume(volume);
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Playback volume");
    }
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
        if (!modulationFocus_.empty()) {
            muted("Routes for " + modulationFocus_);
        }
        drawNotYet("Modulation is in Advanced for now", "Routes are made and changed in Advanced, under Modulation.");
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

void EditWorkspace::goTo(const edit::Problem& problem) {
    const edit::EditorTarget& t = problem.target;
    goToNote_.clear();
    if (!t.known) {
        goToNote_ = "This one is not edited in Edit yet. Open Advanced to fix it.";
        return;
    }
    if (t.workspace != edit::Workspace::Edit) {
        goToNote_ = t.say.empty() ? "This one is fixed in another workspace." : t.say;
        return;
    }
    switch (t.section) {
    case edit::Section::Node:
        if (!t.subject.empty()) {
            store_->select({SelectionRef{SelectionRef::Kind::Node, t.subject}});
        } else {
            goToNote_ = "Could not tell which object this is about.";
        }
        break;
    case edit::Section::Light:
        if (!t.subject.empty()) {
            selectFromOutline(*store_, SelectionRef{SelectionRef::Kind::Light, t.subject}, PickModifier::Replace);
        } else {
            goToNote_ = "Could not tell which light this is about.";
        }
        break;
    case edit::Section::Environment:
        selectWorld(*store_, WorldSelection{WorldSelection::Kind::Environment, ""});
        break;
    case edit::Section::Camera:
        selectWorld(*store_, WorldSelection{WorldSelection::Kind::Camera, ""});
        break;
    case edit::Section::Parameters:
        focusPath_ = t.subject;
        break;
    case edit::Section::Modulation: tabWanted_ = EditTab::Modulation; break;
    case edit::Section::Timeline: tabWanted_ = EditTab::Timeline; break;
    case edit::Section::Audio: tabWanted_ = EditTab::Audio; break;
    default:
        goToNote_ = t.say.empty() ? "This one is not edited in Edit yet." : t.say;
        break;
    }
}

void EditWorkspace::drawProblems() {
    readOpenedWarnings();
    const edit::CheckedAt at = checkedAt();
    const session::Gate gate = store_->availability.gate(tool::project_validate);
    const bool running = validateCall_.valid() && validateCall_.pending();
    ImGui::BeginDisabled(running);
    if (kit::gatedButton(running ? "Checking..." : "Check project", gate)) {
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
    if (!goToNote_.empty()) {
        muted(goToNote_, true);
    }
    ImGui::Separator();
    const std::vector<edit::Problem> list = problems_.problems(at, pointerContext());
    if (list.empty()) {
        muted(problems_.validated() ? "Nothing to fix." : "Press Check project to look for broken links, missing files and dead routes.", true);
        return;
    }
    const Palette& p = palette();
    if (ImGui::BeginChild("##problems-list", ImVec2(0, 0), false)) {
        int id = 0;
        for (const edit::Problem& problem : list) {
            ImGui::PushID(id++);
            const bool error = problem.severity == edit::Severity::Error;
            const bool note = problem.severity == edit::Severity::Note;
            ImGui::PushStyleColor(ImGuiCol_Text, error ? p.error : note ? p.textMuted : p.warning);
            ImGui::TextUnformatted(error ? kit::icon::kError : note ? kit::icon::kInfo : kit::icon::kWarning);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, problem.stale ? p.textDisabled : p.text);
            ImGui::TextUnformatted(problem.message.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (problem.target.known && ImGui::SmallButton("Go to")) {
                goTo(problem);
            }
            if (ImGui::IsItemHovered() && !problem.target.say.empty()) {
                ImGui::SetTooltip("%s", problem.target.say.c_str());
            }
            if (!problem.pointer.empty()) {
                kit::MonoScope mono;
                muted(fmt::format("    {} {}{}", problem.code, problem.pointer, problem.stale ? "  (older check)" : ""));
            } else {
                muted("    " + problem.code);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

} // namespace avgen::ui::workspace
