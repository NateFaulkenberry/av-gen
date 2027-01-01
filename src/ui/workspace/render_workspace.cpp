#include "ui/workspace/render_workspace.hpp"

#include "app/project_package.hpp"
#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/edit/render_edit_logic.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kSettingsWindow = "Settings###render.settings";
constexpr const char* kJobsWindow = "Jobs###render.jobs";
constexpr const char* kOutputsWindow = "Outputs###render.outputs";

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

bool beginRegion(const char* name) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoWindowMenuButton;
    ImGui::SetNextWindowClass(&cls);
    return ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse);
}

ImU32 toneColour(JobTone t) {
    const Palette& p = palette();
    switch (t) {
    case JobTone::Running: return p.processing;
    case JobTone::Waiting: return p.waiting;
    case JobTone::Held: return p.held;
    case JobTone::Done: return p.success;
    case JobTone::Failed: return p.error;
    case JobTone::Cancelled: return p.textMuted;
    }
    return p.textMuted;
}

const char* toneGlyph(JobTone t) {
    switch (t) {
    case JobTone::Running: return kit::icon::kRender;
    case JobTone::Waiting:
    case JobTone::Held: return kit::icon::kHeld;
    case JobTone::Done: return kit::icon::kCheck;
    case JobTone::Failed: return kit::icon::kError;
    case JobTone::Cancelled: return kit::icon::kClose;
    }
    return kit::icon::kInfo;
}

std::string whenLabel(const std::string& iso) {
    std::string s = iso.substr(0, 16);
    std::replace(s.begin(), s.end(), 'T', ' ');
    return s;
}

} // namespace

// ---- every frame ---------------------------------------------------------------------------------------------------

std::string RenderWorkspace::stamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    std::string s = buf;
    if (s == lastStamp_) {
        s += "-" + std::to_string(++stampSerial_); // two renders in one second must not share a folder
    } else {
        lastStamp_ = s;
        stampSerial_ = 0;
    }
    return s;
}

void RenderWorkspace::update(studio::Clock::time_point now) {
    if (store_->session.generation != generation_) {
        generation_ = store_->session.generation;
        form_ = RenderForm{};
        queue_.clear();
        hybrid_ = HybridInfo{};
        hybridAsked_ = false;
        problem_.clear();
        callError_.clear();
        callRecovery_.clear();
        pendingJob_.clear();
        cards_.clear();
        outputsJson_ = nlohmann::json();
        outputsKnown_ = false;
        pathBuffer_[0] = '\0';
    }
    if (!pendingJob_.empty()) {
        const bool listed = std::any_of(store_->jobs.jobs.begin(), store_->jobs.jobs.end(),
                                        [&](const session::JobEntry& e) { return e.job.id == pendingJob_; });
        if (listed || now - pendingSince_ > std::chrono::seconds(5)) {
            pendingJob_.clear();
        }
    }
    if (!queue_.empty()) {
        QueueFacts qf;
        qf.submitEnabled = store_->availability.gate(session::tool::render_start).enabled() && !(host.projectAway && host.projectAway());
        qf.ownUnfinished = ownUnfinishedRenders(store_->jobs.jobs);
        qf.callInFlight = callInFlight_ || !pendingJob_.empty();
        if (queueDue(queue_, qf)) {
            if (auto next = queue_.take()) {
                const std::string why = submit(next->form, next->label);
                if (!why.empty()) {
                    callError_ = "A queued render was not started (" + next->label + "): " + why;
                    callRecovery_ = "Change the settings and add it again.";
                }
            }
        }
    }
    if (store_->workspace.current == shell::WorkspaceId::Render) {
        refreshOutputs(now);
        refreshRenderers();
    }
}

void RenderWorkspace::readOutputs() {
    cards_ = parseOutputs(outputsJson_);
    for (ResultCard& c : cards_) {
        c.older = standingOf(c) == OutputStanding::Older;
    }
}

void RenderWorkspace::projectMoved(const FolderMove& move) {
    moveForm(form_, move);
    std::snprintf(pathBuffer_, sizeof(pathBuffer_), "%s", form_.path.c_str());
    queue_.projectMoved(move);
    api::movePaths(outputsJson_, move);
    readOutputs();
}

void RenderWorkspace::refreshRenderers() {
    if (hybridAsked_ || form_.renderer != RendererChoice::Hybrid) {
        return;
    }
    if (!store_->availability.gate(session::tool::render_renderers).enabled()) {
        return;
    }
    hybridAsked_ = true;
    const std::uint64_t generation = store_->session.generation;
    session::CallSpec spec;
    spec.onDone = [this, generation](const api::CallResult& r) {
        if (store_->session.generation == generation && r.success) {
            hybrid_ = parseHybridInfo(r.result);
        }
    };
    (void)client_->call(session::tool::render_renderers, nlohmann::json::object(), std::move(spec));
}

