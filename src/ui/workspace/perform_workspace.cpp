#include "ui/workspace/perform_workspace.hpp"

#include "app/engine.hpp"
#include "params/parameter.hpp"
#include "ui/live_tempo_row.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/projection_button.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>
#include <implot.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace avgen::ui::workspace {

namespace {
constexpr float kGraphHeight = 190.0f; // the frame graph at its smallest

constexpr const char* kBodyWindow = "Perform###perform.body";
constexpr const char* kGoLiveSheet = "Go live###perform.golive";
constexpr const char* kQuestionSheet = "The show has ended###perform.rides";
constexpr const char* kTakesPopup = "###perform.takes.list";
constexpr const char* kGoLiveModal = "perform.golive";
constexpr const char* kQuestionModal = "perform.rides";

void muted(std::string_view text, bool wrap = true) {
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

void heading(std::string_view text) {
    kit::StrongScope strong;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

ImU32 toneColour(studio::Tone t) {
    const Palette& p = palette();
    switch (t) {
    case studio::Tone::Good: return p.success;
    case studio::Tone::Warn: return p.warning;
    case studio::Tone::Off: return p.textDisabled;
    case studio::Tone::Normal: break;
    }
    return p.text;
}

void toned(studio::Tone t, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, toneColour(t));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
}

const char* actionLabel(studio::GoLiveAction a) {
    switch (a) {
    case studio::GoLiveAction::SaveAndGoLive: return "Save and go live";
    case studio::GoLiveAction::GoLiveUnsaved: return "Go live unsaved";
    case studio::GoLiveAction::Wait: return "Wait";
    case studio::GoLiveAction::StopKeep: return "Stop and keep";
    case studio::GoLiveAction::StopUndo: return "Stop and undo";
    case studio::GoLiveAction::Confirm: return "Go live";
    case studio::GoLiveAction::Cancel: return "Cancel";
    case studio::GoLiveAction::ReactSong: return "The song";
    case studio::GoLiveAction::ReactInput: return "My live input";
    }
    return "";
}

} // namespace

// ---- entering and leaving ----------------------------------------------------------------------------------------------

studio::GoLiveFacts PerformWorkspace::goLiveFacts() const {
    studio::GoLiveFacts facts = studio::GoLiveFacts::from(*store_);
    if (host.songAnswer) {
        facts.songAnswer = host.songAnswer();
    }
    return facts;
}

void PerformWorkspace::requestGoLive() {
    if (store_->workspace.current == shell::WorkspaceId::Perform) {
        return; // a tap of the chord inside Perform means nothing: leaving is a deliberate hold
    }
    gate_.begin(goLiveFacts());
    sheetWanted_ = true;
    if (gate_.alreadyLive()) {
        sheetWanted_ = false;
        (void)store_->setWorkspace(shell::WorkspaceId::Perform);
    }
}

void PerformWorkspace::leave() {
    if (!controller_->active()) {
        return;
    }
    controller_->leave();
    ended();
}

void PerformWorkspace::perform(const studio::GoLiveStep& step) {
    switch (step.kind) {
    case studio::GoLiveStep::Kind::None: return;
    case studio::GoLiveStep::Kind::Save:
    case studio::GoLiveStep::Kind::SetViewFull: {
        if (!step.tool) {
            return;
        }
        const bool save = step.kind == studio::GoLiveStep::Kind::Save;
        session::CallSpec spec;
        spec.route = session::Route::Inline;
        spec.onDone = [this, save](const api::CallResult& r) {
            const std::string why = r.success ? std::string() : (r.error ? r.error->message : std::string());
            perform(save ? gate_.saveFinished(r.success, why) : gate_.viewSet(r.success, why));
        };
        (void)client_->call(*step.tool, step.arguments, std::move(spec));
        return;
    }
    case studio::GoLiveStep::Kind::StopTask: {
        const bool ok = host.stopTask ? host.stopTask(step.keepChanges) : false;
        perform(gate_.taskStopped(ok, ok ? std::string() : std::string("the task could not be stopped")));
        return;
    }
    case studio::GoLiveStep::Kind::EnterPerformance:
        if (const std::optional<bool> input = gate_.reactsToInput(); input && host.answerSong) {
            host.answerSong(*input);
        }
        (void)controller_->enter();
        begin();
        (void)store_->setWorkspace(shell::WorkspaceId::Perform);
        gate_.entered();
        sheetWanted_ = false;
        return;
    }
}

void PerformWorkspace::begin() {
    if (live_) {
        return;
    }
    live_ = true;
    afterShow_ = {};
    rides_.begin(*port_);
    port_->quiet = true; // rides do not mark the project unsaved
    const studio::MonitorInputs in = host.monitorInputs ? host.monitorInputs() : studio::MonitorInputs{};
    monitor_.beginShow(in.controllerMissedDeadlines, now_);
}

void PerformWorkspace::ended() {
    if (!live_) {
        return;
    }
    live_ = false;
    for (const params::PerformControl& c : port_->projectControls()) {
        if (c.kind == params::PerformControlKind::Button) {
            (void)port_->writeProject(c.parameter, 0.0); // one still held down
        }
    }
    port_->quiet = false;
    closeTakes();
    if (store_->workspace.current == shell::WorkspaceId::Perform) {
        shell::LandingContext ctx;
        ctx.event = shell::LandingEvent::ReturnedFromPerform;
        ctx.manualOnly = store_->prefs.manualOnly;
        ctx.leftForPerform = store_->workspace.leftForPerform;
        if (const auto it = store_->prefs.lastWorkspaceByProject.find(store_->session.project.file);
            it != store_->prefs.lastWorkspaceByProject.end()) {
            ctx.lastForProject = it->second;
        }
        const shell::WorkspaceId target = host.land ? host.land(ctx) : shell::defaultLanding(ctx);
        if (!store_->setWorkspace(target)) {
            (void)store_->setWorkspace(shell::WorkspaceId::Advanced);
        }
    }
    const studio::RideQuestion q = studio::rideQuestion(rides_.changes(*port_));
    if (q.asked()) {
        question_ = q;
    } else {
        rides_.end();
    }
}

void PerformWorkspace::keepRides() {
    if (host.noteKept) {
        host.noteKept();
    }
    question_.reset();
    rides_.end();
}

void PerformWorkspace::putRidesBack() {
    const bool quiet = port_->quiet;
    port_->quiet = true; // putting values back is not an edit either
    rides_.putBack(*port_);
    port_->quiet = quiet;
    question_.reset();
    rides_.end();
}

// ---- every frame ---------------------------------------------------------------------------------------------------------

void PerformWorkspace::update(studio::Clock::time_point /*now*/, double dtSeconds) {
    dt_ = dtSeconds;
    now_ += dtSeconds;
    (void)controller_->sync();
    const bool on = controller_->active();
    if (on && !live_) {
        begin(); // something else turned it on: the same bookkeeping
    } else if (!on && live_) {
        ended();
    } else if (on && store_->workspace.current != shell::WorkspaceId::Perform &&
               gate_.state() != studio::GoLiveState::Entering) {
        leave(); // the show is Perform's; with Studio somewhere else it is over
    }
    if (!gate_.finished() && gate_.state() != studio::GoLiveState::Idle) {
        perform(gate_.update(goLiveFacts()));
    } else if (gate_.finished()) {
        sheetWanted_ = false;
    }
    // Perform with no show behind it: Studio landed here by itself (the command line's --workspace perform). It goes
    // through the gate like any entry; with something to decide, the sheet cannot open over Perform, so the person is put
    // back where they were and the sheet opens there.
    if (store_->workspace.current != shell::WorkspaceId::Perform) {
        strayHandled_ = false;
    } else if (!on && !live_ && gate_.state() != studio::GoLiveState::Entering) {
        const bool inFlight = gate_.state() == studio::GoLiveState::Saving ||
                              gate_.state() == studio::GoLiveState::StoppingTask ||
                              gate_.state() == studio::GoLiveState::SwitchingView;
        if (!strayHandled_) {
            strayHandled_ = true;
            gate_.begin(goLiveFacts());
            sheetWanted_ = true;
            if (gate_.canConfirm()) {
                perform(gate_.choose(studio::GoLiveAction::Confirm));
            }
        }
        if (!inFlight && !live_ && !controller_->active() && !(gate_.state() == studio::GoLiveState::Done)) {
            shell::LandingContext ctx;
            ctx.event = shell::LandingEvent::ReturnedFromPerform;
            ctx.manualOnly = store_->prefs.manualOnly;
            ctx.leftForPerform = store_->workspace.leftForPerform;
            const shell::WorkspaceId target = host.land ? host.land(ctx) : shell::defaultLanding(ctx);
            if (!store_->setWorkspace(target)) {
                (void)store_->setWorkspace(shell::WorkspaceId::Advanced);
            }
        }
    }
    if (afterShow_ && !live_ && !question_) {
        std::exchange(afterShow_, {})(); // the take pressed over Perform, now that the show is over
    }
    if (live_ && host.monitorInputs) {
        monitor_.update(host.monitorInputs(), now_);
    }
}

// ---- the body --------------------------------------------------------------------------------------------------------------

void PerformWorkspace::draw(ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoDockingSplit;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    if (ImGui::Begin(kBodyWindow, nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar)) {
        view_ = monitor_.view(FrameSeries::Frame, 10.0);
        drawHeader();
        ImGui::Separator();
        const float total = ImGui::GetContentRegionAvail().x;
        const float controlsWidth = std::clamp(total * 0.34f, 300.0f, 460.0f);
        if (ImGui::BeginChild("##perform.monitor", ImVec2(total - controlsWidth - 12.0f, 0.0f), ImGuiChildFlags_None)) {
            const float columnHeight = ImGui::GetContentRegionAvail().y;
            drawMonitor(columnHeight);
            askLiveRoom(columnHeight);
        }
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("##perform.controls", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
            drawControls();
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void PerformWorkspace::drawHeader() {
    const Palette& p = palette();
    kit::chip("perform", "PERFORM", p.live, IM_COL32_WHITE, "Performance mode is on: an audience may be watching.");
    ImGui::SameLine();
    std::string reasons;
    for (const std::string& r : store_->show.reasons) {
        reasons += (reasons.empty() ? "" : " · ") + r;
    }
    muted(reasons.empty() ? "SHOW" : "SHOW · " + reasons, false);
    drawRecord();
    // Right: the chord's hint and the button.
    const std::string hint = "or hold Cmd+Shift+L";
    const float buttonWidth = ImGui::CalcTextSize("Leave Perform").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    const float hintWidth = ImGui::CalcTextSize(hint.c_str()).x;
    const float projectionWidth =
        std::max(ImGui::CalcTextSize("Start projection").x, ImGui::CalcTextSize("Stop projection").x) +
        ImGui::GetStyle().FramePadding.x * 2.0f;
    constexpr float kApart = 32.0f; // Stop and Leave are not neighbours
    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 16.0f,
                             ImGui::GetWindowWidth() - projectionWidth - kApart - buttonWidth - hintWidth -
                                 ImGui::GetStyle().ItemSpacing.x * 2.0f - ImGui::GetStyle().WindowPadding.x));
    drawProjectionButton(projectionWidth);
    ImGui::SameLine(0.0f, kApart);
    muted(hint, false);
    ImGui::SameLine();
    if (ImGui::Button("Leave Perform")) {
        leave();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Turn performance mode off and go back to where you were. The Escape key does nothing here.");
    }
    // The held chord: Cmd (or Ctrl) + Shift + L, held. A tap is nothing.
    const ImGuiIO& io = ImGui::GetIO();
    const bool down = (io.KeySuper || io.KeyCtrl) && io.KeyShift && ImGui::IsKeyDown(ImGuiKey_L);
    if (chord_.update(down, dt_)) {
        leave();
        return;
    }
    if (chord_.holding()) {
        const ImVec2 at = ImGui::GetWindowPos();
        const float w = ImGui::GetWindowWidth();
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x, at.y), ImVec2(at.x + w * static_cast<float>(chord_.progress()), at.y + 3.0f),
                                                  p.live);
    }
}

