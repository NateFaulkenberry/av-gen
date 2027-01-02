#include "ui/workspace/perform_workspace.hpp"

#include "app/engine.hpp"
#include "params/parameter.hpp"
#include "ui/live_tempo_row.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/plot_look.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <string>
#include <utility>

namespace avgen::ui::workspace {

namespace {
constexpr float kHeader = 51.0f; // the bar over Perform
constexpr float kPad = 14.0f;    // from the window's edge, and between its two sides
constexpr float kGap = 10.0f;    // between two boxes of a row
constexpr float kNumbers = 61.0f;
constexpr float kRung = 28.0f;
constexpr float kDevices = 39.0f;
constexpr float kDeviceLine = 24.0f;
constexpr float kDevicesRoom = 860.0f;

constexpr const char* kBodyWindow = "Perform###perform.body";
constexpr const char* kGoLiveSheet = "Go live###perform.golive";
constexpr const char* kQuestionSheet = "The show has ended###perform.rides";
constexpr const char* kTakesPopup = "###perform.takes.list";
constexpr const char* kGoLiveModal = "perform.golive";
constexpr const char* kQuestionModal = "perform.rides";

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

float widthOf(std::string_view text) { return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x; }

// Words from `x`, cut at `room`, their capitals on `midY`. The whole of them in a tooltip when they are cut. Returns where they end.
float wordsAt(float x, float midY, std::string_view text, ImU32 colour, float room) {
    if (text.empty() || room < 12.0f) {
        return x;
    }
    const std::string shown = kit::ellipsize(text, room, widthOf);
    kit::textAt(ImGui::GetWindowDrawList(), x, midY, shown, colour);
    const float w = widthOf(shown);
    if (shown != text && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(x, midY - 10.0f), ImVec2(x + w, midY + 10.0f))) {
        ui::tooltip("%.*s", static_cast<int>(text.size()), text.data());
    }
    return x + w;
}

constexpr float kKeyPad = 6.0f;
// The name of a key, in its box.
void keyAt(float x, float midY, const char* name) {
    const Palette& p = palette();
    const ImVec2 a(x, midY - 11.0f);
    const ImVec2 b(x + widthOf(name) + 2.0f * kKeyPad, midY + 11.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, p.raised, kit::metrics().radiusButton);
    dl->AddRect(a, b, p.border, kit::metrics().radiusButton);
    kit::textAt(dl, x + kKeyPad, midY, name, p.textMuted);
}

void box(ImVec2 a, ImVec2 b) {
    const Palette& p = palette();
    ImGui::GetWindowDrawList()->AddRectFilled(a, b, p.card, kit::metrics().radiusCard);
    ImGui::GetWindowDrawList()->AddRect(a, b, p.line, kit::metrics().radiusCard);
}

// One of the numbers read from a distance.
void numberBox(ImVec2 a, float width, const studio::MonitorNumber& n, const std::string& tip) {
    const ImVec2 b(a.x + width, a.y + kNumbers);
    box(a, b);
    const float x = a.x + 13.0f;
    const float right = b.x - 10.0f;
    ImGui::PushFont(kit::strongFont(), kit::metrics().fontFigure);
    (void)wordsAt(x, a.y + 22.0f, n.value, toneColour(n.tone), right - x);
    ImGui::PopFont();
    const float midY = a.y + 44.0f;
    std::string under = n.more.empty() ? n.under : n.under + ", ";
    if (const std::size_t at = under.find(" a frame"); at != std::string::npos && widthOf(under) + widthOf(n.more) > right - x) {
        under.erase(at, 8); // the second part says what is wrong: it is never the one that is cut
    }
    if (!n.more.empty() && n.moreTone == studio::Tone::Warn && widthOf(under) + widthOf(n.more) > right - x) {
        under.clear(); // the figure above says the rest
    }
    const float after = wordsAt(x, midY, under, palette().textMuted, right - x);
    if (!n.more.empty()) {
        (void)wordsAt(after, midY, n.more, n.moreTone == studio::Tone::Warn ? palette().warning : palette().textMuted, right - after);
    }
    if (!tip.empty() && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, b)) {
        ui::tooltipUnformatted(tip.c_str());
    }
}

