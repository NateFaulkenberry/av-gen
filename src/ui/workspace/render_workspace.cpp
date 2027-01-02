#include "ui/workspace/render_workspace.hpp"

#include "app/project_package.hpp"
#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/page_parts.hpp"
#include "ui/kit/sized_columns.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/edit/render_edit_logic.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kBodyWindow = "Render###render.body";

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
        badPlace_ = false;
        started_.clear();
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
                    badPlace_ = false; // the queued one's place, not the one on the page
                }
            }
        }
    }
    if (store_->workspace.current == shell::WorkspaceId::Render) {
        refreshRenderers();
    }
    // Overview shows the newest ones too. Elsewhere they are read when the project opens and when a job is over: Home's
    // picture of it is made of the newest.
    const bool shown = store_->workspace.current == shell::WorkspaceId::Render || store_->workspace.current == shell::WorkspaceId::Overview;
    if (shown || (store_->session.projectOpen() && (!outputsKnown_ || outputsDirty_ || store_->jobs.unfinished < outputsUnfinished_))) {
        refreshOutputs(now);
    }
    outputsUnfinished_ = std::max(outputsUnfinished_, store_->jobs.unfinished);
}

void RenderWorkspace::readOutputs() {
    cards_ = parseOutputs(outputsJson_);
    for (ResultCard& c : cards_) {
        c.older = standingOf(c) == OutputStanding::Older;
    }
}

void RenderWorkspace::showOutputs(nlohmann::json outputs) {
    outputsJson_ = std::move(outputs);
    readOutputs();
    outputsKnown_ = outputsFed_ = true;
    outputsError_.clear();
}

studio::OverviewResults RenderWorkspace::overviewResults() const {
    if (store_->session.generation != generation_) { // another project: these are not its own
        return {};
    }
    studio::OverviewResults r = latestResults(cards_, std::chrono::system_clock::now());
    r.known = outputsKnown_;
    r.error = outputsError_;
    return r;
}