// Record and Stop (ADR-3336): always here, a click or Cmd+Shift+R each way. What it shows is the operator's only.
void PerformWorkspace::drawRecord() {
    if (!host.recordFacts || !host.toggleRecord) {
        return;
    }
    const RecordFacts f = host.recordFacts();
    const Palette& p = palette();
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::BeginDisabled(!f.recording && !f.refusal.empty());
    const float width = ImGui::CalcTextSize("Record").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    if (ImGui::Button(f.recording ? "Stop###perform.record" : "Record###perform.record", ImVec2(width, 0.0f))) {
        host.toggleRecord();
    }
    ImGui::EndDisabled();
    drawTakes(f.recording);
    ImGui::SameLine();
    if (f.recording) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.live);
        ImGui::TextUnformatted(kit::icon::kDot);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (f.countIn > 0.0) {
            ImGui::TextUnformatted(fmt::format("Starting in {}", static_cast<int>(std::ceil(f.countIn))).c_str());
            ImGui::SameLine();
        }
        ImGui::TextUnformatted(f.status.c_str());
        ImGui::SameLine();
        if (f.noSound) {
            muted("No sound", false);
        } else {
            recordMeter_.step(std::clamp(static_cast<double>(f.level), 0.0, 1.0), dt_, kit::kMeterFallPerSecond); // ADR-3445
            ImGui::ProgressBar(static_cast<float>(recordMeter_.value), ImVec2(60.0f, ImGui::GetFontSize() * 0.6f), "");
        }
    } else if (!f.refusal.empty()) {
        muted(f.refusal, false);
    } else if (!f.notice.empty()) {
        muted(f.notice, false);
    } else if (f.noSound) {
        muted("No audio input: no sound", false);
    }
}