// What the show is for, in words.
std::string showWords(const std::vector<std::string>& reasons) {
    std::string out;
    for (const std::string& r : reasons) {
        const std::string one = r == "output" ? "Output on a display" : r == "share" ? "Shared with another app" : r == "performance" ? "" : r;
        if (!one.empty()) {
            out += (out.empty() ? "" : ", ") + one;
        }
    }
    return out.empty() ? "Performance mode" : out;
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
    ridesProject_ = store_->session.generation;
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
    if (rides_.active() && ridesProject_ != store_->session.generation) {
        // Another project (the set list): what was remembered is the last one's, and is not asked about or written here.
        question_.reset();
        rides_.end();
        if (live_) {
            rides_.begin(*port_);
        }
        ridesProject_ = store_->session.generation;
    }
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
    } else if (gate_.finished() && gate_.state() != studio::GoLiveState::Refused) { // why it cannot stays up until it is read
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
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f)); // the bar goes from edge to edge
    const bool open = ImGui::Begin(kBodyWindow, nullptr,
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (open) {
        view_ = monitor_.view(FrameSeries::Frame, 10.0);
        drawHeader();
        const ImVec2 window = ImGui::GetWindowSize();
        const float total = window.x - 2.0f * kPad;
        const float controls = std::clamp(total * 0.34f, 300.0f, 460.0f);
        const float left = total - controls - kPad;
        const float top = kHeader + kPad;
        ImGui::SetCursorPos(ImVec2(kPad, top));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0); // the columns are the page's own colour, with cards on them
        if (ImGui::BeginChild("##perform.monitor", ImVec2(left, window.y - top), ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            drawMonitor(window.y - top - kPad);
        }
        ImGui::EndChild();
        askLiveRoom(window);
        ImGui::SetCursorPos(ImVec2(kPad + left + kPad, top));
        ImGui::SetNextWindowContentSize(ImVec2(controls, 0.0f)); // its scroll bar has the margin
        if (ImGui::BeginChild("##perform.controls", ImVec2(controls + kPad, window.y - top), ImGuiChildFlags_None)) {
            drawControls();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

void PerformWorkspace::drawHeader() {
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetWindowPos();
    const float width = ImGui::GetWindowWidth();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool projecting = host.projecting && host.projecting();
    const float line = projecting ? 3.0f : 1.0f;
    dl->AddRectFilled(at, ImVec2(at.x + width, at.y + kHeader), p.performBar);
    dl->AddRectFilled(ImVec2(at.x, at.y + kHeader - line), ImVec2(at.x + width, at.y + kHeader), projecting ? p.live : p.divider);
    const float high = kit::metrics().barButton;
    const float y = 9.0f;
    const float midY = at.y + y + high * 0.5f;
    const float gap = kit::metrics().itemSpacingX + 2.0f;

    // From the right: Leave, its keys, and the projection, which is not next to it.
    const kit::ButtonLook leaveLook{.size = kit::ButtonSize::Bar, .tooltip = "Turn performance mode off and go back to where you were. Escape does nothing here."};
    const char* const keys = "Cmd+Shift+L";
    const float leaveX = width - kPad - kit::buttonSize("Leave Perform", leaveLook).x;
    const float keysX = leaveX - gap - widthOf(keys) - 2.0f * kKeyPad;
    const float holdX = keysX - gap - widthOf("Hold");
    constexpr float kApart = 40.0f;
    const float projectionWidth = std::max(kit::buttonSize("Start projection", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Bar}).x,
                                           kit::buttonSize("Stop projection", {.kind = kit::ButtonKind::Danger, .size = kit::ButtonSize::Bar}).x);
    const bool canShow = host.projecting && host.startProjection && host.stopProjection;
    const float projectionX = holdX - kApart - (canShow ? projectionWidth : 0.0f);

    float x = kPad;
    {
        const kit::StrongScope strong;
        const float w = widthOf("PERFORM") + 28.0f;
        dl->AddRectFilled(ImVec2(at.x + x, at.y + y), ImVec2(at.x + x + w, at.y + y + high), p.live, kit::metrics().radiusButton);
        kit::textAt(dl, at.x + x + 14.0f, midY, "PERFORM", p.onPrimary);
        x += w + gap;
    }
    // What the show is for gives way first when the window is narrow.
    const float record = host.recordFacts && host.toggleRecord ? 190.0f + 34.0f : 0.0f;
    x = wordsAt(at.x + x, midY, showWords(store_->show.reasons), p.textMuted, projectionX - x - record) - at.x;
    drawRecord(ImVec2(x + 34.0f, y), projectionX - 20.0f);
    ImGui::SetCursorPos(ImVec2(projectionX, y));
    drawProjectionButton(projectionWidth);
    (void)wordsAt(at.x + holdX, midY, "Hold", p.textMuted, 100.0f);
    keyAt(at.x + keysX, midY, keys);
    ImGui::SetCursorPos(ImVec2(leaveX, y));
    if (kit::button("Leave Perform", leaveLook)) {
        leave();
    }
    // The held chord: Cmd (or Ctrl) + Shift + L, held. A tap is nothing.
    const ImGuiIO& io = ImGui::GetIO();
    const bool down = (io.KeySuper || io.KeyCtrl) && io.KeyShift && ImGui::IsKeyDown(ImGuiKey_L);
    if (chord_.update(down, dt_)) {
        leave();
        return;
    }
    if (chord_.holding()) {
        dl->AddRectFilled(at, ImVec2(at.x + width * static_cast<float>(chord_.progress()), at.y + 3.0f), p.live);
    }
}

// Record and Stop (ADR-3336): always here, a click or Cmd+Shift+R each way. What it shows is the operator's only.
// `at` and `end` are in the window.
void PerformWorkspace::drawRecord(ImVec2 at, float end) {
    if (!host.recordFacts || !host.toggleRecord) {
        return;
    }
    const RecordFacts f = host.recordFacts();
    const Palette& p = palette();
    const kit::ButtonLook start{.size = kit::ButtonSize::Bar, .icon = kit::icon::kRecord};
    ImGui::SetCursorPos(at);
    // As wide either way, so the next press is where the last one was.
    if (kit::button(f.recording ? "Stop###perform.record" : "Record###perform.record",
                    {.size = kit::ButtonSize::Bar, .icon = f.recording ? kit::icon::kStop : kit::icon::kRecord, .width = kit::buttonSize("Record", start).x},
                    f.recording || f.refusal.empty() ? session::Gate::ok() : session::Gate{session::GateState::Disabled, f.refusal, {}})) {
        host.toggleRecord();
    }
    ImGui::SameLine(0.0f, kit::metrics().itemSpacingX + 2.0f);
    drawTakes(f.recording);
    const float midY = ImGui::GetWindowPos().y + at.y + kit::metrics().barButton * 0.5f;
    float x = takesEnd_ + 12.0f;
    const float right = ImGui::GetWindowPos().x + end;
    if (!f.recording) {
        const std::string& said = !f.refusal.empty() ? f.refusal : f.notice;
        (void)wordsAt(x, midY, !said.empty() ? said : f.noSound ? std::string("No audio input: no sound") : std::string(), p.textMuted, right - x);
        return;
    }
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(x + 4.0f, midY), 4.0f, p.live, 20);
    x += 18.0f;
    const float meter = 60.0f;
    std::string said = f.status;
    if (f.countIn > 0.0) {
        said = fmt::format("Starting in {}", static_cast<int>(std::ceil(f.countIn)));
    }
    const float tail = f.noSound ? widthOf("No sound") : meter;
    x = wordsAt(x, midY, said, p.text, right - x - tail - 12.0f) + 12.0f;
    if (f.noSound) {
        (void)wordsAt(x, midY, "No sound", p.textMuted, right - x);
    } else {
        recordMeter_.step(std::clamp(static_cast<double>(f.level), 0.0, 1.0), dt_, kit::kMeterFallPerSecond); // ADR-3445
        ImGui::SetCursorScreenPos(ImVec2(x, midY - ImGui::GetFrameHeight() * 0.5f));
        ImGui::SetNextItemWidth(meter);
        kit::meter(static_cast<float>(recordMeter_.value));
    }
}

// Show setup's list, over Perform. Looking at it, renaming and deleting touch nothing of the show; Play and Render...
// leave Perform the way its own button does, and run once the question that asks is answered.
void PerformWorkspace::drawTakes(bool recording) {
    if (kit::button("Takes###perform.takes", {.size = kit::ButtonSize::Bar},
                    recording ? session::Gate{session::GateState::Disabled, "Stop recording to open the takes", {}} : session::Gate::ok())) {
        takes_.reset();
        ImGui::OpenPopup(kTakesPopup);
    }
    takesEnd_ = ImGui::GetItemRectMax().x;
    if (recording) {
        closeTakes();
        return;
    }
    const ImVec2 corner(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + 4.0f);
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(corner, ImGuiCond_Always);
    const float takesWidth = std::min(440.0f, view->WorkSize.x);
    ImGui::SetNextWindowSizeConstraints(ImVec2(takesWidth, 0.0f), ImVec2(takesWidth, view->WorkSize.y * 0.6f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    const bool shown = ImGui::BeginPopup(kTakesPopup);
    ImGui::PopStyleVar();
    if (!shown) {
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
    const bool usable = active || !host.canProject || host.canProject();
    // Two ids: the click that stops must not also press the Start that takes its place.
    if (kit::button(active ? "Stop projection##projection" : "Start projection##projection",
                    {.kind = active ? kit::ButtonKind::Danger : kit::ButtonKind::Primary, .size = kit::ButtonSize::Bar, .width = width},
                    usable ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "Open a project first", {}})) {
        active ? host.stopProjection() : host.startProjection();
    }
}

// The frame times of the last ten seconds, with what a frame may take. Its numbers stand on its lines.
void PerformWorkspace::drawGraph(float height) {
    const studio::MonitorView& v = view_;
    const Palette& p = palette();
    const kit::PlotLook look;
    ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(0.0f, 0.0f));
    if (ImPlot::BeginPlot("##perform.graph", ImVec2(-1.0f, height),
                          ImPlotFlags_CanvasOnly | ImPlotFlags_NoInputs)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_NoDecorations);
        const double top = std::max(v.graph.peak, v.frameBudgetMs) * 1.15;
        ImPlot::SetupAxesLimits(-v.graphSeconds, 0.0, 0.0, top, ImPlotCond_Always);
        const ImVec2 at = ImPlot::GetPlotPos();
        const ImVec2 size = ImPlot::GetPlotSize();
        const auto yOf = [&](double ms) { return at.y + size.y * static_cast<float>(1.0 - ms / top); };
        ImDrawList* dl = ImPlot::GetPlotDrawList();
        ImPlot::PushPlotClipRect();
        const kit::MonoScope mono;
        ImGui::PushFont(nullptr, kit::metrics().fontCaption);
        const float budgetY = yOf(v.frameBudgetMs);
        double step = 5.0;
        while (top / step > 6.0) {
            step *= 2.0;
        }
        for (double ms = step; ms < top; ms += step) {
            const float y = std::round(yOf(ms));
            if (std::abs(y - budgetY) < 18.0f || y < at.y + 16.0f) {
                continue; // no room for its number
            }
            dl->AddLine(ImVec2(at.x, y), ImVec2(at.x + size.x, y), p.line);
            kit::textAt(dl, at.x + 8.0f, y - 8.0f, fmt::format("{:.0f} ms", ms), p.textMuted);
        }
        dl->AddLine(ImVec2(at.x, budgetY), ImVec2(at.x + size.x, budgetY), p.warning);
        kit::textAt(dl, at.x + 8.0f, budgetY - 8.0f, fmt::format("{:.1f} ms", v.frameBudgetMs), p.warning);
        kit::textAt(dl, at.x + 8.0f, at.y + size.y - 12.0f, fmt::format("{:.0f} s ago", v.graphSeconds), p.textMuted);
        kit::textAt(dl, at.x + size.x - 8.0f - widthOf("now"), at.y + size.y - 12.0f, "now", p.textMuted);
        ImGui::PopFont();
        ImPlot::PopPlotClipRect();
        if (!v.graph.xs.empty()) {
            ImPlot::PlotLine("frame", v.graph.xs.data(), v.graph.ys.data(), static_cast<int>(v.graph.xs.size()),
                             ImPlotSpec(ImPlotProp_LineColor, ImGui::ColorConvertU32ToFloat4(p.accent), ImPlotProp_LineWeight, 1.5f));
        }
        if (!v.graph.missX.empty()) {
            const ImVec4 warn = ImGui::ColorConvertU32ToFloat4(p.warning);
            const ImPlotSpec spec(ImPlotProp_Marker, ImPlotMarker_Circle, ImPlotProp_MarkerSize, 4.0f,
                                  ImPlotProp_MarkerFillColor, warn, ImPlotProp_MarkerLineColor, warn);
            ImPlot::PlotScatter("late", v.graph.missX.data(), v.graph.missY.data(),
                                static_cast<int>(v.graph.missX.size()), spec);
        }
        ImPlot::EndPlot();
    }
    ImPlot::PopStyleVar();
}

// The graph takes what the column has over the lines under it, which never move.
void PerformWorkspace::drawMonitor(float height) {
    const studio::MonitorView& v = view_;
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    const float width = ImGui::GetContentRegionAvail().x;
    const ImVec2 corner = ImGui::GetCursorScreenPos();
    const float inner = width - 2.0f * m.cardPad;
    // One line, or two of two where the texts would be cut.
    const bool twoLines = inner < kDevicesRoom;
    const float devices = twoLines ? kDevices + kDeviceLine : kDevices;
    const float under = kNumbers + kPad + kRung + kPad + devices;
    // On the heading's own line, so nothing moves when it comes and goes.
    playingShown_ = host.playingLine ? host.playingLine() : std::string();
    const OpeningView opening = host.openingView ? host.openingView() : OpeningView{};
    kit::Heading said{.text = fmt::format("Last {:.0f} seconds", v.graphSeconds)};
    if (!opening.text.empty()) {
        said = {.text = playingShown_.empty() ? opening.text : playingShown_ + ". " + opening.text,
                .tone = opening.warning || !playingShown_.empty() ? kit::Tone::Warning : kit::Tone::Plain};
    } else if (!playingShown_.empty()) {
        said = {.text = playingShown_, .tone = kit::Tone::Warning};
    }
    if (kit::beginCard({.id = "Monitor", .title = "Monitor", .state = said, .folds = false})) {
        if (opening.preparing && opening.total > 0) { // ADR-3459: a line under the heading, so nothing moves
            const float y = ImGui::GetCursorScreenPos().y - 4.0f;
            const float x = corner.x + m.cardPad;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(x, y), ImVec2(x + inner, y + 2.0f), p.line);
            dl->AddRectFilled(ImVec2(x, y),
                              ImVec2(x + inner * std::clamp(static_cast<float>(opening.done) / static_cast<float>(opening.total), 0.0f, 1.0f), y + 2.0f),
                              p.accent);
        }
        drawGraph(std::max(120.0f, height - under - m.cardGap - m.cardHead - 12.0f));
    }
    kit::endCard();

    ImVec2 at(corner.x, corner.y + height - under);
    const float part = (width - 3.0f * kGap) / 4.0f;
    const std::string uneven = v.unevenText.empty() ? v.evenWhy.empty() ? std::string() : "How even the pictures are: " + v.evenWhy + "." : "The last ten seconds. This show: " + v.unevenText;
    const std::array<const studio::MonitorNumber*, 4> numbers{&v.frame, &v.gpu, &v.drops, &v.even};
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        numberBox(ImVec2(at.x + static_cast<float>(i) * (part + kGap), at.y), part, *numbers[i], i == 3 ? uneven : std::string());
    }

    at.y += kNumbers + kPad;
    const float midY = at.y + kRung * 0.5f;
    (void)wordsAt(at.x, midY, v.rung, toneColour(v.rungTone), 104.0f);
    float x = at.x + 112.0f;
    if (v.rungReadOnly) {
        x = wordsAt(x, midY, "Set on the command line", p.textMuted, 200.0f);
    } else {
        ImGui::SetCursorScreenPos(ImVec2(x, at.y));
        const kit::TallControls tall;
        const kit::Segment seg[] = {{"Auto"}, {"Ultra"}, {"High"}, {"Medium"}, {"Low"}, {"Emergency"}};
        const int c = kit::segmented("rung", seg, 6, static_cast<int>(v.rungChoice));
        x = ImGui::GetItemRectMax().x;
        if (c >= 0 && host.setRung) {
            host.setRung(static_cast<std::size_t>(c));
        }
    }
    const float unevenWidth = widthOf(v.unevenText);
    const float end = corner.x + width;
    // How even the pictures are is said by the figure above too, so a note that needs the room has it. What the last drop was
    // waits for the pointer where it has none.
    const float noteWidth = v.rungNote.empty() ? 0.0f : widthOf(v.rungNote) + 16.0f;
    const bool over = v.rungTone == studio::Tone::Warn;
    const bool both = end - unevenWidth - 24.0f > x + (over ? noteWidth : 0.0f);
    const float noteEnd = both ? end - unevenWidth - 24.0f : end;
    if (both) {
        (void)wordsAt(end - unevenWidth, midY, v.unevenText, p.textMuted, unevenWidth + 1.0f);
    }
    if (!v.rungNote.empty() && (over || x + noteWidth <= noteEnd)) {
        (void)wordsAt(x + 16.0f, midY, v.rungNote, over ? p.warning : p.textMuted, noteEnd - x - 16.0f);
    } else if (!v.rungNote.empty() && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, ImVec2(at.x + 104.0f, at.y + kRung))) {
        ui::tooltipUnformatted(v.rungNote.c_str());
    }

    at.y += kRung + kPad;
    box(at, ImVec2(end, at.y + devices));
    // Fixed parts, widest for the input with its name and level, so a reading never moves its neighbour.
    const std::array<float, 4> starts = twoLines ? std::array<float, 4>{0.0f, 0.5f, 0.0f, 0.5f} : std::array<float, 4>{0.0f, 0.27f, 0.51f, 0.84f};
    const std::array<float, 4> ends = twoLines ? std::array<float, 4>{0.5f, 1.0f, 0.5f, 1.0f} : std::array<float, 4>{0.27f, 0.51f, 0.84f, 1.0f};
    const auto lineOf = [&](std::size_t i) { return at.y + kDevices * 0.5f + (twoLines && i > 1 ? kDeviceLine : 0.0f); };
    const auto device = [&](std::size_t i, const studio::MonitorLine& l) {
        const float from = at.x + m.cardPad + inner * starts[i];
        const float share = inner * (ends[i] - starts[i]);
        const float lineY = lineOf(i);
        const ImU32 dot = l.tone == studio::Tone::Good ? p.success : l.tone == studio::Tone::Warn ? p.warning : p.textDisabled;
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(from + 4.0f, lineY), 4.0f, dot, 20);
        (void)wordsAt(from + 16.0f, lineY, l.text, l.tone == studio::Tone::Warn ? p.warning : l.tone == studio::Tone::Off ? p.textMuted : p.text, share - 28.0f);
    };
    device(0, v.midi);
    device(1, v.osc);
    device(2, v.audio);
    const float last = at.x + m.cardPad + inner * starts[3];
    (void)wordsAt(last, lineOf(3), v.latency, p.textMuted, inner * (1.0f - starts[3]));
    if (!v.analysis.empty() && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(last, lineOf(3) - 12.0f), ImVec2(end, lineOf(3) + 12.0f))) {
        ui::tooltipUnformatted(v.analysis.c_str());
    }
}