void RenderWorkspace::nameJob(const std::string& job, const std::string& label, const std::string& doing) { started_[job] = {label, doing}; }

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
    if (!due || outputsPending_ || outputsFed_) {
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
    const std::string at = stamp();
    RenderForm sent = inVideosFolder(form, videosFolder(), app::package::shownName(store_->session.project.file), at);
    const char* home = std::getenv("HOME");
    const OutputPlace place = outputPlace(sent, store_->session.project.folder, home != nullptr ? home : "");
    sent.path = place.path;
    const BuiltRequest built = buildStartRequest(sent, facts().songSeconds, at);
    if (!built.args) {
        return built.problem;
    }
    badPlace_ = !place.problem.empty();
    if (badPlace_) {
        return place.problem;
    }
    if (place.folder && host.allowFolder) {
        // Pressing Render on a path the person named is their word for it; a sequence's own folder is made here, so that
        // only it is opened and not the folder around it.
        std::error_code ec;
        std::filesystem::create_directory(*place.folder, ec);
        if (const std::string why = host.allowFolder(*place.folder); !why.empty()) {
            log::warn("render: {}", why);
            badPlace_ = true;
            return cannotSaveTo(place.path);
        }
    }
    callInFlight_ = true;
    callError_.clear();
    callRecovery_.clear();
    const std::uint64_t generation = store_->session.generation;
    session::CallSpec spec;
    spec.onDone = [this, generation, path = built.args->at("path").get<std::string>(),
                   started = Started{label.empty() ? built.label : label, built.doing}](const api::CallResult& r) {
        callInFlight_ = false;
        if (store_->session.generation != generation) {
            return;
        }
        if (r.success) {
            if (r.job) {
                pendingJob_ = *r.job;
                started_[*r.job] = started;
                pendingSince_ = studio::Clock::now();
            }
            outputsDirty_ = true;
        } else if (r.error && r.error->code == ai::ToolErrorCode::PermissionDenied) {
            log::warn("render: {}", r.error->message); // written for a program; the person is told what to do
            callError_ = cannotSaveTo(path);
            badPlace_ = true;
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
    setPath("renders/" + name + ".mp4", false);
    toTop_ = true;
}

std::filesystem::path RenderWorkspace::videosFolder() const { return host.videosFolder ? host.videosFolder() : std::filesystem::path(); }

void RenderWorkspace::renderNow() {
    problem_ = submit(form_, {});
}

void RenderWorkspace::addToQueue() {
    const BuiltRequest built = buildStartRequest(form_, facts().songSeconds, "queued");
    const char* home = std::getenv("HOME");
    const RenderForm placed = inVideosFolder(form_, videosFolder(), app::package::shownName(store_->session.project.file), "queued");
    const std::string place = built.args ? outputPlace(placed, store_->session.project.folder, home != nullptr ? home : "").problem : std::string();
    badPlace_ = !place.empty();
    problem_ = built.args ? place : built.problem;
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

// ---- the page (ADR-3453) -------------------------------------------------------------------------------------------

namespace {

// A list of `choices` (shown by `name`), `current` selected; true and `picked` set when another is chosen.
template <typename Name>
bool choiceCombo(const char* id, const std::vector<std::string>& choices, const std::string& current, Name name,
                 std::string& picked) {
    bool changed = false;
    if (kit::beginCombo(id, name(current))) {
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

float textWidth(std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }

session::Gate off(const char* why) { return {session::GateState::Disabled, why, {}}; }

// Why the control just drawn is off.
bool offTip(const session::Gate& gate) {
    if (gate.enabled() || !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        return false;
    }
    kit::gateTooltip(gate);
    return true;
}

// A number the project has too: it shows the project's until another is typed. `mine` 0: the project's.
bool numberOf(const char* id, int& mine, int project) {
    int shown = mine > 0 ? mine : project;
    const kit::MonoScope mono;
    if (!kit::typed(id, &shown)) {
        return false;
    }
    mine = shown <= 0 || shown == project ? 0 : shown;
    return true;
}

// After numbers of the project: that they are its own, or a mark that takes them back to it. True when it was pressed.
bool projects(const char* id, bool mine) {
    if (!mine) {
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x >= textWidth("Project's")) {
            kit::words("Project's");
        } else {
            ImGui::NewLine();
        }
        return false;
    }
    ImGui::SameLine();
    return kit::iconButton(id, kit::icon::kReset, "Use the project's", session::Gate::ok(), palette().textMuted,
                           ImVec2(kit::metrics().fieldHeight, kit::metrics().fieldHeight));
}

constexpr float kNumberField = 72.0f;

const char* jobIcon(const JobRow& r) {
    switch (r.tone) {
    case JobTone::Running: return kit::icon::kRender;
    case JobTone::Waiting: return kit::icon::kClock;
    case JobTone::Held: return kit::icon::kPause;
    case JobTone::Done: return kit::icon::kCheck;
    case JobTone::Failed: return kit::icon::kError;
    case JobTone::Cancelled: return kit::icon::kClose;
    }
    return kit::icon::kInfo;
}

const char* passName(const std::string& aov) {
    return aov == "normal"     ? "Normal"
           : aov == "emission" ? "Emission"
           : aov == "depth"    ? "Depth"
           : aov == "velocity" ? "Motion"
           : aov == "id"       ? "Object"
           : aov == "shadow"   ? "Shadow"
                               : aov.c_str();
}

} // namespace

void RenderWorkspace::setPath(const std::string& path, bool personal) {
    form_.path = path;
    if (personal) {
        form_.personPath = path;
    }
    std::snprintf(pathBuffer_, sizeof(pathBuffer_), "%s", path.c_str());
    clearProblem();
}

void RenderWorkspace::clearProblem() {
    problem_.clear();
    if (badPlace_) {
        callError_.clear();
        callRecovery_.clear();
    }
    badPlace_ = false;
}

void RenderWorkspace::draw(ImGuiID dockspace) {
    if (const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace); node != nullptr && !node->IsLeafNode()) {
        ImGui::DockBuilderRemoveNodeChildNodes(dockspace); // the three panels this page was until ADR-3453
    }
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoDockingSplit;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const bool open = ImGui::Begin(kBodyWindow, nullptr,
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (open) {
        const ProjectRenderFacts f = facts();
        if (f.songSeconds <= 0.0 && form_.wholeSong) {
            form_.wholeSong = false; // no audio: there is no song to take the length of
        }
        std::map<std::string, std::string> names;
        for (const auto& [job, render] : started_) {
            names[job] = render.label;
        }
        const std::vector<JobRow> jobs = jobRows(store_->jobs.jobs, 40, names);
        drawBar(jobs);
        if (const std::string& say = problem_.empty() ? callError_ : problem_; !say.empty()) {
            const std::string all = problem_.empty() && !callRecovery_.empty() ? say + " " + callRecovery_ : say;
            (void)kit::pageNotice("##problem", kit::Tone::Bad, all);
        }
        kit::beginPageBody("##render.cards");
        if (std::exchange(toTop_, false)) {
            ImGui::SetScrollY(0.0f); // what was chosen is said in the first card
        }
        // The least each part takes: its longest row, as it is drawn.
        constexpr float kSettings = 400.0f;
        constexpr float kJobs = 320.0f;
        constexpr float kFinished = 430.0f; // a date and "older version" on one line
        static constexpr std::array<kit::SizedColumn, 2> kTwo{{{1.0f, kSettings}, {1.0f, kFinished}}};
        static constexpr std::array<kit::SizedColumn, 3> kThree{{{1.0f, kSettings}, {1.0f, kJobs}, {1.0f, kFinished}}};
        static constexpr std::array<kit::SizedColumn, 4> kFour{{{1.0f, kSettings}, {1.0f, kSettings}, {1.0f, kJobs}, {1.0f, kFinished}}};
        static constexpr std::array<kit::SizedColumn, 1> kOne{};
        const int columns = kit::columnsFor(ImGui::GetContentRegionAvail().x + 2.0f * kit::metrics().pageMargin);
        if (kit::beginSizedColumns("##render.cards", columns == 4   ? std::span<const kit::SizedColumn>(kFour)
                                                     : columns == 3 ? std::span<const kit::SizedColumn>(kThree)
                                                     : columns == 2 ? std::span<const kit::SizedColumn>(kTwo)
                                                                    : std::span<const kit::SizedColumn>(kOne))) {
            const bool four = columns == 4;
            const auto setup = [&] {
                drawProject(f, four);
                drawWhile(four);
            };
            drawWhat(f);
            drawWhere();
            if (four) {
                kit::nextColumn();
            }
            drawLook(f);
            if (columns != 3) {
                setup();
            }
            if (columns > 1) {
                kit::nextColumn();
            }
            drawQueue(jobs);
            drawEnded(jobs);
            if (columns > 2) {
                kit::nextColumn();
            }
            drawFiles();
            if (columns == 3) {
                setup();
            }
            kit::endSizedColumns();
        }
        kit::endPageBody();
    }
    ImGui::End();
}

// Render, and what runs now, stay put while the sections scroll.
void RenderWorkspace::drawBar(const std::vector<JobRow>& jobs) {
    const session::Gate gate = store_->availability.gate(session::tool::render_start);
    const std::array<kit::PageAction, 2> actions{{
        {.label = "Add to queue", .icon = kit::icon::kQueueAdd, .gate = gate, .wordless = true},
        {.label = "Render", .kind = kit::ButtonKind::Primary, .icon = kit::icon::kRender, .gate = gate},
    }};
    const auto live = std::find_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return !r.ended && r.showProgress; });
    const std::size_t unfinished = static_cast<std::size_t>(std::count_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return !r.ended; }));
    const std::size_t waiting = unfinished - (live != jobs.end() ? 1 : 0) + queue_.entries().size();
    int pressed = -1;
    if (live == jobs.end()) {
        // What holds it up, when something does.
        const auto held = std::find_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return !r.ended && r.status != "Waiting"; });
        const std::string summary = waiting == 0          ? std::string("Nothing is rendering")
                                    : held != jobs.end() ? held->status + ", " + queueLabel(0, waiting)
                                                         : queueLabel(0, waiting);
        pressed = kit::pageBar("##bar", "Render", summary, actions);
    } else {
        const auto known = started_.find(live->id);
        const std::string text = known != started_.end() ? known->second.doing
                                 : live->canCancel || live->cancelHint.empty() ? std::string("Rendering")
                                                                               : live->title;
        const std::string rest = waiting == 0 ? std::string() : queueLabel(0, waiting);
        const session::Gate can = live->canCancel ? store_->availability.gate(session::tool::job_cancel)
                                                  : off(live->cancelHint.empty() ? "It is stopping" : live->cancelHint.c_str());
        const kit::RowMark stop{.id = "##stop", .glyph = kit::icon::kClose, .tooltip = "Stop this render", .gate = can};
        pressed = kit::pageBar("##bar", "Render",
                               {.icon = kit::icon::kRender, .text = text, .fraction = static_cast<float>(live->progress), .rest = rest, .stop = &stop},
                               actions);
        if (pressed == kit::kRunStopped) {
            cancel(live->id);
        }
    }
    if (pressed == 0) {
        addToQueue();
    } else if (pressed == 1) {
        renderNow();
    }
}