// Show setup's list, over Perform. Looking at it, renaming and deleting touch nothing of the show; Play and Render...
// leave Perform the way its own button does, and run once the question that asks is answered.
void PerformWorkspace::drawTakes(bool recording) {
    ImGui::SameLine();
    ImGui::BeginDisabled(recording);
    if (ImGui::Button("Takes###perform.takes")) {
        takes_.reset();
        ImGui::OpenPopup(kTakesPopup);
    }
    ImGui::EndDisabled();
    if (recording && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Stop recording to open the takes.");
    }
    if (recording) {
        closeTakes();
        return;
    }
    const ImVec2 corner(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + 4.0f);
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(corner, ImGuiCond_Always);
    const float takesWidth = std::min(440.0f, view->WorkSize.x);
    ImGui::SetNextWindowSizeConstraints(ImVec2(takesWidth, 0.0f), ImVec2(takesWidth, view->WorkSize.y * 0.6f));
    if (!ImGui::BeginPopup(kTakesPopup)) {
        return;
    }
    takesPopup_ = ImGui::GetCurrentWindow()->PopupId;
    bool leaving = false;
    TakesHost list = host.takes;
    list.playTake = [this, &leaving](const std::string& name) {
        const std::string why = host.playRefusal ? host.playRefusal() : std::string();
        if (why.empty()) {
            afterShow_ = [this, name] {
                const std::string problem = host.takes.playTake ? host.takes.playTake(name) : std::string();
                if (!problem.empty() && host.say) {
                    host.say(problem);
                }
            };
            leaving = true;
        }
        return why;
    };
    list.renderTake = [this, &leaving](const std::string& name) {
        afterShow_ = [this, name] {
            if (host.takes.renderTake) {
                host.takes.renderTake(name);
            }
        };
        leaving = true;
    };
    takes_.draw(list);
    if (leaving) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (leaving) {
        leave();
    }
}