void RenderWorkspace::refreshOutputs(studio::Clock::time_point now) {
    const std::size_t unfinished = store_->jobs.unfinished;
    const bool due = !outputsKnown_ || outputsDirty_ || unfinished < outputsUnfinished_ ||
                     now - outputsAt_ > std::chrono::seconds(15);
    if (store_->show.active || store_->show.performanceMode) {
        outputsDirty_ = outputsDirty_ || unfinished < outputsUnfinished_; // asked when the show is over
        outputsUnfinished_ = unfinished;
        return;
    }
    outputsUnfinished_ = unfinished;
    if (!due || outputsPending_) {
        return;
    }
    outputsAt_ = now;
    outputsDirty_ = false;
    if (const session::Gate g = store_->availability.gate(session::tool::output_list); !g.enabled()) {
        outputsKnown_ = true;
        outputsError_ = g.reason.empty() ? std::string("Outputs are not available") : g.reason;
        return;
    }
    outputsPending_ = true;
    const std::uint64_t generation = store_->session.generation;
    nlohmann::json args{{"limit", 200}};
    if (!store_->session.project.folder.empty()) {
        args["under"] = store_->session.project.folder;
    }
    session::CallSpec spec;
    spec.route = session::Route::Deferred; // walks the project's folders: never on the frame
    spec.onDone = [this, generation, folder = store_->session.project.folder](const api::CallResult& r) {
        outputsPending_ = false;
        if (store_->session.generation != generation || store_->session.project.folder != folder) {
            outputsKnown_ = false;
            return;
        }
        outputsKnown_ = true;
        if (r.success) {
            outputsJson_ = r.result;
            readOutputs();
            outputsError_.clear();
        } else {
            outputsError_ = r.error ? r.error->message : std::string("output.list failed");
        }
    };
    (void)client_->call(session::tool::output_list, std::move(args), std::move(spec));
}

// ---- actions -------------------------------------------------------------------------------------------------------

std::string RenderWorkspace::submit(const RenderForm& form, const std::string& label) {
    (void)label;
    const std::string at = stamp();
    RenderForm sent = inVideosFolder(form, videosFolder(), app::package::shownName(store_->session.project.file), at);
    const char* home = std::getenv("HOME");
    const OutputPlace place = outputPlace(sent, store_->session.project.folder, home != nullptr ? home : "");
    sent.path = place.path;
    const BuiltRequest built = buildStartRequest(sent, facts().songSeconds, at);
    if (!built.args) {
        return built.problem;
    }
    if (!place.problem.empty()) {
        return place.problem;
    }
    if (place.folder && host.allowFolder) {
        // Pressing Render on a path the person named is their word for it; a sequence's own folder is made here, so that
        // only it is opened and not the folder around it.
        std::error_code ec;
        std::filesystem::create_directory(*place.folder, ec);
        if (const std::string why = host.allowFolder(*place.folder); !why.empty()) {
            log::warn("render: {}", why);
            return cannotSaveTo(place.path);
        }
    }
    callInFlight_ = true;
    callError_.clear();
    callRecovery_.clear();
    const std::uint64_t generation = store_->session.generation;
    session::CallSpec spec;
    spec.onDone = [this, generation, path = built.args->at("path").get<std::string>()](const api::CallResult& r) {
        callInFlight_ = false;
        if (store_->session.generation != generation) {
            return;
        }
        if (r.success) {
            if (r.job) {
                pendingJob_ = *r.job;
                pendingSince_ = studio::Clock::now();
            }
            outputsDirty_ = true;
        } else if (r.error && r.error->code == ai::ToolErrorCode::PermissionDenied) {
            log::warn("render: {}", r.error->message); // written for a program; the person is told what to do
            callError_ = cannotSaveTo(path);
        } else if (r.error) {
            callError_ = r.error->message;
            callRecovery_ = r.error->recovery;
        } else {
            callError_ = "The render did not start.";
        }
    };
    (void)client_->call(session::tool::render_start, *built.args, std::move(spec));
    return {};
}

void RenderWorkspace::useTake(const std::string& name) {
    update(studio::Clock::now()); // a project opened since this page was last up resets the form: before, not after
    form_.take = name;
    form_.takeOffsetMs = 0.0;
    form_.output = RenderOutputKind::Video;
    form_.camera = RenderCameraChoice::Shot;
    form_.path = "renders/" + name + ".mp4";
    std::snprintf(pathBuffer_, sizeof(pathBuffer_), "%s", form_.path.c_str());
}

std::filesystem::path RenderWorkspace::videosFolder() const { return host.videosFolder ? host.videosFolder() : std::filesystem::path(); }

void RenderWorkspace::renderNow() {
    problem_ = submit(form_, {});
}