void RenderWorkspace::drawWhat(const ProjectRenderFacts& f) {
    const bool take = !form_.take.empty();
    const TakesView takes = host.takes ? host.takes() : TakesView{};
    const auto row = std::find_if(takes.rows.begin(), takes.rows.end(), [&](const TakeRow& r) { return r.name == form_.take; });
    const std::string length = take ? (row != takes.rows.end() ? row->length : std::string())
                                    : clockLabel(form_.wholeSong ? f.songSeconds : std::max(0.0, form_.end - form_.start));
    if (kit::beginCard({.id = "What to render", .title = "What to render", .state = {.text = length}})) {
        kit::fieldRow("Render");
        if (kit::beginCombo("##what", take ? form_.take : std::string("The project"))) {
            if (ImGui::Selectable("The project", !take) && take) {
                form_.take.clear();
                form_.takeOffsetMs = 0.0;
                setPath({}, false);
            }
            for (const TakeRow& t : takes.rows) {
                const bool can = t.canPlay && !t.busy;
                ImGui::BeginDisabled(!can);
                if (ImGui::Selectable((t.name + "##take." + t.name).c_str(), t.name == form_.take)) {
                    useTake(t.name);
                }
                ImGui::EndDisabled();
                if (!can) {
                    (void)offTip(off(t.busy ? "It is being recorded" : "It can't be played"));
                }
            }
            ImGui::EndCombo();
        }
        if (take) {
            kit::fieldRow("Sound offset", 90.0f);
            {
                const kit::MonoScope mono;
                kit::typed("##takeoffset", &form_.takeOffsetMs, "%.0f ms");
            }
            kit::rowTip("Moves the take's sound earlier");
        } else {
            const bool hasSong = f.songSeconds > 0.0;
            kit::fieldRow("Range");
            const kit::Segment seg[] = {{"Whole song", hasSong, true, "The project has no song", nullptr}, {"Part"}};
            if (const int c = kit::segmented("range", seg, 2, form_.wholeSong ? 0 : 1); c >= 0) {
                form_.wholeSong = c == 0;
                clearProblem();
            }
            if (form_.wholeSong) {
                const std::string len = "0:00 to " + clockLabel(f.songSeconds);
                kit::flow(textWidth(len));
                kit::words(len);
            } else {
                kit::formNext(-1.0f);
                const float fieldW = 84.0f;
                ImGui::BeginGroup();
                {
                    const kit::MonoScope mono;
                    ImGui::SetNextItemWidth(fieldW);
                    kit::typed("##start", &form_.start, "%.2f s");
                }
                if (ImGui::IsItemHovered()) {
                    ui::tooltip("From, in seconds");
                }
                ImGui::SameLine();
                kit::words("to");
                ImGui::SameLine();
                {
                    const kit::MonoScope mono;
                    ImGui::SetNextItemWidth(fieldW);
                    kit::typed("##end", &form_.end, "%.2f s");
                }
                if (ImGui::IsItemHovered()) {
                    ui::tooltip("To, in seconds. That moment itself is not in it.");
                }
                ImGui::EndGroup();
            }
        }

        kit::fieldRow("Size", kNumberField);
        bool sized = numberOf("##width", form_.width, f.width);
        if (ImGui::IsItemHovered()) {
            ui::tooltip("Width in pixels. The project's is %d.", f.width);
        }
        ImGui::SameLine();
        kit::words("x");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(kNumberField);
        sized = numberOf("##height", form_.height, f.height) || sized;
        if (ImGui::IsItemHovered()) {
            ui::tooltip("Height in pixels. The project's is %d.", f.height);
        }
        if (projects("##size.project", form_.width > 0 || form_.height > 0)) {
            form_.width = form_.height = 0;
        }

        double fps = form_.fps > 0.0 ? form_.fps : f.fps;
        float fpsW = kNumberField; // wider for one like 23.976
        {
            const kit::MonoScope mono;
            fpsW = std::max(fpsW, textWidth(fmt::format("{:g} fps", fps)) + 2.0f * ImGui::GetStyle().FramePadding.x + 2.0f);
        }
        kit::fieldRow("Frame rate", fpsW);
        {
            const kit::MonoScope mono;
            if (kit::typed("##fps", &fps, "%g fps")) {
                form_.fps = fps <= 0.0 || std::abs(fps - f.fps) < 1e-6 ? 0.0 : fps;
            }
        }
        if (ImGui::IsItemHovered()) {
            ui::tooltip("Frames per second. The project's is %g.", f.fps);
        }
        if (projects("##fps.project", form_.fps > 0.0)) {
            form_.fps = 0.0;
        }

        kit::fieldRow("Camera");
        {
            static constexpr const char* kFilm = "The film's own camera";
            static constexpr const char* kView = "As the view is now";
            const std::string current = take || form_.camera == RenderCameraChoice::Shot ? kFilm
                                        : form_.camera == RenderCameraChoice::Viewport   ? kView
                                                                                         : form_.cameraName;
            ImGui::BeginDisabled(take);
            if (kit::beginCombo("##camera", current)) {
                if (ImGui::Selectable(kFilm, form_.camera == RenderCameraChoice::Shot)) {
                    form_.camera = RenderCameraChoice::Shot;
                }
                if (ImGui::Selectable(kView, form_.camera == RenderCameraChoice::Viewport)) {
                    form_.camera = RenderCameraChoice::Viewport;
                }
                for (const std::string& name : host.cameraNames ? host.cameraNames() : std::vector<std::string>{}) {
                    if (ImGui::Selectable((name + "##camera." + name).c_str(), form_.camera == RenderCameraChoice::Named && form_.cameraName == name)) {
                        form_.camera = RenderCameraChoice::Named;
                        form_.cameraName = name;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (take) {
                (void)offTip(off("A take is seen through the film's own camera"));
            }
        }
    }
    kit::endCard();
}

void RenderWorkspace::drawWhere() {
    kit::Heading state{.text = outputKindLabel(form_.output)};
    if (badPlace_) {
        state = {.text = "Cannot save here", .tone = kit::Tone::Bad};
    }
    if (kit::beginCard({.id = "Where it goes", .title = "Where it goes", .state = state})) {
        kit::fieldRow("Format");
        const kit::Segment seg[] = {{"Video", true, true, nullptr, "One video file, with the song"},
                                    {"PNG frames", true, true, nullptr, "A folder with a PNG picture of each frame"},
                                    {"EXR frames", true, true, nullptr, "A folder with an EXR picture of each frame, with the extra passes"}};
        static constexpr std::array<RenderOutputKind, 3> kKinds{RenderOutputKind::Video, RenderOutputKind::Png, RenderOutputKind::Exr};
        const int now = static_cast<int>(std::find(kKinds.begin(), kKinds.end(), form_.output) - kKinds.begin());
        if (const int c = kit::segmented("output", seg, 3, now); c >= 0) {
            form_.output = kKinds[static_cast<std::size_t>(c)];
            clearProblem();
        }

        const char* choose = "Choose...";
        const float chooseW = kit::buttonSize(choose).x;
        kit::fieldRow("Save to", -(chooseW + ImGui::GetStyle().ItemSpacing.x));
        const std::string inVideos = inVideosFolder(form_, videosFolder(), app::package::shownName(store_->session.project.file), "<time>").path;
        const char* hint = !inVideos.empty() && form_.path.empty()       ? inVideos.c_str()
                           : form_.output == RenderOutputKind::Video ? "renders/render-<time>.mp4"
                                                                     : "renders/render-<time>/";
        if (badPlace_) {
            ImGui::PushStyleColor(ImGuiCol_Border, palette().error);
        }
        const bool typed = ImGui::InputTextWithHint("##path", hint, pathBuffer_, sizeof(pathBuffer_));
        if (badPlace_) {
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemHovered() && pathBuffer_[0] != 0) {
            ui::tooltip("%s", pathBuffer_);
        }
        if (typed) {
            form_.path = form_.personPath = pathBuffer_;
            clearProblem();
        }
        ImGui::SameLine();
        if (kit::button(choose, {.tooltip = "Choose where the render goes. In the project's folder it goes with the project."},
                        host.chooseOutput ? session::Gate::ok() : off("Not available here"))) {
            // A video is a file and a sequence is a folder full of them: two different questions.
            host.chooseOutput(form_.output == RenderOutputKind::Video, [this](std::string chosen) {
                if (!chosen.empty()) {
                    setPath(pathForForm(chosen, store_->session.project.folder), true);
                }
            });
        }
    }
    kit::endCard();
}

void RenderWorkspace::drawLook(const ProjectRenderFacts& f) {
    const bool hybrid = form_.renderer == RendererChoice::Hybrid;
    if (kit::beginCard({.id = "Look", .title = "Look", .state = {.text = hybrid ? "Hybrid" : "Raster"}})) {
        kit::fieldRow("Renderer");
        const kit::Segment seg[] = {
            {"Raster", true, true, nullptr, "As in the viewport, with every effect the scene has"},
            {"Hybrid", true, true, nullptr, "Solid things are drawn by following light, everything else as in Raster. Slower."}};
        if (const int c = kit::segmented("renderer", seg, 2, static_cast<int>(form_.renderer)); c >= 0) {
            form_.renderer = static_cast<RendererChoice>(c);
        }
        if (hybrid) {
            kit::fieldRow("Samples", kNumberField);
            numberOf("##samples", form_.samples, hybrid_.samples);
            kit::rowTip("How many rays each pixel gets. More is cleaner and slower.");
            if (projects("##samples.project", form_.samples > 0)) {
                form_.samples = 0;
            }
            kit::fieldRow("Bounces", kNumberField);
            numberOf("##bounces", form_.bounces, hybrid_.bounces);
            kit::rowTip("How often light goes on from one thing to the next");
            if (projects("##bounces.project", form_.bounces > 0)) {
                form_.bounces = 0;
            }
            form_.samples = form_.samples <= 0 ? 0 : std::clamp(form_.samples, hybrid_.samplesMin, hybrid_.samplesMax);
            form_.bounces = form_.bounces <= 0 ? 0 : std::clamp(form_.bounces, hybrid_.bouncesMin, hybrid_.bouncesMax);
            kit::fieldRow("Denoise");
            bool denoise = hybrid_.denoiseAvailable && (form_.denoiseOverride ? form_.denoise : hybrid_.denoise);
            ImGui::BeginDisabled(!hybrid_.denoiseAvailable);
            if (kit::check("##denoise", &denoise)) {
                form_.denoiseOverride = true;
                form_.denoise = denoise;
            }
            ImGui::EndDisabled();
            if (!hybrid_.denoiseAvailable) {
                (void)offTip(off("This AV Gen can't remove noise"));
            }
        }
        kit::fieldRow("Detail");
        {
            static const char* const names[] = {"Project's", "Preview", "Realtime", "High", "Offline"};
            const std::string shown = form_.tier == RenderTierChoice::Project
                                          ? fmt::format("Project's ({})", f.tier.empty() ? std::string("offline") : f.tier)
                                          : names[static_cast<int>(form_.tier)];
            if (kit::beginCombo("##tier", shown)) {
                for (int i = 0; i < 5; ++i) {
                    if (ImGui::Selectable(names[i], static_cast<int>(form_.tier) == i)) {
                        form_.tier = static_cast<RenderTierChoice>(i);
                    }
                }
                ImGui::EndCombo();
            }
        }
        kit::fieldRow("Lead-in");
        {
            const bool can = form_.take.empty() && !form_.wholeSong && form_.start > 0.0;
            ImGui::BeginDisabled(!can);
            kit::check("Play the frames before the range first##preroll", &form_.preRoll);
            ImGui::EndDisabled();
            if (can) {
                kit::rowTip("Particles, clouds and motion blur are then as they would be in the whole film. Without it a part is ready sooner.");
            } else {
                (void)offTip(off("The render starts at the beginning"));
            }
        }
    }
    kit::endCard();
}

// The values the project holds under `render`, which every render of it uses: each edit is one entry in the history.
void RenderWorkspace::drawProject(const ProjectRenderFacts& f, bool open) {
    const studio::Clock::time_point now = studio::Clock::now();
    const session::Gate gate = fields_.gate();
    const std::string codec = f.codec.empty() ? std::string("h264") : f.codec;
    const std::vector<std::string> codecs = host.codecs ? host.codecs() : std::vector<std::string>{};
    const bool missing = std::find(codecs.begin(), codecs.end(), codec) == codecs.end();
    kit::Heading state{.text = fmt::format("{}, quality {}", codecLabel(codec), f.quality)};
    if (missing) {
        state = {.text = codecs.empty() ? "No video encoder here" : codecLabel(codec) + " can't be made here", .tone = kit::Tone::Warning};
    }
    if (kit::beginCard({.id = "Saved with the project", .title = "Saved with the project", .state = state, .startsOpen = open})) {
        const auto choice = [&](const char* id, const std::vector<std::string>& choices, const std::string& current, auto name, std::string& picked) {
            ImGui::BeginDisabled(!gate.enabled());
            const bool changed = choiceCombo(id, choices, current, name, picked);
            ImGui::EndDisabled();
            return changed;
        };
        std::string picked;
        double due = 0.0;

        kit::fieldRow("Codec");
        if (choice("##codec", codecs, codec, codecLabel, picked)) {
            fields_.patch(edit::renderCodecLabel(picked), edit::renderFieldPatch("codec", codec, picked), now);
        }
        (void)offTip(gate);
        if (missing) {
            kit::cardNote(kit::Tone::Warning, codecs.empty() ? "This machine has no video encoder." : "Choose another codec: this machine can't make this one.");
        }

        kit::fieldRow("Quality");
        if (fields_.slider("render.quality", "%.0f", f.quality, edit::kMinQuality, edit::kMaxQuality, gate, now, due)) {
            const int quality = edit::clampQuality(due);
            fields_.patch(edit::renderQualityLabel(quality), edit::renderFieldPatch("quality", f.quality, quality), now);
        }
        kit::rowTip("How much room the video gets in its file. It does not change how the picture is drawn.");

        // The pair the engine refuses (supersampling and the extra passes): the control that would make it is off, with why.
        const bool passes = !edit::aovSupersampleConflict(f.aovs, 2.0).empty();
        const bool supersampled = !edit::aovSupersampleConflict("normal", f.supersample).empty();
        kit::fieldRow("Supersample");
        const session::Gate superGate = gate.enabled() && passes ? off("Untick the extra passes first") : gate;
        if (fields_.slider("render.supersample", "%.2fx", f.supersample, edit::kMinSupersample, edit::kMaxSupersample, superGate, now, due)) {
            const double supersample = edit::clampSupersample(due);
            fields_.patch(edit::renderSupersampleLabel(supersample), edit::renderFieldPatch("supersample", f.supersample, supersample), now);
        }
        kit::rowTip("Draws the picture this much larger and makes it smaller again, for cleaner edges. 1.00x is off. Twice the size takes four times as long.");

        kit::fieldRow("Extra passes");
        {
            const float left = ImGui::GetCursorPosX();
            const float room = ImGui::GetContentRegionAvail().x;
            const float cell = std::max(86.0f, std::floor(room / 3.0f));
            const int across = std::max(1, static_cast<int>(room / cell));
            const std::vector<std::string> on = edit::aovsSelected(f.aovs);
            int i = 0;
            for (const std::string& name : edit::aovChoices()) {
                if (i % across != 0) {
                    ImGui::SameLine(0.0f, 0.0f);
                }
                ImGui::SetCursorPosX(left + cell * static_cast<float>(i % across));
                ++i;
                bool value = std::find(on.begin(), on.end(), name) != on.end();
                // Switching one on is refused while supersampling is above 1 (switching one off never is).
                const session::Gate passGate = gate.enabled() && !value && supersampled ? off("Set Supersample to 1.00x first") : gate;
                if (fields_.checkbox("aov." + name, passName(name), value, passGate)) {
                    fields_.patch(edit::renderAovLabel(passName(name), value), edit::renderFieldPatch("aovs", f.aovs, edit::aovsWith(f.aovs, name, value)), now);
                }
            }
        }

        kit::fieldRow("Draw distance");
        {
            const std::string current = f.limits.empty() ? std::string("tier") : f.limits;
            if (choice("##limits", edit::drawDistanceChoices(), current, edit::drawDistanceName, picked)) {
                fields_.patch(edit::renderDrawDistanceLabel(picked), edit::renderFieldPatch("limits", current, picked), now);
            }
            if (!offTip(gate)) {
                kit::rowTip("How much of what is far away is drawn in full.\n\n"
                            "As the detail level: everything at Offline, less at the others.\n"
                            "As in the viewport: simpler far away, and quicker.\n"
                            "No limit: everything in full at any detail. It can be much slower.");
            }
        }

        // The rest are a video's.
        const session::Gate video = gate.enabled() && form_.output != RenderOutputKind::Video ? off("Only for a video") : gate;
        kit::fieldRow("Encoder");
        {
            const std::string current = f.backend.empty() ? std::string("auto") : f.backend;
            ImGui::BeginDisabled(!video.enabled());
            const bool changed = choiceCombo("##backend", edit::videoBackendChoices(), current, edit::videoBackendName, picked);
            ImGui::EndDisabled();
            if (changed) {
                fields_.patch(edit::renderBackendLabel(picked), edit::renderFieldPatch("backend", current, picked), now);
            }
            if (!offTip(video)) {
                const std::string have = host.videoBackends ? host.videoBackends() : std::string{};
                kit::rowTip(("What writes the video. Automatic takes the one that can make the codec." + (have.empty() ? std::string() : "\n\nHere: " + have)).c_str());
            }
        }
        kit::fieldRow("Sound");
        {
            bool mux = f.muxAudio;
            if (fields_.checkbox("render.muxAudio", "Put the song in the video", mux, video)) {
                fields_.patch(edit::renderMuxAudioLabel(mux), edit::renderFieldPatch("muxAudio", f.muxAudio, mux), now);
            }
        }
        kit::fieldRow("Threads");
        if (fields_.number("render.encoderThreads", f.encoderThreads == 0 ? "Automatic" : "%.0f", f.encoderThreads, 0.1, 0.0, edit::kMaxEncoderThreads,
                           std::min(96.0f, ImGui::GetContentRegionAvail().x), video, now, due)) {
            const int threads = edit::clampEncoderThreads(due);
            fields_.patch(edit::renderEncoderThreadsLabel(threads), edit::renderFieldPatch("encoderThreads", f.encoderThreads, threads), now);
        }
        kit::rowTip("How much of the machine writes the video. A low number leaves more for other work. 0 is automatic.");
        fields_.drawNote(now, 0.0f);
    }
    kit::endCard();
}

// What the editor does while a render runs: not the project's, and not in its history.
void RenderWorkspace::drawWhile(bool open) {
    const ViewportSuspension susp = host.viewportSuspension ? host.viewportSuspension() : ViewportSuspension{};
    if (kit::beginCard({.id = "While it renders", .title = "While it renders",
                        .state = {.text = susp.suspended ? "The view is paused" : "Editor only"}, .startsOpen = open})) {
        if (host.viewportMatchesRender && host.setViewportMatchesRender) {
            bool match = host.viewportMatchesRender();
            kit::fieldRow("Viewport");
            if (kit::check("Same as the render##viewport", &match)) {
                host.setViewportMatchesRender(match);
            }
            kit::rowTip("The view shows what is far away as the render does. It can be much slower, so a wide shot may not play smoothly.");
        }
        if (RenderFramePreview* view = host.framePreview ? host.framePreview() : nullptr) {
            kit::fieldRow("Frames");
            kit::check("Show each finished frame##frames", &view->enabled);
            kit::rowTip("The frames as they go into the file, over the queue");
        }
        if (susp.suspended) {
            kit::cardNote(kit::Tone::Muted, fmt::format("The view is paused while the render runs: {} frames not drawn.", countLabel(susp.framesNotDrawn)));
            if (ImGui::IsItemHovered()) {
                ui::tooltip("The render gets the whole machine, and the view keeps its last picture. Settings can turn this off.");
            }
        }
    }
    kit::endCard();
}

void RenderWorkspace::drawQueue(const std::vector<JobRow>& jobs) {
    const auto rendering = static_cast<std::size_t>(std::count_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return !r.ended && r.showProgress; }));
    const auto unfinished = static_cast<std::size_t>(std::count_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return !r.ended; }));
    const std::size_t waiting = unfinished - rendering + queue_.entries().size();
    if (kit::beginCard({.id = "Queue", .title = "Queue", .state = {.text = queueLabel(rendering, waiting), .dot = rendering > 0 ? 1 : -1}})) {
        bool first = true;
        if (RenderFramePreview* view = host.framePreview ? host.framePreview() : nullptr; view != nullptr && view->enabled) {
            drawRenderFramePreview(*view);
            first = !view->live; // a line under what it says of the frame
        }
        for (const JobRow& r : jobs) {
            if (r.ended) {
                continue;
            }
            // Another's render is stopped where it was started; this one may be stopping already.
            const session::Gate can = r.canCancel ? store_->availability.gate(session::tool::job_cancel)
                                                  : off(r.cancelHint.empty() ? "It is stopping" : r.cancelHint.c_str());
            const kit::RowMark stop{.id = "##stop", .glyph = kit::icon::kClose, .tooltip = "Stop this render", .gate = can};
            const std::string under = r.status.empty() ? r.detail : r.detail.empty() ? r.status : r.status + ", " + r.detail;
            if (kit::tallRow(("job." + r.id).c_str(),
                             {.name = r.title, .under = under, .icon = r.cancelHint.empty() ? jobIcon(r) : kit::icon::kCreate,
                              .progress = r.showProgress ? static_cast<float>(r.progress) : -1.0f, .first = first},
                             std::span(&stop, 1)) == 0) {
                cancel(r.id);
            }
            first = false;
        }
        std::uint64_t removed = 0;
        for (const QueuedRender& q : queue_.entries()) {
            const kit::RowMark remove{.id = "##remove", .glyph = kit::icon::kClose, .tooltip = "Take it out of the queue"};
            if (kit::tallRow(("queued." + std::to_string(q.id)).c_str(),
                             {.name = q.label, .under = queue_.running() ? "Waiting" : "Waiting for Run queue", .icon = kit::icon::kClock, .first = first},
                             std::span(&remove, 1)) == 0) {
                removed = q.id;
            }
            first = false;
        }
        if (removed != 0) {
            queue_.remove(removed);
        }
        const bool running = queue_.running();
        const session::Gate can = queue_.empty() ? off("No render waits for its turn") : session::Gate::ok();
        if (kit::button(running ? "Pause queue###run-queue" : "Run queue###run-queue",
                        {.icon = running ? kit::icon::kPause : kit::icon::kPlay}, can)) {
            if (running) {
                queue_.pause();
            } else {
                runQueue();
            }
        }
    }
    kit::endCard();
}