// With the question it may be asking. Perform is not drawn once it is left, so nothing else would close them.
void PerformWorkspace::closeTakes() {
    takes_.reset();
    const ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx == nullptr) {
        return;
    }
    for (int i = 0; i < ctx->OpenPopupStack.Size; ++i) {
        const ImGuiWindow* window = ctx->OpenPopupStack[i].Window;
        if (window != nullptr && window->PopupId == takesPopup_ && takesPopup_ != 0) {
            ImGui::ClosePopupToLevel(i, false);
            return;
        }
    }
}

// ADR-3343: Start and Stop are each a click.
void PerformWorkspace::drawProjectionButton(float width) {
    if (!host.projecting || !host.startProjection || !host.stopProjection) {
        return;
    }
    const bool active = host.projecting();
    const bool usable = !host.canProject || host.canProject();
    ImGui::BeginDisabled(!active && !usable);
    const bool clicked = projectionButton(active, ImVec2(width, 0.0f));
    ImGui::EndDisabled();
    if (clicked) {
        active ? host.stopProjection() : host.startProjection();
    }
}

// The graph takes what the column has over the monitor's own lines.
void PerformWorkspace::drawMonitor(float columnHeight) {
    const studio::MonitorView& v = view_;
    const float top = ImGui::GetCursorPosY();
    heading("Monitor");
    // On the heading's own line, so nothing moves when it comes and goes.
    playingShown_ = host.playingLine ? host.playingLine() : std::string();
    if (!playingShown_.empty()) {
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, palette().held);
        ImGui::TextUnformatted(playingShown_.c_str());
        ImGui::PopStyleColor();
    }
    const float graphHeight = std::max(kGraphHeight, columnHeight - belowGraph_);
    if (ImPlot::BeginPlot("##perform.graph", ImVec2(-1, graphHeight), ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect |
                                                                  ImPlotFlags_NoMouseText)) {
        ImPlot::SetupAxes("seconds ago", "ms", ImPlotAxisFlags_None, ImPlotAxisFlags_None);
        ImPlot::SetupAxesLimits(-v.graphSeconds, 0.0, 0.0, std::max(v.graph.peak, v.frameBudgetMs) * 1.15, ImPlotCond_Always);
        if (!v.graph.xs.empty()) {
            ImPlot::PlotLine("frame", v.graph.xs.data(), v.graph.ys.data(), static_cast<int>(v.graph.xs.size()));
        }
        const double bx[2] = {-v.graphSeconds, 0.0};
        const double by[2] = {v.frameBudgetMs, v.frameBudgetMs};
        ImPlot::PlotLine("budget", bx, by, 2);
        if (!v.graph.missX.empty()) {
            // The theme's warning colour, as everywhere else over-budget is drawn (ImPlot's own cycle made it green).
            const ImVec4 warn = ImGui::ColorConvertU32ToFloat4(palette().warning);
            const ImPlotSpec spec(ImPlotProp_Marker, ImPlotMarker_Circle, ImPlotProp_MarkerSize, 4.0f,
                                  ImPlotProp_MarkerFillColor, warn, ImPlotProp_MarkerLineColor, warn,
                                  ImPlotProp_FillColor, warn, ImPlotProp_LineColor, warn); // the legend swatch too
            ImPlot::PlotScatter("over budget", v.graph.missX.data(), v.graph.missY.data(),
                                static_cast<int>(v.graph.missX.size()), spec);
        }
        ImPlot::EndPlot();
    }
    ImGui::TextUnformatted(v.frame.empty() ? "no frames yet" : v.frame.c_str());
    ImGui::SameLine();
    toned(v.gpuTone, v.gpu);
    if (!v.headroom.empty()) {
        ImGui::SameLine();
        toned(v.headroomTone, v.headroom);
    }
    ImGui::Spacing();
    toned(v.rungTone, v.rung);
    if (!v.rungReadOnly) {
        ImGui::SameLine();
        rungChoice_ = v.rungChoice;
        const kit::Segment seg[] = {{"Auto"}, {"Ultra"}, {"High"}, {"Medium"}, {"Low"}, {"Emergency"}};
        const int c = kit::segmented("rung", seg, 6, static_cast<int>(v.rungChoice));
        if (c >= 0 && host.setRung) {
            host.setRung(static_cast<std::size_t>(c));
        }
    } else {
        ImGui::SameLine();
        muted("set on the command line", false);
    }
    if (!v.rungNote.empty()) {
        muted(v.rungNote);
    }
    toned(v.droppedTone, v.droppedText);
    toned(v.even.tone, v.even.text);
    if (!v.unevenText.empty()) {
        muted(v.unevenText, false);
    }
    ImGui::Separator();
    toned(v.midi.tone, v.midi.text);
    toned(v.osc.tone, v.osc.text);
    toned(v.audio.tone, v.audio.text);
    muted(v.latency, false);
    if (!v.analysis.empty()) {
        muted(v.analysis, false);
    }
    belowGraph_ = ImGui::GetCursorPosY() - top - graphHeight;
}