void RenderWorkspace::addToQueue() {
    const BuiltRequest built = buildStartRequest(form_, facts().songSeconds, "queued");
    const char* home = std::getenv("HOME");
    const RenderForm placed = inVideosFolder(form_, videosFolder(), app::package::shownName(store_->session.project.file), "queued");
    problem_ = built.args ? outputPlace(placed, store_->session.project.folder, home != nullptr ? home : "").problem : built.problem;
    if (problem_.empty()) {
        queue_.add(form_, built.label);
    }
}

void RenderWorkspace::runQueue() {
    queue_.run();
}

void RenderWorkspace::cancel(const std::string& job) {
    (void)client_->call(session::tool::job_cancel, nlohmann::json{{"id", job}});
}

// ---- layout --------------------------------------------------------------------------------------------------------

void RenderWorkspace::buildLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID centre = dockspace;
    ImGuiID left = 0;
    ImGuiID right = 0;
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.34f, &left, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.5f, &right, &centre);
    ImGui::DockBuilderDockWindow(kSettingsWindow, left);
    ImGui::DockBuilderDockWindow(kJobsWindow, centre);
    ImGui::DockBuilderDockWindow(kOutputsWindow, right);
    ImGui::DockBuilderFinish(dockspace);
}

void RenderWorkspace::draw(ImGuiID dockspace, bool rebuildLayout) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    if (rebuildLayout || node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0)) {
        buildLayout(dockspace);
    }
    if (beginRegion(kSettingsWindow)) {
        drawSettings();
    }
    ImGui::End();
    if (beginRegion(kJobsWindow)) {
        drawJobs();
    }
    ImGui::End();
    if (beginRegion(kOutputsWindow)) {
        drawOutputs();
    }
    ImGui::End();
}

// ---- Settings ------------------------------------------------------------------------------------------------------
//
// ADR-2672: the form reads top down as what a person decides: the action row first (Render is the primary), then the
// output (range, size, format, path), then the look (renderer, camera, tier). The project's encoding and what the
// editor does while a render runs are folded sections. Every row goes through the kit's responsive rows, so a panel
// dragged narrow puts labels above their fields instead of clipping them; what used to be a paragraph is a tooltip.

