#include "ui/workspace/render_workspace.hpp"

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

void heading(std::string_view text) {
    kit::StrongScope strong;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

// A label in a fixed first column, then the control on the same line. The label sits on the controls' text baseline
// (it comes first on the line, so ImGui would otherwise draw it 3 pt high: plan R1).
float labelColumn() { return ImGui::GetStyle().WindowPadding.x + kit::metrics().formLabelColumn; }
void label(const char* text) {
    ImGui::AlignTextToFramePadding();
    muted(text, false);
    ImGui::SameLine(labelColumn());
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
        callCode_.clear();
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
        qf.submitEnabled = store_->availability.gate(session::tool::render_start).enabled();
        qf.ownUnfinished = ownUnfinishedRenders(store_->jobs.jobs);
        qf.callInFlight = callInFlight_ || !pendingJob_.empty();
        if (queueDue(queue_, qf)) {
            if (auto next = queue_.take()) {
                const std::string why = submit(next->form, next->label);
                if (!why.empty()) {
                    callError_ = "A queued render was not started (" + next->label + "): " + why;
                    callRecovery_ = "Change the settings and add it again.";
                    callCode_ = "queue";
                }
            }
        }
    }
    if (store_->workspace.current == shell::WorkspaceId::Render) {
        refreshOutputs(now);
        refreshRenderers();
    }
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
    outputsUnfinished_ = unfinished;
    if (!due || outputsPending_) {
        return;
    }
    outputsAt_ = now;
    outputsDirty_ = false;
    if (const session::Gate g = store_->availability.gate(session::tool::output_list); !g.enabled()) {
        outputsKnown_ = true;
        outputsError_ = g.reason.empty() ? std::string("Outputs are not in this build") : g.reason;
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
    spec.onDone = [this, generation](const api::CallResult& r) {
        outputsPending_ = false;
        if (store_->session.generation != generation) {
            outputsKnown_ = false;
            return;
        }
        outputsKnown_ = true;
        if (r.success) {
            outputsJson_ = r.result;
            cards_ = parseOutputs(outputsJson_);
            for (ResultCard& c : cards_) {
                c.older = standingOf(c) == OutputStanding::Older;
            }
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
    const BuiltRequest built = buildStartRequest(form, facts().songSeconds, stamp());
    if (!built.args) {
        return built.problem;
    }
    callInFlight_ = true;
    callError_.clear();
    callRecovery_.clear();
    callCode_.clear();
    const std::uint64_t generation = store_->session.generation;
    session::CallSpec spec;
    spec.onDone = [this, generation](const api::CallResult& r) {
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
        } else if (r.error) {
            callCode_ = ai::toolErrorCodeName(r.error->code);
            callError_ = r.error->message;
            callRecovery_ = r.error->recovery;
        } else {
            callError_ = "render.start failed";
        }
    };
    (void)client_->call(session::tool::render_start, *built.args, std::move(spec));
    return {};
}

void RenderWorkspace::renderNow() {
    problem_ = submit(form_, {});
}

void RenderWorkspace::addToQueue() {
    const BuiltRequest built = buildStartRequest(form_, facts().songSeconds, "queued");
    problem_ = built.args ? std::string() : built.problem;
    if (built.args) {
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

// The project's own rendering: the four values the project holds under `render` that every render of it uses.
void RenderWorkspace::drawProjectRows(const ProjectRenderFacts& f) {
    const studio::Clock::time_point now = studio::Clock::now();
    const session::Gate gate = fields_.gate();
    label("Project");
    muted("Used by every render of this project.", false);

    label("Codec");
    {
        std::vector<std::string> codecs = host.codecs ? host.codecs() : std::vector<std::string>{};
        const std::string current = f.codec.empty() ? std::string("h264") : f.codec;
        const bool unavailable = std::find(codecs.begin(), codecs.end(), current) == codecs.end();
        ImGui::BeginDisabled(!gate.enabled());
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::BeginCombo("##codec", current.c_str())) {
            for (const std::string& c : codecs) {
                if (ImGui::Selectable(c.c_str(), c == current) && c != current) {
                    fields_.patch(edit::renderCodecLabel(c), edit::renderFieldPatch("codec", current, c), now);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(gate);
        }
        if (codecs.empty()) {
            ImGui::SameLine();
            muted("no video encoder on this machine", false);
        } else if (unavailable) {
            ImGui::SameLine();
            muted("not available here", false);
        }
    }

    double due = 0.0;
    label("Quality");
    if (fields_.number("render.quality", "%.0f", f.quality, 0.5, edit::kMinQuality, edit::kMaxQuality, 160.0f, gate, now, due)) {
        const int quality = edit::clampQuality(due);
        fields_.patch(edit::renderQualityLabel(quality), edit::renderFieldPatch("quality", f.quality, quality), now);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("How many bits the video encoder spends. Not the render tier, which is how much work the renderer does per frame.");
    }

    // The pair the engine refuses (supersampling and AOVs): the control that would make it is drawn disabled, with why.
    const std::string conflict = edit::aovSupersampleConflict(f.aovs, 2.0);
    const std::string aovConflict = edit::aovSupersampleConflict("normal", f.supersample);
    label("Supersample");
    {
        const session::Gate supersampleGate = !gate.enabled() ? gate
                                              : !conflict.empty() ? session::Gate{session::GateState::Disabled, "Turn the auxiliary passes off to supersample. " + conflict, {}}
                                                                  : gate;
        if (fields_.number("render.supersample", "%.2fx", f.supersample, 0.01, edit::kMinSupersample, edit::kMaxSupersample, 160.0f, supersampleGate, now, due)) {
            const double supersample = edit::clampSupersample(due);
            fields_.patch(edit::renderSupersampleLabel(supersample), edit::renderFieldPatch("supersample", f.supersample, supersample), now);
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Render at this multiple of the output size and resolve back down. 1.00x is off; it costs the square of what it says.");
    }

    label("AOVs");
    {
        const std::vector<std::string> on = edit::aovsSelected(f.aovs);
        bool first = true;
        for (const std::string& name : edit::aovChoices()) {
            bool value = std::find(on.begin(), on.end(), name) != on.end();
            if (!first && ImGui::GetContentRegionAvail().x > 90.0f) {
                ImGui::SameLine();
            } else if (!first) {
                label("");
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
    label("Draw dist.");
    {
        const std::vector<std::string> choices = edit::drawDistanceChoices();
        const std::string current = f.limits.empty() ? std::string("tier") : f.limits;
        ImGui::BeginDisabled(!gate.enabled());
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::BeginCombo("##limits", edit::drawDistanceName(current).c_str())) {
            for (const std::string& c : choices) {
                if (ImGui::Selectable(edit::drawDistanceName(c).c_str(), c == current) && c != current) {
                    fields_.patch(edit::renderDrawDistanceLabel(c), edit::renderFieldPatch("limits", current, c), now);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(gate);
        } else if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Distance limits the live path applies so a frame fits in a frame.\n\n"
                              "tier's own  the render tier decides: offline lifts them, anything else keeps them.\n"
                              "live        keep them: a fast proof that matches the viewport.\n"
                              "unlimited   lift them at any tier: scatter draws its real mesh however distant, every\n"
                              "            character is posed every frame. Slower, sometimes much slower.");
        }
    }

    // The rest are a video's: the encoder, the audio and the machine's cores.
    if (form_.output == RenderOutputKind::Video) {
        label("Backend");
        {
            const std::vector<std::string> choices = edit::videoBackendChoices();
            const std::string current = f.backend.empty() ? std::string("auto") : f.backend;
            ImGui::BeginDisabled(!gate.enabled());
            ImGui::SetNextItemWidth(160.0f);
            if (ImGui::BeginCombo("##backend", current.c_str())) {
                for (const std::string& c : choices) {
                    if (ImGui::Selectable(c.c_str(), c == current) && c != current) {
                        fields_.patch(edit::renderBackendLabel(c), edit::renderFieldPatch("backend", current, c), now);
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                kit::gateTooltip(gate);
            } else if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Which encoder writes the video: this build's own (native), ffmpeg, or whichever\n"
                                  "can make the codec (auto). The codec list follows it.");
            }
            if (host.videoBackends) {
                const std::string text = host.videoBackends();
                if (!text.empty()) {
                    label("");
                    muted(text);
                }
            }
        }
        label("Audio");
        {
            bool mux = f.muxAudio;
            if (fields_.checkbox("render.muxAudio", "mux audio", mux, gate)) {
                fields_.patch(edit::renderMuxAudioLabel(mux), edit::renderFieldPatch("muxAudio", f.muxAudio, mux), now);
            }
        }
        label("Encoders");
        if (fields_.number("render.encoderThreads", "%.0f", f.encoderThreads, 0.1, 0.0, edit::kMaxEncoderThreads, 160.0f, gate,
                           now, due)) {
            const int threads = edit::clampEncoderThreads(due);
            fields_.patch(edit::renderEncoderThreadsLabel(threads), edit::renderFieldPatch("encoderThreads", f.encoderThreads, threads), now);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Threads compressing frames. 0 lets the job choose: one per core less one, capped at sixteen,\n"
                              "and always 1 for a video because the muxer is sequential. Lower it when you want the\n"
                              "machine back while a render goes.");
        }
    }
    fields_.drawNote(now, labelColumn()); // no empty label here: it would leave the next row on this line
}

// How this window looks at a render: the editor's, not the project's (no document patch, no history entry).
void RenderWorkspace::drawPreviewRows() {
    label("Preview");
    if (host.viewportMatchesRender && host.setViewportMatchesRender) {
        bool match = host.viewportMatchesRender();
        if (ImGui::Checkbox("Viewport matches render", &match)) {
            host.setViewportMatchesRender(match);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lift the distance limits in the viewport, so it shows what a render will.\n\n"
                              "A render already lifts them: distant characters keep simulating and stay posed. Live\n"
                              "playback does not, so past the scene's thresholds a far body is simulated in steps and\n"
                              "posed at a lower rate, which reads as gliding. That is the editor, not the deliverable.\n\n"
                              "Costs real time on a wide shot, which is why live playback does not do it by default.\n"
                              "This is the editor's setting and is not saved in the project.");
        }
    }
    if (const ViewportSuspension susp = host.viewportSuspension ? host.viewportSuspension() : ViewportSuspension{}; susp.suspended) {
        label("");
        ImGui::PushStyleColor(ImGuiCol_Text, palette().processing);
        ImGui::Text("viewport suspended -- %llu frames not drawn", static_cast<unsigned long long>(susp.framesNotDrawn));
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("The world is not being drawn into the canvas while a render runs, so the render gets the\n"
                              "machine. What you are looking at is the last frame before it started, not a live view.\n\n"
                              "The count is here so you can tell a suspension that is working from one that is only\n"
                              "switched on. Turn it off in Settings to keep working while a render goes.");
        }
    }
    if (RenderFramePreview* view = host.framePreview ? host.framePreview() : nullptr) {
        label("");
        ImGui::Checkbox("Show output frames", &view->enabled);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", kRenderFramePreviewHelp);
        }
        if (view->enabled) {
            label("");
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

    label("Range");
    {
        const kit::Segment seg[] = {{"Song", hasSong, true, "The project has no audio, so it has no song length", nullptr},
                                    {"Custom"}};
        const int c = kit::segmented("range", seg, 2, form_.wholeSong ? 0 : 1);
        if (c >= 0) {
            form_.wholeSong = c == 0;
        }
    }
    if (form_.wholeSong) {
        ImGui::SameLine();
        kit::monoText(fmt::format("0:00 - {}", clockLabel(f.songSeconds)), palette().textMuted);
    } else {
        label("");
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputDouble("##start", &form_.start, 0.0, 0.0, "%.2f s");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputDouble("##end", &form_.end, 0.0, 0.0, "%.2f s");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Start and end in seconds. The end is not included.");
        }
    }

    label("Size");
    ImGui::SetNextItemWidth(70.0f);
    ImGui::InputInt("##w", &form_.width, 0, 0);
    ImGui::SameLine();
    muted("x", false);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70.0f);
    ImGui::InputInt("##h", &form_.height, 0, 0);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(60.0f);
    ImGui::InputDouble("##fps", &form_.fps, 0.0, 0.0, "%g");
    ImGui::SameLine();
    muted("fps", false);
    label("");
    muted(fmt::format("Leave at 0 for the project's: {} x {}, {:g} fps", f.width, f.height, f.fps));

    label("Output");
    {
        const kit::Segment seg[] = {{"PNG"}, {"EXR"}, {"Video"}};
        const int c = kit::segmented("output", seg, 3, static_cast<int>(form_.output));
        if (c >= 0) {
            form_.output = static_cast<RenderOutputKind>(c);
        }
    }
    label("Path");
    ImGui::SetNextItemWidth(-90.0f);
    const char* hint = form_.output == RenderOutputKind::Video ? "renders/render-<time>.mp4" : "renders/render-<time>/";
    if (ImGui::InputTextWithHint("##path", hint, pathBuffer_, sizeof(pathBuffer_))) {
        form_.path = pathBuffer_;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!host.chooseOutput);
    if (ImGui::Button("Choose...") && host.chooseOutput) {
        // A video is a file and a sequence is a folder full of them: two different questions.
        host.chooseOutput(form_.output == RenderOutputKind::Video, [this](std::string chosen) {
            if (chosen.empty()) {
                return;
            }
            form_.path = pathForForm(chosen, store_->session.project.folder);
            std::snprintf(pathBuffer_, sizeof(pathBuffer_), "%s", form_.path.c_str());
        });
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Pick where the render goes. A folder for PNG or EXR frames, a file for a video. Inside the\n"
                          "project folder it is kept relative to it.");
    }

    label("Renderer");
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
        label("");
        ImGui::SetNextItemWidth(70.0f);
        ImGui::InputInt("samples", &form_.samples, 0, 0);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(60.0f);
        ImGui::InputInt("bounces", &form_.bounces, 0, 0);
        form_.samples = form_.samples <= 0 ? 0 : std::clamp(form_.samples, hybrid_.samplesMin, hybrid_.samplesMax);
        form_.bounces = form_.bounces <= 0 ? 0 : std::clamp(form_.bounces, hybrid_.bouncesMin, hybrid_.bouncesMax);
        label("");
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
        label("");
        muted(fmt::format("0 keeps the project's: {} samples, {} bounces", hybrid_.samples, hybrid_.bounces));
    }

    label("Camera");
    {
        std::string current = form_.camera == RenderCameraChoice::Shot       ? "Shot (the film's director)"
                              : form_.camera == RenderCameraChoice::Viewport ? "Viewport (as drawn now)"
                                                                             : form_.cameraName;
        ImGui::SetNextItemWidth(-FLT_MIN);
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
    }
    label("Tier");
    {
        static const char* const names[] = {"Project's", "Preview", "Realtime", "High", "Offline"};
        std::string shown = form_.tier == RenderTierChoice::Project
                                ? fmt::format("Project's ({})", f.tier.empty() ? std::string("offline") : f.tier)
                                : names[static_cast<int>(form_.tier)];
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::BeginCombo("##tier", shown.c_str())) {
            for (int i = 0; i < 5; ++i) {
                if (ImGui::Selectable(names[i], static_cast<int>(form_.tier) == i)) {
                    form_.tier = static_cast<RenderTierChoice>(i);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::Checkbox("pre-roll", &form_.preRoll);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("A range that starts after 0 plays the frames before it first, so clouds and particles\n"
                              "are as they would be in a render from 0. Off is a quick preview.");
        }
    }

    kit::gap(kit::Gap::Group);
    ImGui::Separator();
    kit::gap(kit::Gap::Group);
    drawProjectRows(f);
    kit::gap(kit::Gap::Group);
    drawPreviewRows();

    kit::gap(kit::Gap::Section);
    const session::Gate gate = store_->availability.gate(session::tool::render_start);
    if (kit::dialogButton("Render", true, gate)) {
        renderNow();
    }
    ImGui::SameLine();
    if (kit::dialogButton("Add to Queue", false, gate)) {
        addToQueue();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(queue_.empty());
    if (kit::dialogButton(queue_.running() ? "Pause Queue" : fmt::format("Run Queue ({})", queue_.entries().size()).c_str())) {
        if (queue_.running()) {
            queue_.pause();
        } else {
            runQueue();
        }
    }
    ImGui::EndDisabled();
    if (!problem_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().error);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(problem_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (!callError_.empty()) {
        kit::errorBlock(callCode_, callError_, callRecovery_);
    }
}

// ---- Jobs ----------------------------------------------------------------------------------------------------------

void RenderWorkspace::drawJobs() {
    heading("Jobs");
    ImGui::Separator();
    const Palette& p = palette();
    const std::vector<JobRow> rows = jobRows(store_->jobs.jobs);
    if (rows.empty() && queue_.empty()) {
        muted("No renders yet. Render starts one; the assistant's renders show here too.");
        return;
    }
    for (const QueuedRender& q : queue_.entries()) {
        ImGui::PushID(static_cast<int>(q.id));
        ImGui::AlignTextToFramePadding(); // the row's text on its Remove button's baseline
        ImGui::PushStyleColor(ImGuiCol_Text, p.waiting);
        ImGui::TextUnformatted(kit::icon::kHeld);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted(("You: " + q.label).c_str());
        ImGui::SameLine();
        muted(queue_.running() ? "queued (waits for the previous)" : "queued (press Run queue)", false);
        ImGui::SameLine();
        if (ImGui::Button("Remove")) {
            queue_.remove(q.id);
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    for (const JobRow& r : rows) {
        ImGui::PushID(r.id.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, toneColour(r.tone));
        ImGui::TextUnformatted(toneGlyph(r.tone));
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted(r.title.c_str());
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, r.tone == JobTone::Failed ? p.error : p.textMuted);
        ImGui::TextUnformatted(r.status.c_str());
        ImGui::PopStyleColor();
        if (r.canCancel) {
            ImGui::SameLine();
            const session::Gate gate = store_->availability.gate(session::tool::job_cancel);
            if (kit::gatedButton("Cancel", gate)) {
                cancel(r.id);
            }
        } else if (!r.cancelHint.empty()) {
            ImGui::SameLine();
            muted("(" + r.cancelHint + ")", false);
        }
        if (r.showProgress) {
            ImGui::ProgressBar(static_cast<float>(r.progress), ImVec2(-FLT_MIN, 6.0f), "");
        }
        if (!r.detail.empty()) {
            muted(r.detail);
        }
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        ImGui::PopID();
    }
}

// ---- Outputs -------------------------------------------------------------------------------------------------------

void RenderWorkspace::drawOutputs() {
    heading("Outputs");
    ImGui::SameLine();
    muted("this project", false);
    ImGui::Separator();
    if (!outputsError_.empty()) {
        kit::errorBlock("output.list", outputsError_, "Outputs are listed again when a render finishes.");
        return;
    }
    if (cards_.empty()) {
        muted(outputsKnown_ ? "Nothing rendered into this project yet. A finished render is listed here, newest first."
                            : "Listing the project's outputs...");
        return;
    }
    for (const ResultCard& card : cards_) {
        drawCard(card);
    }
}

void RenderWorkspace::drawCard(const ResultCard& card) {
    const Palette& p = palette();
    ImGui::PushID(card.job.c_str());
    ImGui::AlignTextToFramePadding(); // the title on its chip's line
    ImGui::TextUnformatted(card.title.c_str());
    const std::string standing = standingLabel(card);
    if (!standing.empty()) {
        ImGui::SameLine();
        const OutputStanding s = standingOf(card);
        kit::chip("standing", standing, card.present ? (s == OutputStanding::Current ? p.success : p.accentMuted) : p.error,
                  p.text);
    }
    muted(fmt::format("{}{} - {}{}{}", card.kind == ResultKind::Clip ? "clip" : "still",
                      card.frames > 1 ? fmt::format(", {} frames", card.frames) : std::string(), whenLabel(card.at),
                      card.tier.empty() ? std::string() : ", " + card.tier,
                      card.author.empty() ? std::string() : ", " + card.author),
          false);
    const std::string file = revealFile(card);
    ImGui::BeginDisabled(file.empty() || !card.present);
    if (ImGui::Button("Show in Finder") && host.reveal) {
        host.reveal(file);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool review = canReview(card);
    ImGui::BeginDisabled(!review);
    if (ImGui::Button("Review in Create") && host.review) {
        host.review(reviewPairFor(cards_, card));
    }
    ImGui::EndDisabled();
    if (!review && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Review compares stills. A video, or a result whose file is gone, cannot be reviewed.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy Path") && host.copy) {
        host.copy(file);
    }
    kit::gap(kit::Gap::Group);
    ImGui::PopID();
}

} // namespace avgen::ui::workspace