void PerformWorkspace::drawSetList() {
    const Palette& p = palette();
    const studio::SetListView view = host.setList ? host.setList() : studio::SetListView{};
    kit::Heading state{.text = "Empty", .tooltip = view.empty.empty() ? std::string(studio::kSetListEmpty) : view.empty};
    if (!view.rows.empty()) {
        const auto now = std::ranges::find(view.rows, true, &studio::SetListRow::current);
        state = {.text = now == view.rows.end() ? std::to_string(view.rows.size()) : fmt::format("{} of {}", now->index + 1, view.rows.size())};
    }
    if (kit::beginCard({.id = "Set list", .title = "Set list", .state = state, .folds = false}) && !view.rows.empty()) {
        const float high = 36.0f;
        const kit::ButtonLook cue{.size = kit::ButtonSize::Page};
        const float cueWidth = kit::buttonSize("Cue", cue).x;
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (const studio::SetListRow& row : view.rows) {
            ImGui::PushID(row.index);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float midY = at.y + high * 0.5f;
            if (row.index != view.rows.front().index) {
                dl->AddLine(at, ImVec2(at.x + width, at.y), p.line);
            }
            if (row.current) {
                dl->AddCircleFilled(ImVec2(at.x + 4.0f, midY), 4.0f, p.live, 20);
            }
            (void)wordsAt(at.x + 18.0f, midY, std::to_string(row.index + 1), p.textMuted, 26.0f);
            const float cueX = at.x + width - cueWidth;
            const std::string said = row.status.empty() && row.current ? std::string("Showing") : row.status;
            const float saidX = cueX - 10.0f - widthOf(said);
            (void)wordsAt(saidX, midY, said, row.tone == studio::Tone::Normal ? p.textMuted : toneColour(row.tone), widthOf(said) + 1.0f);
            (void)wordsAt(at.x + 45.0f, midY, row.name, p.text, saidX - 12.0f - at.x - 45.0f);
            ImGui::SetCursorScreenPos(ImVec2(cueX, at.y + (high - kit::metrics().pageButton) * 0.5f));
            if (kit::button("Cue", cue, row.canCue ? session::Gate::ok() : session::Gate{session::GateState::Disabled, row.current ? "It is showing" : row.status, {}}) &&
                host.cue) {
                host.cue(row.index);
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + high));
            ImGui::PopID();
        }
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6.0f);
        const auto step = [&](const char* label, bool can, int by) {
            if (kit::button(label, cue, can ? session::Gate::ok() : session::Gate{session::GateState::Disabled, by < 0 ? "It is the first" : "It is the last", {}}) &&
                host.step) {
                host.step(by);
            }
        };
        const ImVec2 at = ImGui::GetCursorScreenPos();
        step("Previous", view.canPrev, -1);
        ImGui::SameLine();
        step("Next", view.canNext, 1);
        const float downX = at.x + width - widthOf("Page Down") - 2.0f * kKeyPad;
        const float upX = downX - 8.0f - widthOf("Page Up") - 2.0f * kKeyPad;
        if (upX > ImGui::GetItemRectMax().x + 12.0f) {
            const float midY = at.y + kit::metrics().pageButton * 0.5f;
            keyAt(upX, midY, "Page Up");
            keyAt(downX, midY, "Page Down");
            if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(upX, midY - 11.0f), ImVec2(at.x + width, midY + 11.0f))) {
                ui::tooltip("Page Up and Page Down go through the set list, and so does a MIDI program change.");
            }
        }
    }
    kit::endCard();
}