namespace {

// A combo whose items are `choices` (shown by `name`), `current` selected; true and `picked` set when another is chosen.
template <typename Name>
bool choiceCombo(const char* id, const std::vector<std::string>& choices, const std::string& current, Name name,
                 std::string& picked) {
    bool changed = false;
    if (ImGui::BeginCombo(id, name(current).c_str())) {
        for (const std::string& c : choices) {
            if (ImGui::Selectable(name(c).c_str(), c == current) && c != current) {
                picked = c;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

float checkboxWidth(const char* label) {
    return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label, nullptr, true).x;
}

float textWidth(std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }

} // namespace

// The project's own rendering: the values the project holds under `render` that every render of it uses.
void RenderWorkspace::drawProjectRows(const ProjectRenderFacts& f) {
    const studio::Clock::time_point now = studio::Clock::now();
    const session::Gate gate = fields_.gate();
    const auto gateTip = [&] {
        if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(gate);
            return true;
        }
        return false;
    };

    {
        const std::vector<std::string> codecs = host.codecs ? host.codecs() : std::vector<std::string>{};
        const std::string current = f.codec.empty() ? std::string("h264") : f.codec;
        const bool unavailable = std::find(codecs.begin(), codecs.end(), current) == codecs.end();
        kit::formRow("Codec");
        ImGui::SetNextItemWidth(kit::fit(160.0f));
        ImGui::BeginDisabled(!gate.enabled());
        std::string picked;
        if (choiceCombo("##codec", codecs, current, [](const std::string& c) { return c; }, picked)) {
            fields_.patch(edit::renderCodecLabel(picked), edit::renderFieldPatch("codec", current, picked), now);
        }
        ImGui::EndDisabled();
        if (!gateTip() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("The video codec. The list is what this machine's encoder can make.");
        }
        if (codecs.empty() || unavailable) {
            const char* why = codecs.empty() ? "no encoder here" : "not available here";
            kit::flow(textWidth(why));
            kit::fitText(why, palette().warning);
        }
    }

    double due = 0.0;
    kit::formRow("Quality");
    if (fields_.number("render.quality", "%.0f", f.quality, 0.5, edit::kMinQuality, edit::kMaxQuality, kit::fit(160.0f), gate,
                       now, due)) {
        const int quality = edit::clampQuality(due);
        fields_.patch(edit::renderQualityLabel(quality), edit::renderFieldPatch("quality", f.quality, quality), now);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("How many bits the video encoder spends. Not the render tier, which is how much work the renderer does per frame.");
    }

    // The pair the engine refuses (supersampling and AOVs): the control that would make it is drawn disabled, with why.
    const std::string conflict = edit::aovSupersampleConflict(f.aovs, 2.0);
    const std::string aovConflict = edit::aovSupersampleConflict("normal", f.supersample);
    kit::formRow("Supersample");
    {
        const session::Gate supersampleGate = !gate.enabled() ? gate
                                              : !conflict.empty() ? session::Gate{session::GateState::Disabled, "Turn the auxiliary passes off to supersample. " + conflict, {}}
                                                                  : gate;
        if (fields_.number("render.supersample", "%.2fx", f.supersample, 0.01, edit::kMinSupersample, edit::kMaxSupersample,
                           kit::fit(160.0f), supersampleGate, now, due)) {
            const double supersample = edit::clampSupersample(due);
            fields_.patch(edit::renderSupersampleLabel(supersample), edit::renderFieldPatch("supersample", f.supersample, supersample), now);
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Render at this multiple of the output size and resolve back down. 1.00x is off; it costs the square of what it says.");
    }

    kit::formRow("AOVs");
    {
        const std::vector<std::string> on = edit::aovsSelected(f.aovs);
        bool first = true;
        for (const std::string& name : edit::aovChoices()) {
            bool value = std::find(on.begin(), on.end(), name) != on.end();
            if (!first) {
                kit::flow(checkboxWidth(name.c_str()));
            }
            first = false;
            // Switching one on is refused while supersampling is above 1 (switching one off never is).
            const session::Gate aovGate = !gate.enabled() ? gate
                                          : (!value && !aovConflict.empty())
                                              ? session::Gate{session::GateState::Disabled, "Set supersampling to 1.00x first. " + aovConflict, {}}
                                              : gate;
            if (fields_.checkbox("aov." + name, name.c_str(), value, aovGate)) {
                fields_.patch(edit::renderAovLabel(name, value), edit::renderFieldPatch("aovs", f.aovs, edit::aovsWith(f.aovs, name, value)), now);
            }
        }
    }
    // ADR-186: the distance reductions the live path applies. Next to the tier in the engine's own list, a project value
    // here because the render reads it from the project.
    kit::formRow("Draw distance");
    {
        const std::string current = f.limits.empty() ? std::string("tier") : f.limits;
        ImGui::SetNextItemWidth(kit::fit(160.0f));
        ImGui::BeginDisabled(!gate.enabled());
        std::string picked;
        if (choiceCombo("##limits", edit::drawDistanceChoices(), current,
                        [](const std::string& c) { return edit::drawDistanceName(c); }, picked)) {
            fields_.patch(edit::renderDrawDistanceLabel(picked), edit::renderFieldPatch("limits", current, picked), now);
        }
        ImGui::EndDisabled();
        if (!gateTip() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Distance limits the live path applies so a frame fits in a frame.\n\n"
                              "tier's own  the render tier decides: offline lifts them, anything else keeps them.\n"
                              "live        keep them: a fast proof that matches the viewport.\n"
                              "unlimited   lift them at any tier: scatter draws its real mesh however distant, and "
                              "every character is posed every frame. Slower, sometimes much slower.");
        }
    }

    // The rest are a video's: the encoder, the audio and the machine's cores.
    if (form_.output == RenderOutputKind::Video) {
        kit::formRow("Encoder");
        {
            const std::string current = f.backend.empty() ? std::string("auto") : f.backend;
            ImGui::SetNextItemWidth(kit::fit(160.0f));
            ImGui::BeginDisabled(!gate.enabled());
            std::string picked;
            if (choiceCombo("##backend", edit::videoBackendChoices(), current, [](const std::string& c) { return c; },
                            picked)) {
                fields_.patch(edit::renderBackendLabel(picked), edit::renderFieldPatch("backend", current, picked), now);
            }
            ImGui::EndDisabled();
            if (!gateTip() && ImGui::IsItemHovered()) {
                const std::string have = host.videoBackends ? host.videoBackends() : std::string{};
                ImGui::SetTooltip("Which encoder writes the video: this build's own (native), ffmpeg, or whichever\n"
                                  "can make the codec (auto). The codec list follows it.%s%s",
                                  have.empty() ? "" : "\n\nThis build: ", have.c_str());
            }
        }
        kit::formRow("Audio");
        {
            bool mux = f.muxAudio;
            if (fields_.checkbox("render.muxAudio", "Mux the song", mux, gate)) {
                fields_.patch(edit::renderMuxAudioLabel(mux), edit::renderFieldPatch("muxAudio", f.muxAudio, mux), now);
            }
        }
        kit::formRow("Threads");
        if (fields_.number("render.encoderThreads", "%.0f", f.encoderThreads, 0.1, 0.0, edit::kMaxEncoderThreads,
                           kit::fit(160.0f), gate, now, due)) {
            const int threads = edit::clampEncoderThreads(due);
            fields_.patch(edit::renderEncoderThreadsLabel(threads), edit::renderFieldPatch("encoderThreads", f.encoderThreads, threads), now);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Threads compressing frames. 0 lets the job choose: one per core less one, capped at "
                              "sixteen, and always 1 for a video. Lower it to keep the machine responsive during a "
                              "render.");
        }
    }
    fields_.drawNote(now, 0.0f);
}

// How this window looks at a render: the editor's, not the project's (no document patch, no history entry).
void RenderWorkspace::drawPreviewRows() {
    if (host.viewportMatchesRender && host.setViewportMatchesRender) {
        bool match = host.viewportMatchesRender();
        if (ImGui::Checkbox("Viewport matches render", &match)) {
            host.setViewportMatchesRender(match);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lift the distance limits in the viewport so it shows what a render will.\n\n"
                              "A render keeps distant characters simulating and posed. Live playback does not, so past "
                              "the scene's thresholds a far body is simulated in steps and posed at a lower rate, "
                              "which reads as gliding. That is the editor, not the render.\n\n"
                              "Costs real time on a wide shot, so live playback does not do it by default. This is an "
                              "editor setting and is not saved in the project.");
        }
    }
    if (const ViewportSuspension susp = host.viewportSuspension ? host.viewportSuspension() : ViewportSuspension{}; susp.suspended) {
        kit::fitText(fmt::format("Viewport paused: {} frames not drawn", susp.framesNotDrawn), palette().processing);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("The world is not drawn into the canvas while a render runs, so the render gets the "
                              "machine. You are looking at the last frame before it started, not a live view.\n\n"
                              "The count shows the suspension is working. Turn it off in Settings to keep working "
                              "while a render goes.");
        }
    }
    if (RenderFramePreview* view = host.framePreview ? host.framePreview() : nullptr) {
        ImGui::Checkbox("Show output frames", &view->enabled);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", kRenderFramePreviewHelp);
        }
        if (view->enabled) {
            ImGui::BeginGroup();
            drawRenderFramePreview(*view);
            ImGui::EndGroup();
        }
    }
}