void PerformWorkspace::drawSetList() {
    heading("Set list");
    const studio::SetListView view = host.setList ? host.setList() : studio::SetListView{};
    if (view.rows.empty()) {
        muted(view.empty.empty() ? std::string(studio::kSetListEmpty) : view.empty);
        ImGui::Spacing();
        return;
    }
    for (const studio::SetListRow& row : view.rows) {
        ImGui::PushID(row.index);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, row.current ? palette().live : palette().textMuted);
        ImGui::TextUnformatted(row.current ? kit::icon::kDot : "");
        ImGui::PopStyleColor();
        ImGui::SameLine(24.0f);
        ImGui::TextUnformatted(fmt::format("{}  {}", row.index + 1, row.name).c_str());
        const float cueWidth = ImGui::CalcTextSize("Cue").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                 ImGui::GetContentRegionMax().x - cueWidth));
        ImGui::BeginDisabled(!row.canCue);
        if (ImGui::Button("Cue") && host.cue) {
            host.cue(row.index);
        }
        ImGui::EndDisabled();
        if (!row.status.empty()) {
            ImGui::Indent(18.0f);
            toned(row.tone, row.status);
            ImGui::Unindent(18.0f);
        }
        ImGui::PopID();
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(!view.canPrev);
    if (ImGui::Button("Previous") && host.step) {
        host.step(-1);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!view.canNext);
    if (ImGui::Button("Next") && host.step) {
        host.step(1);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    muted("Page Up / Page Down, or a MIDI program change", false);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
}