void RenderWorkspace::drawEnded(const std::vector<JobRow>& jobs) {
    const auto ended = std::count_if(jobs.begin(), jobs.end(), [](const JobRow& r) { return r.ended; });
    if (kit::beginCard({.id = "Ended", .title = "Ended", .state = {.text = ended == 0 ? std::string("None") : std::to_string(ended)}})) {
        bool first = true;
        for (const JobRow& r : jobs) {
            if (!r.ended) {
                continue;
            }
            const bool failed = r.tone == JobTone::Failed;
            (void)kit::tallRow(("job." + r.id).c_str(),
                               {.name = r.title, .under = r.status, .underTone = failed ? kit::Tone::Bad : kit::Tone::Muted,
                                .icon = jobIcon(r), .iconTone = failed ? kit::Tone::Bad : kit::Tone::Muted, .first = first});
            first = false;
        }
    }
    kit::endCard();
}

// ---- Finished files ------------------------------------------------------------------------------------------------

void RenderWorkspace::drawFiles() {
    kit::Heading state{.text = !outputsError_.empty() ? std::string("Not available")
                               : !cards_.empty()      ? std::to_string(cards_.size())
                               : outputsKnown_        ? std::string("None yet")
                                                      : std::string("Looking...")};
    if (kit::beginCard({.id = "Finished files", .title = "Finished files", .state = state})) {
        if (!outputsError_.empty()) {
            kit::cardNote(kit::Tone::Bad, outputsError_);
        } else {
            bool first = true;
            for (const ResultCard& card : cards_) {
                drawFile(card, first);
                first = false;
            }
        }
    }
    kit::endCard();
}