void RenderWorkspace::drawSettings() {
    const ProjectRenderFacts f = facts();
    const bool hasSong = f.songSeconds > 0.0;
    if (!hasSong && form_.wholeSong) {
        form_.wholeSong = false; // no audio: there is no song to take the length of
    }
    const float spacing = ImGui::GetStyle().ItemSpacing.x;

    // ---- the action row: Render is the primary; the queue's button shows once something is queued ----
    {
        const session::Gate gate = store_->availability.gate(session::tool::render_start);
        if (kit::dialogButton("Render", true, gate)) {
            renderNow();
        }
        kit::flow(std::max(kit::metrics().dialogButtonMinWidth, textWidth("Add to Queue") + kit::metrics().dialogButtonPadX * 2.0f));
        if (kit::dialogButton("Add to Queue", false, gate)) {
            addToQueue();
        }
        if (!queue_.empty()) {
            const std::string run = queue_.running() ? std::string("Pause Queue")
                                                     : fmt::format("Run Queue ({})", queue_.entries().size());
            kit::flow(std::max(kit::metrics().dialogButtonMinWidth, textWidth(run) + kit::metrics().dialogButtonPadX * 2.0f));
            if (kit::dialogButton(run.c_str())) {
                if (queue_.running()) {
                    queue_.pause();
                } else {
                    runQueue();
                }
            }
        }
        if (!problem_.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, palette().error);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(problem_.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        if (!callError_.empty()) {
            kit::errorBlock({}, callError_, callRecovery_);
        }
    }

    // ---- output: what is made, and where ----
    kit::gap(kit::Gap::Group);
    kit::strong("Output");
    if (!form_.take.empty()) {
        kit::formRow("Take");
        kit::monoText(form_.take, palette().textMuted);
        kit::flow(textWidth("Render the project instead"));
        if (ImGui::Button("Render the project instead###render.take.clear")) {
            form_.take.clear();
            form_.takeOffsetMs = 0.0;
            form_.path.clear();
            pathBuffer_[0] = '\0';
        }
        kit::formRow("Sound offset");
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputDouble("##takeoffset", &form_.takeOffsetMs, 0.0, 0.0, "%.0f ms");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Moves the take's sound earlier");
        }
    }
    if (form_.take.empty()) {
    kit::formRow("Range");
    {
        const kit::Segment seg[] = {{"Song", hasSong, true, "The project has no audio, so it has no song length", nullptr},
                                    {"Custom"}};
        const int c = kit::segmented("range", seg, 2, form_.wholeSong ? 0 : 1);
        if (c >= 0) {
            form_.wholeSong = c == 0;
        }
    }
    if (form_.wholeSong) {
        const std::string len = fmt::format("0:00 - {}", clockLabel(f.songSeconds));
        kit::flow(textWidth(len));
        kit::monoText(len, palette().textMuted);
    } else {
        kit::formNext(std::min(90.0f, ImGui::GetContentRegionAvail().x));
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputDouble("##start", &form_.start, 0.0, 0.0, "%.2f s");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Start, in seconds");
        }
        kit::flow(90.0f);
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputDouble("##end", &form_.end, 0.0, 0.0, "%.2f s");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("End, in seconds. The end is not included.");
        }
    }
    }

    kit::formRow("Size");
    {
        const std::string project = fmt::format("0 keeps the project's: {} x {}, {:g} fps", f.width, f.height, f.fps);
        const float x = textWidth("x");
        const float fieldW = 64.0f;
        ImGui::SetNextItemWidth(fieldW);
        ImGui::InputInt("##w", &form_.width, 0, 0);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Width in pixels. %s", project.c_str());
        }
        kit::flow(x + spacing + fieldW);
        muted("x", false);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(fieldW);
        ImGui::InputInt("##h", &form_.height, 0, 0);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Height in pixels. %s", project.c_str());
        }
        kit::flow(52.0f + spacing + textWidth("fps"));
        ImGui::SetNextItemWidth(52.0f);
        ImGui::InputDouble("##fps", &form_.fps, 0.0, 0.0, "%g");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Frames per second. %s", project.c_str());
        }
        ImGui::SameLine();
        muted("fps", false);
    }

    kit::formRow("Format");
    {
        const kit::Segment seg[] = {{"PNG", true, true, nullptr, "A folder of PNG frames"},
                                    {"EXR", true, true, nullptr, "A folder of EXR frames (linear, with any AOVs)"},
                                    {"Video", true, true, nullptr, "One video file, with the song"}};
        const int c = kit::segmented("output", seg, 3, static_cast<int>(form_.output));
        if (c >= 0) {
            form_.output = static_cast<RenderOutputKind>(c);
        }
    }
    {
        const char* choose = "Choose...";
        const float chooseW = kit::buttonWidth(choose);
        kit::formRow("Path");
        ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - chooseW - spacing));
        const std::string inVideos =
            inVideosFolder(form_, videosFolder(), app::package::shownName(store_->session.project.file), "<time>").path;
        const char* hint = !inVideos.empty() && form_.path.empty() ? inVideos.c_str()
                           : form_.output == RenderOutputKind::Video ? "renders/render-<time>.mp4"
                                                                     : "renders/render-<time>/";
        if (ImGui::InputTextWithHint("##path", hint, pathBuffer_, sizeof(pathBuffer_))) {
            form_.path = form_.personPath = pathBuffer_;
        }
        if (ImGui::IsItemHovered() && pathBuffer_[0] != 0) {
            ImGui::SetTooltip("%s", pathBuffer_);
        }
        kit::flow(chooseW);
        ImGui::BeginDisabled(!host.chooseOutput);
        if (ImGui::Button(choose) && host.chooseOutput) {
            // A video is a file and a sequence is a folder full of them: two different questions.
            host.chooseOutput(form_.output == RenderOutputKind::Video, [this](std::string chosen) {
                if (chosen.empty()) {
                    return;
                }
                form_.path = form_.personPath = pathForForm(chosen, store_->session.project.folder);
                std::snprintf(pathBuffer_, sizeof(pathBuffer_), "%s", form_.path.c_str());
            });
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Pick where the render goes. A folder for PNG or EXR frames, a file for a video. Inside the\n"
                              "project folder it is kept relative to it.");
        }
    }

    // ---- look: how it is drawn ----
    kit::gap(kit::Gap::Group);
    kit::strong("Look");
    kit::formRow("Renderer");
    {
        const kit::Segment seg[] = {
            {"Raster", true, true, nullptr, "The real-time renderer, offline: every effect the scene has."},
            {"Hybrid", true, true, nullptr,
             "The path tracer draws the opaque surfaces and the raster everything else. Slower."}};
        const int c = kit::segmented("renderer", seg, 2, static_cast<int>(form_.renderer));
        if (c >= 0) {
            form_.renderer = static_cast<RendererChoice>(c);
        }
    }
    if (form_.renderer == RendererChoice::Hybrid) {
        const std::string keeps = fmt::format("0 keeps the project's: {} samples, {} bounces", hybrid_.samples, hybrid_.bounces);
        kit::formNext(-1.0f);
        ImGui::SetNextItemWidth(64.0f);
        ImGui::InputInt("samples", &form_.samples, 0, 0);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", keeps.c_str());
        }
        kit::flow(52.0f + ImGui::GetStyle().ItemInnerSpacing.x + textWidth("bounces"));
        ImGui::SetNextItemWidth(52.0f);
        ImGui::InputInt("bounces", &form_.bounces, 0, 0);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", keeps.c_str());
        }
        form_.samples = form_.samples <= 0 ? 0 : std::clamp(form_.samples, hybrid_.samplesMin, hybrid_.samplesMax);
        form_.bounces = form_.bounces <= 0 ? 0 : std::clamp(form_.bounces, hybrid_.bouncesMin, hybrid_.bouncesMax);
        kit::flow(checkboxWidth("denoise"));
        ImGui::BeginDisabled(!hybrid_.denoiseAvailable);
        bool denoise = form_.denoiseOverride ? form_.denoise : hybrid_.denoise;
        if (ImGui::Checkbox("denoise", &denoise)) {
            form_.denoiseOverride = true;
            form_.denoise = denoise;
        }
        ImGui::EndDisabled();
        if (!hybrid_.denoiseAvailable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("This build has no denoiser.");
        }
    }

    kit::formRow("Camera");
    {
        const std::string current = form_.camera == RenderCameraChoice::Shot       ? "Shot (the film's director)"
                                    : form_.camera == RenderCameraChoice::Viewport ? "Viewport (as drawn now)"
                                                                                   : form_.cameraName;
        ImGui::BeginDisabled(!form_.take.empty()); // a take is seen through the film's camera
        if (ImGui::BeginCombo("##camera", current.c_str())) {
            if (ImGui::Selectable("Shot (the film's director)", form_.camera == RenderCameraChoice::Shot)) {
                form_.camera = RenderCameraChoice::Shot;
            }
            if (ImGui::Selectable("Viewport (as drawn now)", form_.camera == RenderCameraChoice::Viewport)) {
                form_.camera = RenderCameraChoice::Viewport;
            }
            for (const std::string& name : host.cameraNames ? host.cameraNames() : std::vector<std::string>{}) {
                if (ImGui::Selectable(name.c_str(),
                                      form_.camera == RenderCameraChoice::Named && form_.cameraName == name)) {
                    form_.camera = RenderCameraChoice::Named;
                    form_.cameraName = name;
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", current.c_str());
        }
        ImGui::EndDisabled();
    }
    kit::formRow("Tier", -1.0f);
    {
        static const char* const names[] = {"Project's", "Preview", "Realtime", "High", "Offline"};
        const std::string shown = form_.tier == RenderTierChoice::Project
                                      ? fmt::format("Project's ({})", f.tier.empty() ? std::string("offline") : f.tier)
                                      : names[static_cast<int>(form_.tier)];
        ImGui::SetNextItemWidth(kit::fit(160.0f));
        if (ImGui::BeginCombo("##tier", shown.c_str())) {
            for (int i = 0; i < 5; ++i) {
                if (ImGui::Selectable(names[i], static_cast<int>(form_.tier) == i)) {
                    form_.tier = static_cast<RenderTierChoice>(i);
                }
            }
            ImGui::EndCombo();
        }
        kit::flow(checkboxWidth("pre-roll"));
        ImGui::Checkbox("pre-roll", &form_.preRoll);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("A range that starts after 0 plays the frames before it first, so particles, motion blur "
                              "and clouds match a render from 0. Off is a quick preview without the first two.");
        }
    }

    // ---- folded: set once, rarely looked at ----
    kit::gap(kit::Gap::Group);
    if (ImGui::CollapsingHeader("Project encoding")) {
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Saved in the project: every render of it uses these.");
        }
        drawProjectRows(f);
    } else if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Codec, quality, supersampling, AOVs and draw distance: saved in the project, used by every "
                          "render of it.");
    }
    if (ImGui::CollapsingHeader("While rendering")) {
        drawPreviewRows();
    } else if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("What the editor shows while a render runs (not saved in the project).");
    }
}