// ADR-3343: the room the live target is sized for: the column's width, and its height under a monitor whose graph is
// at its smallest, so the show is drawn at one size however tall the graph is on screen.
void PerformWorkspace::askLiveRoom(float columnHeight) {
    if (!host.liveRoom) {
        return;
    }
    const float overhead = ImGui::GetTextLineHeightWithSpacing() * 2.0f + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = columnHeight - belowGraph_ - kGraphHeight - overhead;
    if (width >= 80.0f && height >= 45.0f) {
        host.liveRoom(width, height);
    }
}

void PerformWorkspace::drawControls() {
    drawSetList();
    heading("Live input");
    muted(studio::kNotUndoneLabel, false);
    ImGui::Spacing();
    drawLiveTempo(port_->engine()); // ADR-3359
    ImGui::Spacing();
    for (const studio::PerformerState& s : controls_.read()) {
        const studio::PerformerSpec& spec = studio::performerSpec(s.id);
        ImGui::PushID(spec.label);
        ImGui::AlignTextToFramePadding();
        muted(spec.label, false);
        ImGui::SameLine(96.0f);
        ImGui::BeginDisabled(!s.available);
        float n = static_cast<float>(s.normalized);
        ImGui::SetNextItemWidth(-64.0f);
        const std::string text = s.available ? s.text : std::string("not in this project");
        if (ImGui::SliderFloat("##v", &n, 0.0f, 1.0f, text.c_str(), ImGuiSliderFlags_NoRoundToFormat)) {
            (void)controls_.setNormalized(s.id, static_cast<double>(n));
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip("%s", spec.hint);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset")) {
            controls_.reset(s.id);
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    if (ImGui::Button("Reset All")) {
        controls_.resetAll();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("Every control above back to its default (gain 0 dB, smoothing 1x, the response at neutral).");
    }
    drawProjectControls();
    ImGui::Spacing();
    // F-10: one line about the assistant. No button: it resumes from Create, after Perform.
    const std::string line = studio::performAgentLine(store_->agents);
    if (!line.empty()) {
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, palette().waiting);
        ImGui::TextUnformatted(kit::icon::kHeld);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted(line.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", studio::kAgentResumeHint);
        }
    }
}

void PerformWorkspace::drawProjectControls() {
    const std::vector<params::PerformControl> controls = port_->projectControls();
    if (controls.empty()) {
        return;
    }
    ImGui::Spacing();
    heading("Project controls");
    for (const params::PerformControl& c : controls) {
        const std::optional<double> now = port_->readProject(c.parameter);
        const auto write = [&](float v) { (void)port_->writeProject(c.parameter, static_cast<double>(v)); };
        float v = static_cast<float>(now.value_or(0.0));
        ImGui::PushID(c.parameter.c_str());
        ImGui::BeginDisabled(!now);
        if (c.kind == params::PerformControlKind::Button) {
            (void)ImGui::Button(c.label.c_str());
            if (ImGui::IsItemActivated()) {
                write(1.0f);
            } else if (ImGui::IsItemDeactivated()) {
                write(0.0f);
            }
        } else {
            ImGui::AlignTextToFramePadding();
            muted(c.label, false);
            ImGui::SameLine(std::max(96.0f, ImGui::CalcTextSize(c.label.c_str()).x + 24.0f));
            ImGui::SetNextItemWidth(-1.0f);
            if (c.kind == params::PerformControlKind::Switch) {
                bool on = v >= 0.5f;
                if (ImGui::Checkbox("##v", &on)) {
                    write(on ? 1.0f : 0.0f);
                }
            } else if (c.kind == params::PerformControlKind::Choices) {
                const int chosen = c.choiceAt(v);
                if (ImGui::BeginCombo("##v", now ? c.text(v).c_str() : "not in this project")) {
                    for (int i = 0; i < static_cast<int>(c.choices.size()); ++i) {
                        ImGui::PushID(i);
                        const params::PerformChoice& choice = c.choices[static_cast<std::size_t>(i)];
                        if (ImGui::Selectable(choice.name.c_str(), i == chosen)) {
                            write(choice.value);
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndCombo();
                }
            } else {
                const params::IParameter* p = port_->engine().params().find(c.parameter);
                const float lo = now ? p->softMin(0) : 0.0f;
                const float hi = now ? p->softMax(0) : 1.0f;
                if (ImGui::SliderFloat("##v", &v, lo, hi, now ? "%.2f" : "not in this project", ImGuiSliderFlags_NoRoundToFormat)) {
                    write(v);
                }
            }
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
}

// ---- the sheets ----------------------------------------------------------------------------------------------------------

void PerformWorkspace::drawSheets() {
    drawGoLiveSheet();
    drawQuestion();
}

void PerformWorkspace::drawGoLiveSheet() {
    const bool up = sheetWanted_ && !gate_.finished() && gate_.state() != studio::GoLiveState::Idle;
    // ADR-2663: the kit's dialog (padding, the button row in macOS order, Return and Escape).
    if (!kit::beginDialog(host.modals, kGoLiveModal, kGoLiveSheet, up, 520.0f)) {
        return;
    }
    studio::GoLiveAction chosen = studio::GoLiveAction::Cancel;
    bool any = false;
    const Palette& p = palette();
    const bool busy = gate_.busy();
    ImGui::BeginDisabled(busy);
    for (const studio::GoLiveRow& row : gate_.rows()) {
        ImGui::PushID(static_cast<int>(row.id));
        const ImU32 colour = row.state == studio::GoLiveRowState::Blocker   ? p.error
                             : row.state == studio::GoLiveRowState::Warning ? p.warning
                             : row.state == studio::GoLiveRowState::Info    ? p.accent
                                                                           : p.success;
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(row.state == studio::GoLiveRowState::Ok ? kit::icon::kSuccess : kit::icon::kWarning);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 440.0f);
        ImGui::TextUnformatted(row.text.c_str());
        ImGui::PopTextWrapPos();
        if (row.id == studio::GoLiveRowId::React) {
            const bool input = gate_.reactsToInput().value_or(false);
            ImGui::Indent(20.0f);
            for (const studio::GoLiveAction a : row.actions) {
                if (a != row.actions.front()) {
                    ImGui::SameLine();
                }
                if (ImGui::RadioButton(studio::goLiveActionName(a), (a == studio::GoLiveAction::ReactInput) == input)) {
                    chosen = a;
                    any = true;
                }
            }
            ImGui::Unindent(20.0f);
        } else if (!row.actions.empty()) {
            ImGui::Indent(20.0f);
            bool first = true;
            for (const studio::GoLiveAction a : row.actions) {
                if (!first) {
                    ImGui::SameLine(); // a row's actions side by side, not stacked
                }
                first = false;
                if (ImGui::Button(actionLabel(a))) {
                    chosen = a;
                    any = true;
                }
                if (a == studio::GoLiveAction::StopUndo && gate_.undoMayStallAudience() && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("A show is already on an output: undoing changes the world and the audience may see a stall.");
                }
            }
            ImGui::Unindent(20.0f);
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    if (gate_.state() == studio::GoLiveState::Refused) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.error);
        ImGui::TextWrapped("%s", gate_.refusal().c_str());
        ImGui::PopStyleColor();
    }
    const session::Gate busyGate = busy ? session::Gate{session::GateState::Disabled, "Checking...", {}} : session::Gate::ok();
    const session::Gate confirmGate =
        busy ? busyGate
             : (gate_.canConfirm() ? session::Gate::ok()
                                   : session::Gate{session::GateState::Disabled, "Resolve the blockers above first", {}});
    const kit::DialogButton buttons[] = {
        {"Cancel", kit::ButtonRole::Cancel, busyGate},
        {"Go Live", kit::ButtonRole::Primary, confirmGate},
    };
    switch (kit::dialogFooter(buttons)) {
    case 0: chosen = studio::GoLiveAction::Cancel; any = true; break;
    case 1: chosen = studio::GoLiveAction::Confirm; any = true; break;
    default: break;
    }
    const bool done = !up;
    if (any) {
        perform(gate_.choose(chosen));
    }
    const bool close = done || gate_.finished();
    if (close) {
        sheetWanted_ = false;
    }
    kit::endDialog(host.modals, kGoLiveModal, close);
}

void PerformWorkspace::drawQuestion() {
    if (!question_) {
        return;
    }
    if (!kit::beginDialog(host.modals, kQuestionModal, kQuestionSheet, true, 460.0f)) {
        return;
    }
    kit::title(question_->title);
    kit::muted("You moved these while the show ran. They did not mark the project unsaved.", true);
    for (const std::string& line : question_->lines) {
        ImGui::BulletText("%s", line.c_str());
    }
    bool close = false;
    const kit::DialogButton buttons[] = {
        {"Put Them Back", kit::ButtonRole::Secondary, session::Gate::ok()},
        {"Keep These Values", kit::ButtonRole::Primary, session::Gate::ok()},
    };
    switch (kit::dialogFooter(buttons)) {
    case 0: putRidesBack(); close = true; break;
    case 1: keepRides(); close = true; break;
    default: break;
    }
    kit::endDialog(host.modals, kQuestionModal, close);
}

} // namespace avgen::ui::workspace