// ADR-3343: the room (points) the live target is sized for. It is the room under a monitor of one fixed shape, NOT this page's own
// layout: the show is drawn at one size however the page looks, and a change to the page must not change the projected picture.
void PerformWorkspace::askLiveRoom(ImVec2 window) {
    if (!host.liveRoom) {
        return;
    }
    const studio::MonitorView& v = view_;
    const ImGuiStyle& style = ImGui::GetStyle();
    const float gap = style.ItemSpacing.y;
    // That shape's own lines and controls, in points: the size of the page's text is not the show's.
    constexpr float kShapeText = 13.0f;
    constexpr float kShapeControl = 24.0f;
    const float line = kShapeText + gap;
    const float control = kShapeControl + gap;
    const float rule = 1.0f + gap;
    constexpr float kShapeGraph = 190.0f;
    const float total = window.x - 2.0f * style.WindowPadding.x;
    const float width = std::floor(total - std::clamp(total * 0.34f, 300.0f, 460.0f) - 12.0f);
    const float bar = kShapeControl + gap + rule + 2.0f * style.WindowPadding.y;
    const int lines = 8 + (v.rungNote.empty() ? 0 : 1) + (v.unevenText.empty() ? 0 : 1) + (v.analysis.empty() ? 0 : 1);
    const float monitor = static_cast<float>(lines) * line + (v.rungReadOnly ? line : control) + 2.0f * gap + rule;
    const float height = window.y - bar - monitor - kShapeGraph - 2.0f * (line + gap);
    if (width >= 80.0f && height >= 45.0f) {
        host.liveRoom(width, height);
    }
}