// ---- Jobs ----------------------------------------------------------------------------------------------------------

void RenderWorkspace::drawJobs() {
    const Palette& p = palette();
    const std::vector<JobRow> rows = jobRows(store_->jobs.jobs);
    if (rows.empty() && queue_.empty()) {
        muted("No renders yet.");
        return;
    }
    for (const QueuedRender& q : queue_.entries()) {
        ImGui::PushID(static_cast<int>(q.id));
        const char* remove = "Remove";
        kit::row(); // the row's text on its Remove button's baseline
        ImGui::PushStyleColor(ImGuiCol_Text, p.waiting);
        ImGui::TextUnformatted(kit::icon::kHeld);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        {
            // The title takes what the Remove button leaves.
            const float room = std::max(40.0f, ImGui::GetContentRegionAvail().x - kit::buttonWidth(remove) -
                                                    ImGui::GetStyle().ItemSpacing.x);
            const std::string t = kit::ellipsize("You: " + q.label, room, [](std::string_view s) { return textWidth(s); });
            ImGui::TextUnformatted(t.c_str());
        }
        kit::flow(kit::buttonWidth(remove));
        const bool removed = ImGui::Button(remove);
        kit::caption(queue_.running() ? "queued: waits for the previous" : "queued: Run Queue starts it", true);
        ImGui::PopID();
        if (removed) {
            queue_.remove(q.id);
            break;
        }
    }
    for (const JobRow& r : rows) {
        ImGui::PushID(r.id.c_str());
        const char* cancelLabel = "Cancel";
        const float side = r.canCancel ? kit::buttonWidth(cancelLabel) + ImGui::GetStyle().ItemSpacing.x : 0.0f;
        kit::row();
        ImGui::PushStyleColor(ImGuiCol_Text, toneColour(r.tone));
        ImGui::TextUnformatted(toneGlyph(r.tone));
        ImGui::PopStyleColor();
        ImGui::SameLine();
        {
            const float room = std::max(40.0f, ImGui::GetContentRegionAvail().x - side);
            const std::string t = kit::ellipsize(r.title, room, [](std::string_view s) { return textWidth(s); });
            ImGui::TextUnformatted(t.c_str());
            if (t.size() != r.title.size() && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", r.title.c_str());
            }
        }
        if (r.canCancel) {
            kit::flow(kit::buttonWidth(cancelLabel));
            const session::Gate gate = store_->availability.gate(session::tool::job_cancel);
            if (kit::gatedButton(cancelLabel, gate)) {
                cancel(r.id);
            }
        }
        // The status under the title, in its tone; a cancel hint beside it when it fits.
        std::string status = r.status;
        if (!r.canCancel && !r.cancelHint.empty()) {
            status += " (" + r.cancelHint + ")";
        }
        kit::fitText(status, r.tone == JobTone::Failed ? p.error : p.textMuted);
        if (r.showProgress) {
            ImGui::ProgressBar(static_cast<float>(r.progress), ImVec2(-FLT_MIN, 6.0f), "");
        }
        if (!r.detail.empty()) {
            muted(r.detail);
        }
        kit::gap(kit::Gap::Group);
        ImGui::PopID();
    }
}