void RenderWorkspace::drawFile(const ResultCard& card, bool first) {
    const std::string file = revealFile(card);
    // Only what is in sight asks for its picture: a long list would push out its own.
    kit::Picture shown{.mark = kit::icon::kNoPicture};
    if (card.present && ImGui::IsRectVisible(ImVec2(ImGui::GetContentRegionAvail().x, 80.0f))) {
        if (const std::string& source = card.image.empty() ? card.video : card.image; host.images != nullptr && !source.empty()) {
            shown = kit::pictureOf(host.images->get(source, card.imageHash.empty() ? card.at : card.imageHash), kit::icon::kImage);
        } else {
            shown.mark = kit::icon::kImage;
        }
    }
    std::string kind = fileKindLabel(card);
    if (kind == "Video") { // its record does not say how long it is; the job that wrote it does, while it is listed
        const auto job = std::find_if(store_->jobs.jobs.begin(), store_->jobs.jobs.end(), [&](const session::JobEntry& e) { return e.job.id == card.job; });
        if (job != store_->jobs.jobs.end() && job->job.framesTotal > 1) {
            kind += fmt::format(", {} frames", countLabel(job->job.framesTotal));
        }
    }
    const std::string made = madeLabel(card);
    const std::string final = finalLabel(card); // ADR-3448
    const bool preview = card.isFinal && !*card.isFinal;
    std::string flag = !card.present ? "File missing" : standingOf(card) == OutputStanding::Older ? "older version" : "";
    if (preview) {
        flag += flag.empty() ? final : ", " + final;
    }
    std::string tip = file.empty() ? card.title : file;
    for (const std::string& more : {made, standingOf(card) == OutputStanding::Older ? std::string("Older version") : std::string(),
                                    standingOf(card) == OutputStanding::Current ? std::string("Shows the scene as it is now") : std::string(),
                                    final, card.tier.empty() ? std::string() : "Detail: " + card.tier,
                                    card.author.empty() ? std::string() : "Made by " + card.author}) {
        tip += more.empty() ? "" : "\n" + more;
    }
    const session::Gate here = file.empty() || !card.present ? off("The file is missing") : session::Gate::ok();
    const session::Gate review = canReview(card) ? session::Gate::ok()
                                 : !card.present ? here
                                                 : off("Review compares pictures, not videos");
    const std::array<kit::RowMark, 3> marks{{
        {.id = "Show in Finder", .glyph = kit::icon::kFolderOpen, .tooltip = "Show in Finder", .gate = here},
        {.id = "Review in Create", .glyph = kit::icon::kImage, .tooltip = "Review in Create", .gate = review},
        {.id = "Copy path", .glyph = kit::icon::kCopy, .tooltip = "Copy path"},
    }};
    const std::string name = fileName(card);
    const int pressed = kit::tallRow(card.job.c_str(),
                                     {.name = name, .under = kind, .third = card.present ? std::string_view(made) : std::string_view(), .thirdEnd = flag,
                                      .thirdEndTone = card.present ? kit::Tone::Warning : kit::Tone::Bad, .picture = &shown, .first = first,
                                      .tooltip = tip.c_str()},
                                     marks);
    if (pressed == 0 && host.reveal) {
        host.reveal(file);
    } else if (pressed == 1 && host.review) {
        host.review(reviewPairFor(cards_, card));
    } else if (pressed == 2 && host.copy) {
        host.copy(file);
    }
}

} // namespace avgen::ui::workspace