void PerformWorkspace::drawControls() {
    drawSetList();
    drawLiveInput();
    drawProjectControls();
    // F-10: one line about the assistant. No button: it resumes from Create, after Perform.
    const std::string line = studio::performAgentLine(store_->agents);
    if (!line.empty()) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::Dummy(ImVec2(width, 24.0f));
        if (ImGui::IsItemHovered()) {
            ui::tooltip("%s", studio::kAgentResumeHint);
        }
        kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, at.y + 12.0f), kit::icon::kHeld, palette().waiting, 15.0f);
        (void)wordsAt(at.x + 24.0f, at.y + 12.0f, line, palette().text, width - 24.0f);
    }
}

void PerformWorkspace::drawLiveInput() {
    app::Engine& engine = port_->engine();
    const std::string from = !engine.liveTempo()               ? "Not undone"
                             : engine.clockDrivesLiveTempo() ? "Tempo from MIDI clock, not undone"
                                                             : "Tempo from transport, not undone";
    if (kit::beginCard({.id = "Live input", .title = "Live input", .state = {.text = from, .tooltip = "What you change here is never an undo step."}, .folds = false})) {
        const kit::TallControls tall;
        drawLiveTempo(engine, nullptr, LiveTempoLook::Wide); // ADR-3359
        const kit::ButtonLook small{.size = kit::ButtonSize::Page};
        const float reset = kit::buttonSize("Reset", small).x + ImGui::GetStyle().ItemSpacing.x;
        for (const studio::PerformerState& s : controls_.read()) {
            const studio::PerformerSpec& spec = studio::performerSpec(s.id);
            ImGui::PushID(spec.label);
            ImGui::BeginDisabled(!s.available);
            (void)kit::fieldRow(spec.label, -reset);
            float n = static_cast<float>(s.normalized);
            const std::string text = s.available ? s.text : std::string("--");
            if (kit::slider("##v", &n, 0.0f, 1.0f, text.c_str(), ImGuiSliderFlags_NoRoundToFormat | ImGuiSliderFlags_NoInput, {}, 78.0f)) {
                (void)controls_.setNormalized(s.id, static_cast<double>(n));
            }
            kit::rowTip(s.available ? spec.hint : "Not in this project");
            ImGui::SameLine();
            if (kit::button("Reset", small)) {
                controls_.reset(s.id);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        if (kit::button("Reset all", {.size = kit::ButtonSize::Page, .tooltip = "Every control above back to how it starts: gain 0 dB, smoothing 1x, the response in the middle"})) {
            controls_.resetAll();
        }
    }
    kit::endCard();
}

void PerformWorkspace::drawProjectControls() {
    const std::vector<params::PerformControl> controls = port_->projectControls();
    if (controls.empty()) {
        return;
    }
    if (kit::beginCard({.id = "Project controls", .title = "Project controls", .state = {.text = std::to_string(controls.size())}, .folds = false})) {
        const kit::TallControls tall;
        for (const params::PerformControl& c : controls) {
            const std::optional<double> now = port_->readProject(c.parameter);
            const auto write = [&](float v) { (void)port_->writeProject(c.parameter, static_cast<double>(v)); };
            float v = static_cast<float>(now.value_or(0.0));
            ImGui::PushID(c.parameter.c_str());
            ImGui::BeginDisabled(!now);
            if (c.kind == params::PerformControlKind::Button) {
                (void)kit::button(c.label.c_str(), {.size = kit::ButtonSize::Page});
                if (ImGui::IsItemActivated()) {
                    write(1.0f);
                } else if (ImGui::IsItemDeactivated()) {
                    write(0.0f);
                }
            } else {
                (void)kit::fieldRow(c.label);
                if (c.kind == params::PerformControlKind::Switch) {
                    bool on = v >= 0.5f;
                    if (kit::check("##v", &on)) {
                        write(on ? 1.0f : 0.0f);
                    }
                } else if (c.kind == params::PerformControlKind::Choices) {
                    const int chosen = c.choiceAt(v);
                    if (kit::beginCombo("##v", now ? c.text(v) : std::string("Not in this project"))) {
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
                    if (kit::slider("##v", &v, lo, hi, now ? "%.2f" : "Not in this project", ImGuiSliderFlags_NoRoundToFormat, {}, now ? 78.0f : 158.0f)) {
                        write(v);
                    }
                }
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
    }
    kit::endCard();
}

// ---- the sheets ----------------------------------------------------------------------------------------------------------

void PerformWorkspace::drawSheets() {
    drawGoLiveSheet();
    drawQuestion();
}

void PerformWorkspace::drawGoLiveSheet() {
    const bool refused = gate_.state() == studio::GoLiveState::Refused; // stays up to say why
    const bool up = sheetWanted_ && gate_.state() != studio::GoLiveState::Idle && (refused || !gate_.finished());
    if (!kit::beginDialog(host.modals, kGoLiveModal, kGoLiveSheet, up, 560.0f)) {
        return;
    }
    studio::GoLiveAction chosen = studio::GoLiveAction::Cancel;
    bool any = false;
    const bool busy = gate_.busy();
    const auto button = [&](studio::GoLiveAction a) {
        kit::ButtonLook look{.size = kit::ButtonSize::Page};
        if (a == studio::GoLiveAction::StopUndo && gate_.undoMayStallAudience()) {
            look.tooltip = "A show is on an output: undoing changes the world, and the audience may see a stall.";
        }
        if (kit::button(actionLabel(a), look)) {
            chosen = a;
            any = true;
        }
    };
    kit::beginDialogCard();
    if (refused) {
        kit::beginAnswer(kit::Answer::Stops, gate_.refusal());
        kit::endAnswer();
    }
    ImGui::BeginDisabled(busy);
    for (const studio::GoLiveRow& row : gate_.rows()) {
        ImGui::PushID(static_cast<int>(row.id));
        const bool react = row.id == studio::GoLiveRowId::React;
        const kit::Answer kind = react || row.state == studio::GoLiveRowState::Info ? kit::Answer::Says
                                 : row.state == studio::GoLiveRowState::Ok          ? kit::Answer::Good
                                                                                    : kit::Answer::Asks;
        kit::beginAnswer(kind, row.text, row.under);
        if (react) {
            const std::array<kit::Segment, 2> sides{{{actionLabel(studio::GoLiveAction::ReactSong)},
                                                    {actionLabel(studio::GoLiveAction::ReactInput)}}};
            if (const int side = kit::segmented("##react", sides.data(), 2, gate_.reactsToInput().value_or(false) ? 1 : 0); side >= 0) {
                chosen = side == 1 ? studio::GoLiveAction::ReactInput : studio::GoLiveAction::ReactSong;
                any = true;
            }
        } else {
            for (const studio::GoLiveAction a : row.actions) {
                if (a != row.actions.front()) {
                    ImGui::SameLine();
                }
                button(a);
            }
        }
        kit::endAnswer();
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    kit::endDialogCard();
    const session::Gate working = busy ? session::Gate{session::GateState::Disabled, "Wait a moment", {}} : session::Gate::ok();
    const session::Gate ready = busy || gate_.canConfirm()
                                    ? working
                                    : session::Gate{session::GateState::Disabled, "Answer what is marked first", {}};
    const std::array<kit::DialogButton, 2> buttons{{{refused ? "Close" : "Cancel", kit::ButtonRole::Cancel, working},
                                                   {"Go live", kit::ButtonRole::Primary, ready}}};
    const int pressed = kit::dialogFooter(std::span(buttons).first(refused ? 1 : 2));
    if (pressed >= 0) {
        chosen = pressed == 0 ? studio::GoLiveAction::Cancel : studio::GoLiveAction::Confirm;
        any = true;
    }
    if (any && !refused) {
        perform(gate_.choose(chosen));
    }
    const bool close = !up || (refused ? any : gate_.state() == studio::GoLiveState::Done || gate_.state() == studio::GoLiveState::Cancelled);
    if (close) {
        sheetWanted_ = false;
    }
    kit::endDialog(host.modals, kGoLiveModal, close);
}

void PerformWorkspace::drawQuestion() {
    if (!kit::beginDialog(host.modals, kQuestionModal, kQuestionSheet, question_.has_value(), 480.0f,
                          question_ ? std::string_view(question_->title) : std::string_view())) {
        return;
    }
    if (!question_) { // another project came while it was up
        kit::endDialog(host.modals, kQuestionModal, true);
        return;
    }
    ImGui::TextWrapped("You moved these while the show ran. They did not mark the project unsaved.");
    kit::beginDialogCard();
    for (const std::string& line : question_->lines) {
        kit::fitText(line);
    }
    kit::endDialogCard();
    const kit::DialogButton buttons[] = {
        {"Put them back", kit::ButtonRole::Secondary, session::Gate::ok()},
        {"Keep these values", kit::ButtonRole::Primary, session::Gate::ok()},
    };
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 0) {
        putRidesBack();
    } else if (pressed == 1) {
        keepRides();
    }
    kit::endDialog(host.modals, kQuestionModal, pressed >= 0);
}

} // namespace avgen::ui::workspace