// ---- Outputs -------------------------------------------------------------------------------------------------------

void RenderWorkspace::drawOutputs() {
    if (!outputsError_.empty()) {
        kit::errorBlock("output.list", outputsError_, "Outputs are listed again when a render finishes.");
        return;
    }
    if (cards_.empty()) {
        muted(outputsKnown_ ? "Nothing rendered into this project yet." : "Listing the project's outputs...");
        return;
    }
    for (const ResultCard& card : cards_) {
        drawCard(card);
    }
}

void RenderWorkspace::drawCard(const ResultCard& card) {
    const Palette& p = palette();
    ImGui::PushID(card.job.c_str());
    const std::string standing = standingLabel(card);
    const float chipW = standing.empty() ? 0.0f : textWidth(standing) + 16.0f + ImGui::GetStyle().ItemSpacing.x;
    kit::row(); // the title on its chip's line
    {
        const float room = std::max(40.0f, ImGui::GetContentRegionAvail().x - chipW);
        const std::string t = kit::ellipsize(card.title, room, [](std::string_view s) { return textWidth(s); });
        kit::strong(t);
        if (t.size() != card.title.size() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", card.title.c_str());
        }
    }
    if (!standing.empty()) {
        kit::flow(chipW);
        const OutputStanding s = standingOf(card);
        kit::chip("standing", standing, card.present ? (s == OutputStanding::Current ? p.success : p.accentMuted) : p.error,
                  p.text);
    }
    kit::fitText(fmt::format("{}{} - {}{}{}", card.kind == ResultKind::Clip ? "clip" : "still",
                             card.frames > 1 ? fmt::format(", {} frames", card.frames) : std::string(), whenLabel(card.at),
                             card.tier.empty() ? std::string() : ", " + card.tier,
                             card.author.empty() ? std::string() : ", " + card.author),
                 p.textMuted);
    if (const std::string label = finalLabel(card); !label.empty()) { // ADR-3448
        kit::fitText(label, card.isFinal.value_or(false) ? p.text : p.draft);
    }
    const std::string file = revealFile(card);
    ImGui::BeginDisabled(file.empty() || !card.present);
    if (ImGui::Button("Show in Finder") && host.reveal) {
        host.reveal(file);
    }
    ImGui::EndDisabled();
    const bool review = canReview(card);
    kit::flow(kit::buttonWidth("Review in Create"));
    ImGui::BeginDisabled(!review);
    if (ImGui::Button("Review in Create") && host.review) {
        host.review(reviewPairFor(cards_, card));
    }
    ImGui::EndDisabled();
    if (!review && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Review compares stills. A video, or a result whose file is gone, cannot be reviewed.");
    }
    kit::flow(kit::buttonWidth("Copy Path"));
    if (ImGui::Button("Copy Path") && host.copy) {
        host.copy(file);
    }
    kit::gap(kit::Gap::Group);
    ImGui::PopID();
}

} // namespace avgen::ui::workspace
