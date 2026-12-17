// The acceptance demos (ADR-2520): `--ui-script c2demo` (the C2 plan, section 8) and `--ui-script journey` (J1, Phase G's
// G-8), driven through Studio. See app/demo_driver.hpp for what the driver does and app/demo_run.hpp for the bookkeeping.
//
// The phases read the same facts the workspaces draw from -- the control plane's task, its hold and activities, the
// store's agent lines, the Create log and its journal, `output.list`'s results, the edit history -- and act through
// the workspaces' own actions and the command registry, which is what their buttons call. Nothing is faked past the
// request text: the model is Claude (or the fake `claude` playing a script), the tools are the engine's.

#include "app/application.hpp"
#include "app/demo_driver.hpp"
#include "app/e2e/studio_e2e.hpp"

#include "ai/control_plane.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/status_logic.hpp"
#include "platform/window.hpp"
#include <fmt/chrono.h>
#include "ui/workspace/change_set_logic.hpp"
#include "ui/workspace/create_decision_logic.hpp"
#include "ui/workspace/create_usage_logic.hpp"
#include "ui/workspace/create_workspace.hpp"
#include "ui/workspace/inspect_editor.hpp"
#include "ui/workspace/render_workspace.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/studio/project_controller.hpp"
#include "ui/studio/home_model.hpp"
#include "app/live_mode.hpp"
#include "core/log.hpp"

#include <SDL3/SDL.h>
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>

namespace avgen::app {

namespace ws = ui::workspace;

namespace {

constexpr const char* kOutputName = "demo-output";
constexpr const char* kC2Prompt = "An obelisk whose cyan seams flare on the beat: dark stone, cyan seams.";
constexpr const char* kJourneyPrompt =
    "A tide garden: a ring of standing hoops at the origin that swell with the bass, under a cold dusk sky.";

std::string envOr(const char* name, std::string fallback = {}) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::string(v) : std::move(fallback);
}

// A 24-second, 120 BPM mono click track: a decaying 55 Hz thump on every beat. Enough for the beat clock and a bass band.
bool writeClickTrack(const std::filesystem::path& file) {
    constexpr int rate = 44100;
    constexpr int seconds = 24;
    constexpr int frames = rate * seconds;
    std::ofstream out(file, std::ios::binary);
    if (!out) {
        return false;
    }
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
    out.write("RIFF", 4);
    u32(36 + frames * 2);
    out.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(1);
    u32(rate);
    u32(rate * 2);
    u16(2);
    u16(16);
    out.write("data", 4);
    u32(frames * 2);
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / rate;
        const double inBeat = std::fmod(t, 0.5);
        const double thump = std::sin(2.0 * 3.14159265 * 55.0 * inBeat) * std::exp(-inBeat * 14.0);
        const double pad = 0.12 * std::sin(2.0 * 3.14159265 * 220.0 * t) * (0.5 + 0.5 * std::sin(t * 0.8));
        const auto s = static_cast<std::int16_t>(std::clamp(0.7 * thump + pad, -1.0, 1.0) * 30000.0);
        out.write(reinterpret_cast<const char*>(&s), 2);
    }
    return static_cast<bool>(out);
}

std::string chipsText(const std::vector<ws::AgentChip>& chips) {
    std::string out;
    for (const ws::AgentChip& c : chips) {
        if (c.role.empty()) {
            continue;
        }
        out += fmt::format("{}{} {}", out.empty() ? "" : " / ", c.label, c.count);
    }
    return out.empty() ? std::string("no agent chips") : out;
}

std::size_t chipCount(const std::vector<ws::AgentChip>& chips, std::string_view role) {
    for (const ws::AgentChip& c : chips) {
        if (c.role == role) {
            return c.count;
        }
    }
    return 0;
}

bool rowsBy(const std::vector<ws::ChangeGroup>& groups, std::string_view group, std::string_view role) {
    for (const ws::ChangeGroup& g : groups) {
        if (g.name != group) {
            continue;
        }
        for (const ws::ChangeRow& r : g.rows) {
            if (std::find(r.actors.begin(), r.actors.end(), role) != r.actors.end()) {
                return true;
            }
        }
    }
    return false;
}

std::size_t filesIn(const std::filesystem::path& folder, std::string_view extension) {
    std::error_code ec;
    std::size_t n = 0;
    if (!std::filesystem::is_directory(folder, ec)) {
        return 0;
    }
    for (const auto& e : std::filesystem::directory_iterator(folder, ec)) {
        n += e.is_regular_file(ec) && e.path().extension() == extension ? 1 : 0;
    }
    return n;
}

} // namespace

// What the phases share across frames.
struct DemoDriver::State {
    // the iteration under way
    std::shared_ptr<ai::AgentTask> task;
    std::size_t tasksBefore = 0;
    std::string iteration1; // Create's iteration ids
    std::string iteration2;
    // C2, iteration 1's watchers
    bool sawArt = false;
    bool sawEngine = false;
    int tipFrame = -1;      // frames left before the status tooltip's capture is taken and it is let go
    bool showOpened = false;
    bool parkedSeen = false; // the turn ended while the show held it
    bool showClosed = false;
    double showAt = -1.0;
    std::uint64_t showRevision = 0;
    bool showHeldSeen = false;
    bool cutOffSeen = false;
    bool resumed = false;
    double blenderSince = -1.0; // when the art agent's current blender.run was first seen
    std::string otherDecision;  // a decision raised by someone other than the art agent
    std::set<std::string> answered; // decisions already answered (the hold clears a frame or two later)
    // undo / redo
    int undoStage = 0;
    double undoAt = 0.0;
    std::size_t undoBefore = 0;
    bool undoByKey = true;
    // notes and revision
    std::size_t notesBefore = 0;
    bool notePinned = false;
    std::string noteJob;
    // journey
    std::filesystem::path projectFile;
    std::string projectName;
    std::string renderJob;
    std::set<std::string> jobsBefore;
    int stage = 0;
    double stageAt = 0.0;
    std::size_t historyBefore = 0;
};

DemoDriver::DemoDriver(Application& app, Kind kind, std::filesystem::path outDir)
    : app_(app), kind_(kind), run_(kind == Kind::C2 ? "c2demo" : "journey", std::move(outDir)), s_(std::make_shared<State>()) {
    reopen_ = envOr("AVGEN_DEMO_REOPEN") == "1";
    const bool scripted = app_.options_.aiScript.has_value();
    scale_ = scripted ? 0.25 : 1.0;
    if (const std::string v = envOr("AVGEN_DEMO_TIMEOUT_SCALE"); !v.empty()) {
        scale_ = std::max(0.05, std::atof(v.c_str()));
    }
    if (const std::string v = envOr("AVGEN_DEMO_TIMELAPSE"); !v.empty()) {
        timelapse_ = std::max(0.5, std::atof(v.c_str()));
    }
    run_.sink = [](bool ok, const std::string& line) {
        if (ok) {
            log::info("{}", line);
        } else {
            log::error("{}", line);
        }
    };
    std::error_code ec;
    std::filesystem::create_directories(run_.outDir(), ec);
    if (kind_ == Kind::C2) {
        reopen_ ? buildC2Reopen() : buildC2();
    } else {
        reopen_ ? buildJourneyReopen() : buildJourney();
    }
    log::info("ui-script {}: {} against {}; captures into {}; timeouts x{:.2f}", run_.arm(),
              reopen_ ? "the reopen launch" : "the demo", scripted ? "the fake claude (--ai-script)" : "the signed-in Claude account",
              run_.outDir().string(), scale_);
}

std::uint64_t DemoDriver::frame() const { return app_.shellFrames_; }

std::filesystem::path DemoDriver::projectFolder() const {
    if (app_.store_ == nullptr) {
        return {};
    }
    return app_.store_->session.project.folder;
}

std::optional<std::filesystem::path> DemoDriver::takeCapture() { return run_.takeCapture(); }

bool DemoDriver::invoke(const char* command, std::string& why) {
    ws::CreateWorkspace* create = app_.create_.get();
    if (create == nullptr || create->commands == nullptr) {
        why = "no Create workspace";
        return false;
    }
    const ui::shell::GateContext ctx = create->gates ? create->gates() : ui::shell::GateContext{};
    const ui::session::Gate g = create->commands->invoke(command, ctx);
    if (!g.enabled()) {
        why = fmt::format("{} is not available: {}", command, g.reason);
        return false;
    }
    return true;
}

// Types the request into the composer and presses Send (the `create.send` command, as the button and Enter do).
bool DemoDriver::sendRequest(const std::string& text, std::string& why) {
    if (app_.create_ == nullptr) {
        why = "no Create workspace";
        return false;
    }
    app_.create_->setDraft(text);
    return invoke(ws::cmd::kSend, why);
}

// A key as the keyboard sends it, with Cmd (and Shift) held: into the application's own shortcut handler, the way the
// Director arm's Cmd+Z goes (`handleEditorShortcut` reads `SDL_GetModState`).
void DemoDriver::pressKey(int key, bool shift) {
    const SDL_Keymod mod = static_cast<SDL_Keymod>(SDL_KMOD_GUI | (shift ? SDL_KMOD_SHIFT : 0));
    SDL_SetModState(mod);
    SDL_Event e{};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.timestamp = SDL_GetTicksNS();
    e.key.windowID = app_.window_->id();
    e.key.key = static_cast<SDL_Keycode>(key);
    e.key.scancode = key == SDLK_Z ? SDL_SCANCODE_Z : SDL_SCANCODE_UNKNOWN;
    e.key.mod = mod;
    e.key.down = true;
    SDL_PushEvent(&e);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    SDL_PushEvent(&e);
    keyReset_ = 4;
}

void DemoDriver::step() {
    const auto now = std::chrono::steady_clock::now();
    if (!started_) {
        started_ = true;
        began_ = now;
    }
    ++frames_;
    if (keyReset_ > 0 && --keyReset_ == 0) {
        SDL_SetModState(SDL_KMOD_NONE); // the scripted Cmd (and Shift) are let go, as fingers are
    }
    const double seconds = std::chrono::duration<double>(now - began_).count();
    if (timelapse_ > 0.0 && seconds >= nextTimelapse_ && !done_) {
        nextTimelapse_ = seconds + timelapse_;
        std::error_code ec;
        std::filesystem::create_directories(run_.outDir() / "timelapse", ec);
        run_.capture(fmt::format("timelapse/{:04d}.png", timelapseIndex_++));
    }
    if (!done_ && run_.tick(seconds)) {
        done_ = true;
        for (const std::string& line : run_.summary()) {
            log::info("{}", line);
        }
        std::ofstream summary(run_.outDir() / fmt::format("{}{}-summary.txt", run_.arm(), reopen_ ? "-reopen" : ""));
        for (const std::string& line : run_.summary()) {
            summary << line << "\n";
        }
    }
}

// ---- C2: the multi-agent demo (the C2 plan, section 8) ------------------------------------------------------------

void DemoDriver::buildC2() {
    DemoRun& r = run_;
    State& st = *s_;
    Application& a = app_;
    r.declare("1", "prompt in Create");
    r.declare("2a", "two delegation rows");
    r.declare("2b", "art agent: Blender to GLB + preview");
    r.declare("3", "engine agent: import + wire");
    r.declare("4", "review renders");
    r.declare("5", "status bar: two agents");
    r.declare("6", "decision: Art agent asks");
    r.declare("7", "show holds; close + resume");
    r.declare("8", "change list + one Cmd+Z");
    r.declare("9", "box note + revision #2");
    r.declare("10a", "Details > Usage");
    r.declare("10b", "reopen: journal delegations");

    // 0: Studio is up, a project is open in Create, Claude is set up.
    r.addPhase(DemoPhase{
        "settle", scaled(600.0), {"1"}, false, "Studio did not reach Create with a project and Claude", true, nullptr,
        [this, &a, &r, &st] {
            if (a.shellFrames_ < 90 || a.store_ == nullptr || !a.store_->session.projectOpen() || a.create_ == nullptr ||
                a.ai_ == nullptr) {
                return false;
            }
            if (a.store_->workspace.current != ui::shell::WorkspaceId::Create) {
                (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Create);
                return false;
            }
            if (!a.ai_->configured()) {
                r.fail("1", "Claude is not set up in this Studio: " + a.ai_->unconfiguredReason());
                r.stop("no Claude");
                return true;
            }
            const ai::ArtLaneStatus lane = a.ai_->artLaneStatus();
            log::info("ui-script c2demo: project {}; art lane {}{}", a.store_->session.project.file,
                      lane.available ? "available" : "OFF: ", lane.available ? "" : lane.reason);
            st.tasksBefore = a.ai_->history().size();
            if (envOr("AVGEN_DEMO_PROVOKE_DECISION") == "1") {
                // A real account: tools/demo/run-demo.sh put a different file at assets/models/obelisk_body.glb, and the
                // request asks for that name, so the art agent's import meets it and the engine asks the person (step 6).
                std::error_code ec;
                log::info("ui-script c2demo: provoking the decision; assets/models/obelisk_body.glb {}",
                          std::filesystem::exists(projectFolder() / "assets" / "models" / "obelisk_body.glb", ec)
                              ? "is in place"
                              : "IS MISSING (run through tools/demo/run-demo.sh)");
            }
            r.capture("00-create-ready.png");
            return true;
        }});

    // 1: the request, typed into Create and sent.
    r.addPhase(DemoPhase{
        "send the request", scaled(120.0), {"1"}, false, "no iteration started", true,
        [this, &r] {
            std::string prompt = envOr("AVGEN_DEMO_PROMPT", kC2Prompt);
            if (envOr("AVGEN_DEMO_PROVOKE_DECISION") == "1") {
                prompt += " Have the art agent export the body as art/out/obelisk_body.glb and import it itself under that name.";
            }
            app_.create_->setDraft(prompt);
            r.capture("01-prompt-typed.png");
        },
        [this, &a, &r, &st] {
            if (r.capturesPending()) {
                return false; // the typed prompt is photographed before it is sent
            }
            if (st.task == nullptr) {
                std::string why;
                if (a.create_->draft().empty() || !invoke(ws::cmd::kSend, why)) {
                    if (!why.empty() && r.phaseSeconds() > 5.0) {
                        r.fail("1", why);
                        return true;
                    }
                }
                st.task = a.ai_->currentTask();
                if (st.task != nullptr && a.ai_->history().size() <= st.tasksBefore && st.task->finished()) {
                    st.task.reset();
                }
                return false;
            }
            const ws::Iteration* it = a.create_->model().log().newest();
            if (it == nullptr || it->task != st.task) {
                return false;
            }
            st.iteration1 = it->id;
            // ADR-2651: a sent message is a turn; it becomes an iteration once it changes something (2b checks it did).
            r.pass("1", fmt::format("sent from the composer; the orchestrator's turn started: \"{}\"", demoClip(it->request, 90)));
            return true;
        }});

    // 2a, 5, 6, 7: iteration 1, watched as it runs. The decision and the show happen whenever the agents reach them.
    r.addPhase(DemoPhase{
        "iteration 1", scaled(1800.0), {"2a", "5", "6", "7"}, false, "iteration 1 did not finish", false, nullptr,
        [this, &a, &r, &st] {
            const std::shared_ptr<ai::AgentTask> task = st.task;
            if (task == nullptr) {
                return true;
            }
            const ws::Iteration* it = a.create_->model().log().find(st.iteration1);
            // 2a: the thread's delegation rows.
            if (!r.recorded("2a") && it != nullptr) {
                const std::vector<ws::DelegationView> views = ws::delegationViews(*it);
                for (const ws::DelegationView& v : views) {
                    st.sawArt = st.sawArt || v.agent == "art";
                    st.sawEngine = st.sawEngine || v.agent == "engine";
                }
                if (st.sawArt && st.sawEngine) {
                    r.pass("2a", fmt::format("{} delegation row(s) in the thread: {}", views.size(), [&] {
                               std::string out;
                               for (const ws::DelegationView& v : views) {
                                   out += fmt::format("{}{} \"{}\" ({})", out.empty() ? "" : "; ", ws::agentChip(v.agent),
                                                      demoClip(v.description, 50), v.state);
                               }
                               return out;
                           }()));
                    r.capture("02a-delegation-rows.png");
                }
            }
            // 5: both agents at work, and the status bar's tooltip with each one's tokens.
            const ui::studio::AgentTask* active = a.store_->agents.active();
            int running = 0;
            bool artBlender = false;
            if (active != nullptr) {
                for (const ui::studio::AgentLine& l : active->lines) {
                    if ((l.role == "art" || l.role == "engine") && l.running) {
                        ++running;
                    }
                    artBlender = artBlender || (l.role == "art" && l.running && l.step == "blender.run");
                }
            }
            if (!r.recorded("5") && st.tipFrame < 0 && running >= 2) {
                a.shell_.showAgentTip();
                st.tipFrame = 3;
            } else if (st.tipFrame > 0) {
                if (--st.tipFrame == 0) {
                    const std::string tip = ui::shell::agentTip(a.store_->agents);
                    const std::string bar = ui::shell::agentText(a.store_->agents);
                    const bool perAgent = tip.find("Art") != std::string::npos && tip.find("Engine") != std::string::npos &&
                                          tip.find("tokens") != std::string::npos;
                    r.capture("05-status-two-agents.png");
                    if (perAgent) {
                        r.pass("5", fmt::format("status \"{}\"; tooltip: {}", demoClip(bar, 80), demoClip(tip, 220)));
                    } else {
                        r.fail("5", fmt::format("two agents ran but the tooltip does not list both with tokens: {}", demoClip(tip, 220)));
                    }
                }
            } else if (st.tipFrame == 0 && !r.capturesPending()) {
                a.shell_.hideAgentTip();
                st.tipFrame = -2;
            }
            // 6: a decision. The card names the asking agent and No is its default; the driver answers the default.
            if (const std::optional<ai::TaskHold> hold = task->hold(); hold && hold->decision && !r.capturesPending()) {
                const std::optional<ws::HeldCard> card = ws::heldCardFor(hold);
                if (card && card->hasDecision()) {
                    std::string def;
                    std::string proceed; // the choice that lets the flow continue: Yes, never a destructive one
                    bool defaultDestructive = false;
                    for (const ws::HeldOption& o : card->options) {
                        if (o.isDefault) {
                            def = o.id;
                            defaultDestructive = o.destructive;
                        } else if (!o.destructive && !o.dataLoss && (proceed.empty() || o.id == "yes")) {
                            proceed = o.id;
                        }
                    }
                    // The art agent's question is answered Yes (import as a new version) so the iteration goes on; any
                    // other agent's question is answered with its default, as before.
                    const std::string answer = (card->agent == "art" && !proceed.empty()) ? proceed : def;
                    if (!r.recorded("6")) {
                        if (card->agent == "art") {
                            r.capture("06-decision-card.png");
                            const bool ok = card->title == "Art agent asks" && def == "no" && !defaultDestructive;
                            const std::string say = fmt::format("\"{}\": {} (default '{}'); the driver answered '{}'",
                                                                card->title, demoClip(card->prompt, 120), def, answer);
                            ok ? r.pass("6", say) : r.fail("6", say);
                        } else {
                            st.otherDecision = card->title;
                            log::info("ui-script c2demo: a decision from {} ('{}'), answered with its default '{}'",
                                      card->agent.empty() ? "the orchestrator" : card->agent, card->title, answer);
                        }
                    }
                    if (!r.capturesPending() && st.answered.insert(card->decisionId).second) {
                        a.create_->answerDecision(card->decisionId, answer);
                    }
                }
            }
            // 7: an output window opened while the art agent is in Blender holds the task and cuts the run off.
            if (artBlender && st.blenderSince < 0.0) {
                st.blenderSince = r.now();
            } else if (!artBlender) {
                st.blenderSince = -1.0;
            }
            const bool tipDone = r.recorded("5") || (st.blenderSince >= 0.0 && r.now() - st.blenderSince > 8.0);
            if (!st.showOpened && artBlender && tipDone && st.tipFrame < 0 && !task->hold()) {
                OutputDesc desc;
                desc.name = kOutputName;
                desc.display = 0;
                desc.width = 480;
                desc.height = 270;
                desc.borderless = false;
                if (auto added = a.outputs_.add(desc); !added) {
                    r.fail("7", "could not add an output window: " + added.error().message);
                    st.showOpened = st.showClosed = st.resumed = true;
                } else if (auto opened = a.outputs_.open(*a.context_, *a.shaders_); !opened) {
                    r.fail("7", "could not open the output window: " + opened.error().message);
                    st.showOpened = st.showClosed = st.resumed = true;
                } else {
                    st.showOpened = true;
                    st.showAt = r.now();
                    st.showRevision = a.engine_->revisions().project;
                    log::info("ui-script c2demo: opened an output window while the art agent runs blender.run");
                }
            }
            if (st.showOpened && !st.showClosed) {
                for (const ai::Activity& act : task->activities()) {
                    st.cutOffSeen = st.cutOffSeen || (act.kind == ai::ActivityKind::Note && act.title == "Cut off by the show");
                    st.parkedSeen = st.parkedSeen || (act.kind == ai::ActivityKind::Hold && act.data.is_object() &&
                                                      act.data.value("parked", false));
                }
                const std::optional<ai::TaskHold> hold = task->hold();
                if (hold && hold->reason == ai::TaskHold::Reason::Show && !st.showHeldSeen && a.store_->show.active) {
                    st.showHeldSeen = true;
                    r.capture("07-held-show.png");
                }
                // The window stays open until the orchestrator's turn has ended against the hold (the task is parked:
                // "Held: the request was cut short by a show"), as it would while a person watches the show; then it
                // closes and Resume sends the model the calls that were refused. A turn that is still going after
                // a while is let go on: closing the window then simply lets its next write through.
                // A real model's Blender run can be over before the window opens (ADR-2600: it was, within 5 s); then no
                // run is cut off, and the hold itself (the next write refused, the turn parked) is what the step shows.
                const bool seen = st.showHeldSeen && (st.cutOffSeen || st.parkedSeen) && r.now() - st.showAt > 2.0;
                if ((seen && (st.parkedSeen || r.now() - st.showAt > scaled(240.0))) || r.now() - st.showAt > scaled(360.0)) {
                    const bool nothingWrote = a.engine_->revisions().project == st.showRevision;
                    a.outputs_.remove(kOutputName);
                    st.showClosed = true;
                    if (!st.showHeldSeen || !nothingWrote) {
                        r.fail("7", fmt::format("show: held {}, Blender run cut off {}, nothing written {}",
                                                st.showHeldSeen ? "yes" : "NO", st.cutOffSeen ? "yes" : "NO",
                                                nothingWrote ? "yes" : "NO"));
                    }
                    // Whatever was seen, the task is Held until it is resumed: the iteration goes on (a failed step must
                    // not strand it for the rest of the phase).
                }
            }
            if (st.showClosed && !st.resumed && !r.capturesPending()) {
                const std::optional<ws::HeldCard> card = ws::heldCardFor(*task);
                if (card && card->kind == ws::HeldKind::ShowEnded && card->canResume) {
                    r.capture("07-show-ended-resume.png");
                    st.resumed = true;
                    st.stage = 1;
                } else if (!card && task->state() != ai::TaskState::Held) {
                    st.resumed = true; // the turn was still running: its next write simply went through
                    if (!r.recorded("7")) {
                        r.pass("7", fmt::format("an output window held the task (Held: show){}; nothing wrote; closing it let "
                                                "the running turn go on",
                                                st.cutOffSeen ? " and cut the Blender run off" : ""));
                    }
                }
            }
            if (st.stage == 1 && !r.capturesPending()) {
                a.create_->resumeHeld();
                st.stage = 2;
            } else if (st.stage == 2 && task->state() != ai::TaskState::Held) {
                st.stage = 3;
                if (!r.recorded("7")) {
                    r.pass("7", fmt::format("an output window held the task (Held: show){}; nothing wrote while it was open; "
                                            "closed it, and Resume continued the iteration",
                                            st.cutOffSeen ? " and cut the art agent's Blender run off" : ""));
                }
            }
            if (!task->finished()) {
                return false;
            }
            // The iteration ended: what did not happen is said.
            if (!r.recorded("2a")) {
                // The request names the art agent; whether the orchestrator also hands the wiring to the engine agent is
                // its own choice, so only a missing art row is a product failure.
                const std::string say = fmt::format("the iteration ended with delegations art {} engine {}",
                                                    st.sawArt ? "yes" : "no", st.sawEngine ? "yes" : "no");
                st.sawArt ? r.skip("2a", say + " (model-dependent: the orchestrator did not delegate to both agents)")
                          : r.fail("2a", say);
            }
            if (!r.recorded("5")) {
                r.skip("5", "the art and engine agents never ran at the same moment (model-dependent: the orchestrator "
                            "delegated one after the other)");
            }
            if (!r.recorded("6")) {
                r.skip("6", st.otherDecision.empty()
                                ? "no agent asked a question in iteration 1 (model-dependent: set AVGEN_DEMO_PROVOKE_DECISION=1 "
                                  "to make the art agent's import meet a file that exists)"
                                : "only " + st.otherDecision + " came up; the art agent asked nothing");
            }
            if (!r.recorded("7")) {
                r.skip("7", st.showOpened ? "the show was opened but the hold was not seen to end"
                                          : "the art agent was never seen inside a blender.run (model-dependent)");
            }
            log::info("ui-script c2demo: iteration 1 ended {} ({})", ai::taskStateName(task->state()), task->outcome().summary);
            if (a.outputs_.find(kOutputName) != nullptr) {
                a.outputs_.remove(kOutputName);
            }
            return true;
        }});

    // 2b, 3, 4: what iteration 1 left behind.
    r.addPhase(DemoPhase{
        "iteration 1 results", scaled(600.0), {"2b", "3", "4"}, false, "the results did not arrive", false, nullptr,
        [this, &a, &r, &st] {
            const ws::Iteration* it = a.create_->model().log().find(st.iteration1);
            if (it == nullptr) {
                return false;
            }
            const std::vector<ws::ResultGroup> groups = a.create_->results();
            const ws::ResultGroup* group = nullptr;
            for (const ws::ResultGroup& g : groups) {
                if (g.iteration == st.iteration1) {
                    group = &g;
                }
            }
            const std::filesystem::path project = projectFolder();
            const std::size_t glbs = filesIn(project / "art" / "out", ".glb");
            const std::size_t pngs = filesIn(project / "art" / "preview", ".png");
            if (!r.recorded("2b") && group != nullptr) {
                for (const ws::ResultCard& c : group->cards) {
                    if (c.art && c.author == "Art agent" && glbs > 0) {
                        r.pass("2b", fmt::format("art/out has {} GLB(s), art/preview {} PNG(s); Results shows \"{}\" authored "
                                                 "\"{}\"", glbs, pngs, c.title, c.author));
                        r.capture("02b-results-art-preview.png");
                        break;
                    }
                }
            }
            if (!r.recorded("3")) {
                if (const std::optional<app::JournalOutcome> outcome = a.create_->outcomeOf(*it); outcome) {
                    const std::vector<ws::ChangeGroup> cg = ws::groupAffected(outcome->affected);
                    const bool imported = rowsBy(cg, "Files", "engine") || rowsBy(cg, "Scene", "engine");
                    const bool wired = rowsBy(cg, "Reactivity", "engine");
                    std::string routes;
                    for (const ws::ChangeGroup& g : cg) {
                        if (g.name == "Reactivity") {
                            for (const ws::ChangeRow& row : g.rows) {
                                routes += (routes.empty() ? "" : ", ") + row.label;
                            }
                        }
                    }
                    const std::string say = fmt::format("engine agent: parts in the scene {}, routes {} [{}]", imported ? "yes" : "NO",
                                                        wired ? "yes" : "NO", demoClip(routes, 120));
                    if (imported && wired) {
                        r.pass("3", say);
                    } else if (!st.sawEngine) {
                        r.skip("3", say + " (model-dependent: the orchestrator never delegated to the engine agent)");
                    } else {
                        r.fail("3", say);
                    }
                }
            }
            if (!r.recorded("4") && group != nullptr) {
                std::size_t review = 0;
                std::size_t orchestrator = 0;
                for (const ws::ResultCard& c : group->cards) {
                    review += c.review() && c.present ? 1 : 0;
                    orchestrator += !c.art && c.author == "Orchestrator" && c.present ? 1 : 0;
                }
                if (review > 0 || (orchestrator > 0 && r.phaseSeconds() > scaled(240.0))) {
                    r.pass("4", fmt::format("iteration {} has {} review frame(s) and {} orchestrator still(s) in Results", it->n,
                                            review, orchestrator));
                    r.capture("04-review-frames.png");
                }
            }
            return r.recorded("2b") && r.recorded("3") && r.recorded("4");
        }});

    // 8: What changed, filtered by agent, then one Cmd+Z takes the whole iteration back (and Cmd+Shift+Z returns it).
    r.addPhase(DemoPhase{
        "change list and undo", scaled(120.0), {"8"}, false, "the undo was not seen", false, nullptr,
        [this, &a, &r, &st] {
            const ws::Iteration* it = a.create_->model().log().find(st.iteration1);
            if (it == nullptr || r.capturesPending()) {
                return false;
            }
            auto& history = a.edits_.history();
            switch (st.undoStage) {
            case 0: {
                a.create_->showChanges("");
                st.undoStage = 1;
                st.undoAt = r.now();
                return false;
            }
            case 1: {
                if (r.now() - st.undoAt < 0.5) {
                    return false;
                }
                r.capture("08-what-changed-all.png");
                a.create_->showChanges("art");
                st.undoStage = 2;
                st.undoAt = r.now();
                return false;
            }
            case 2: {
                if (r.now() - st.undoAt < 0.5) {
                    return false;
                }
                r.capture("08-what-changed-art.png");
                const std::optional<app::JournalOutcome> outcome = a.create_->outcomeOf(*it);
                const std::vector<ws::AgentChip> chips =
                    outcome ? ws::agentChips(ws::groupAffected(outcome->affected)) : std::vector<ws::AgentChip>{};
                // An engine chip is wanted only when the orchestrator delegated to the engine agent (its choice).
                const bool counts = chipCount(chips, "art") > 0 && (!st.sawEngine || chipCount(chips, "engine") > 0) &&
                                    chipCount(chips, "avgen") > 0 && chipCount(chips, "unattributed") == 0;
                st.noteJob = chipsText(chips); // kept for the verdict below
                if (!counts) {
                    r.fail("8", "the change list's chips: " + chipsText(chips) + " (wanted Art, Engine and Orchestrator > 0, "
                                "Unattributed 0)");
                    a.create_->closeDetails();
                    return true;
                }
                a.create_->closeDetails();
                st.undoBefore = history.undoSize();
                ImGui::SetWindowFocus(nullptr); // the composer must not take Cmd+Z as a text undo
                pressKey(SDLK_Z, false);
                st.undoStage = 3;
                st.undoAt = r.now();
                return false;
            }
            case 3: {
                const bool gone = a.engine_->composition() == nullptr ||
                                  a.engine_->composition()->findNode("obelisk_seams") == nullptr;
                if (history.undoSize() + 1 == st.undoBefore) {
                    r.capture("08-undone.png");
                    st.undoStage = 4;
                    st.undoAt = r.now();
                    st.stage = gone ? 1 : 0;
                    return false;
                }
                if (r.now() - st.undoAt > 3.0 && st.undoByKey) {
                    // The key did not reach the shortcut handler (a text field had it): the same command through the registry.
                    st.undoByKey = false;
                    std::string why;
                    (void)invoke(ui::shell::cmd::kUndo, why);
                    st.undoAt = r.now();
                }
                if (r.now() - st.undoAt > 6.0) {
                    r.fail("8", fmt::format("{}; one Cmd+Z did not take one entry back (history {} -> {})", st.noteJob,
                                            st.undoBefore, history.undoSize()));
                    return true;
                }
                return false;
            }
            case 4: {
                if (r.now() - st.undoAt < 0.5) {
                    return false;
                }
                ImGui::SetWindowFocus(nullptr);
                pressKey(SDLK_Z, true); // Cmd+Shift+Z: back as it was, so the revision builds on iteration 1
                st.undoStage = 5;
                st.undoAt = r.now();
                return false;
            }
            default: {
                if (history.undoSize() == st.undoBefore) {
                    r.pass("8", fmt::format("What changed: {}; one {} took iteration {} back (history {} -> {}, the obelisk {}); "
                                            "Cmd+Shift+Z brought it back",
                                            st.noteJob, st.undoByKey ? "Cmd+Z" : "Edit > Undo (the key did not reach it)", it->n,
                                            st.undoBefore, st.undoBefore - 1, st.stage == 1 ? "gone" : "STILL THERE"));
                    return true;
                }
                if (r.now() - st.undoAt > 3.0) {
                    std::string why;
                    (void)invoke(ui::shell::cmd::kRedo, why);
                    st.undoAt = r.now();
                    st.undoStage = 6;
                }
                if (st.undoStage == 6 && r.now() - st.undoAt > 3.0) {
                    r.fail("8", "the redo did not bring iteration 1 back");
                    return true;
                }
                return false;
            }
            }
        }});

    // 9: a box note "too white" on the newest result, Request revision, and the viewer compares #2 with #1.
    r.addPhase(DemoPhase{
        "revision", scaled(1500.0), {"9"}, false, "the revision did not finish", false, nullptr,
        [this, &a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            ws::CreateWorkspace& create = *a.create_;
            if (!st.notePinned) {
                const ws::ViewerState& v = create.viewer().state();
                const std::vector<ws::ResultGroup> groups = create.results();
                const ws::ResultCard* card = v.a.empty() ? nullptr : ws::findCard(groups, v.a);
                if (card == nullptr) {
                    if (r.phaseSeconds() > scaled(120.0)) {
                        r.fail("9", "the viewer shows no result to pin a note on (iteration 1 left no picture)");
                        return true;
                    }
                    return false; // the viewer has not chosen its picture yet
                }
                st.notesBefore = create.model().notes().openCount();
                create.notes().scriptPaneGesture(*card, 0.35, 0.25, 0.65, 0.75, "too white");
                st.notePinned = true;
                st.noteJob = card->job;
                st.stage = 0;
                return false;
            }
            if (st.stage == 0) {
                // The note is added at once (ADR-2650); its node follows: the briefing wants it, so wait for it.
                if (create.model().notes().openCount() <= st.notesBefore || create.notes().snapPending()) {
                    return false;
                }
                r.capture("09-box-note.png");
                std::string why;
                st.tasksBefore = a.ai_->history().size();
                if (!invoke(ws::cmd::kRequestRevision, why)) {
                    r.fail("9", "Request revision: " + why);
                    return true;
                }
                st.stage = 1;
                return false;
            }
            if (st.stage == 1) {
                const ws::Iteration* it = create.model().log().newest();
                if (it == nullptr || it->id == st.iteration1 || it->task == nullptr) {
                    return false;
                }
                st.iteration2 = it->id;
                st.task = it->task;
                st.stage = 2;
                return false;
            }
            if (st.stage == 2) {
                if (st.task->state() == ai::TaskState::Held) { // a decision in the revision: the default, as before
                    if (const std::optional<ws::HeldCard> card = ws::heldCardFor(*st.task);
                        card && card->hasDecision() && st.answered.insert(card->decisionId).second) {
                        for (const ws::HeldOption& o : card->options) {
                            if (o.isDefault) {
                                create.answerDecision(card->decisionId, o.id);
                            }
                        }
                    }
                }
                if (!st.task->finished()) {
                    return false;
                }
                st.stage = 3;
                st.stageAt = r.now();
                return false;
            }
            // The viewer's default pair: A from #2, B from #1 (once #2's results are listed).
            const std::vector<ws::ResultGroup> groups = create.results();
            const ws::ViewerState& v = create.viewer().state();
            const ws::ResultCard* ca = v.a.empty() ? nullptr : ws::findCard(groups, v.a);
            const ws::ResultCard* cb = v.b.empty() ? nullptr : ws::findCard(groups, v.b);
            if (ca != nullptr && cb != nullptr && ca->iteration == st.iteration2 && cb->iteration == st.iteration1) {
                ws::setMode(create.viewer().state(), ws::ViewMode::SideBySide);
                r.capture("09-compare-2-vs-1.png");
                const ws::Iteration* it2 = create.model().log().find(st.iteration2);
                const std::optional<app::JournalOutcome> outcome = it2 != nullptr ? create.outcomeOf(*it2) : std::nullopt;
                const std::vector<ws::ChangeGroup> groups =
                    outcome ? ws::groupAffected(outcome->affected) : std::vector<ws::ChangeGroup>{};
                const std::vector<ws::AgentChip> chips = ws::agentChips(groups);
                const ws::AttributionTally tally = ws::attributionTally(groups);
                // ADR-2620: the revision may change only what the orchestrator did (the art agent's file stayed outside the
                // project when its import was refused), and chips then do not show at all. The product's rule is that what
                // changed is named: at least one change, none unattributed.
                const std::string say =
                    fmt::format("note \"too white\" pinned on {}; iteration {} compares A:#{} \"{}\" with B:#{} \"{}\"; "
                                "its changes: {} ({} change(s), {} unattributed)",
                                st.noteJob, it2 != nullptr ? it2->n : 0, ca->n, ca->title, cb->n, cb->title,
                                chips.empty() && tally.rows > 0 ? std::string("all by the Orchestrator") : chipsText(chips),
                                tally.rows, tally.unattributed);
                (tally.rows > 0 && tally.unattributed == 0) ? r.pass("9", say)
                                                           : r.fail("9", say + " (a change with no agent named, or no change)");
                return true;
            }
            if (r.now() - st.stageAt > scaled(300.0)) {
                r.fail("9", fmt::format("iteration 2 ended {} but the viewer did not pair #2 with #1 (A {}, B {})",
                                        ai::taskStateName(st.task->state()), v.a, v.b));
                return true;
            }
            return false;
        }});

    // 10a: Details > Usage for the newest iteration: tokens per agent and the weekly share. Then the project is saved,
    // so the reopen launch opens what the person would.
    r.addPhase(DemoPhase{
        "usage and save", scaled(120.0), {"10a"}, false, "", false,
        [this] { app_.create_->showChanges(""); },
        [this, &a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            ws::CreateWorkspace& create = *a.create_;
            if (st.stage < 10) {
                if (r.phaseSeconds() < 0.5) {
                    return false;
                }
                r.capture("10a-details-usage.png");
                const ws::Iteration* it = create.model().log().newest();
                const std::optional<app::JournalOutcome> outcome = it != nullptr ? create.outcomeOf(*it) : std::nullopt;
                if (it == nullptr || !outcome) {
                    r.fail("10a", "no finished iteration to read");
                    return true;
                }
                const ws::UsageSummary u = ws::usageSummary(it->n, outcome->byAgent, -1.0, {},
                                                            ws::WeeklyReading{outcome->weeklyBefore, outcome->weeklyAfter});
                std::string rows;
                for (const ws::UsageRowText& row : u.rows) {
                    rows += fmt::format("{}{}: {}", rows.empty() ? "" : "; ", row.agent, row.tokens);
                }
                const std::string say = fmt::format("{} | {} | {}", u.heading, rows, u.weekly.empty() ? "no weekly share" : u.weekly);
                if (u.rows.size() < 2) {
                    r.fail("10a", say + " (wanted a row per agent)");
                } else if (!u.weekly.empty()) {
                    r.pass("10a", say);
                } else if (!outcome->weeklyBefore && !outcome->weeklyAfter) {
                    // Claude Code reports a seven-day utilisation in a rate_limit_event only when the account nears a
                    // limit, so a real account far from one reports none and Studio rightly shows no share (ADR-2610).
                    r.skip("10a", say + " (the account reported no seven-day utilisation during the iteration)");
                } else {
                    r.fail("10a", say + " (one reading was captured but no share is shown)");
                }
                st.stage = 10;
                {   // what the reopen launch must find in the journal: this run's own record of the iterations
                    std::size_t its = 0;
                    std::size_t dels = 0;
                    for (const ws::Iteration& i : create.model().log().iterations()) {
                        its += ws::isConversation(i) ? 0 : 1; // ADR-2651: chat turns are not iterations
                        dels += i.delegations.size();
                    }
                    std::ofstream(r.outDir() / "c2demo-journal.txt") << its << " " << dels << "\n";
                }
                (void)a.projectUi_->save();
                st.stageAt = r.now();
                return false;
            }
            if (a.projectUi_->busy() || (a.store_->session.dirty() && r.now() - st.stageAt < scaled(60.0))) {
                return false;
            }
            create.closeDetails();
            log::info("ui-script c2demo: saved the project ({}); the reopen launch (AVGEN_DEMO_REOPEN=1) checks step 10b",
                      a.store_->session.dirty() ? "STILL DIRTY" : "clean");
            return true;
        }});
    // 10b is the reopen launch's.
    r.addPhase(DemoPhase{"hand over to the reopen launch", 1.0, {}, false, "", false, nullptr, [&r] {
                             r.skip("10b", "checked by the second launch (AVGEN_DEMO_REOPEN=1), which reopens Studio on this "
                                           "project");
                             return true;
                         }});
}

void DemoDriver::buildC2Reopen() {
    DemoRun& r = run_;
    Application& a = app_;
    r.declare("10b", "reopen: journal delegations");
    r.addPhase(DemoPhase{
        "reopened thread", scaled(300.0), {"10b"}, false, "the journal's iterations did not come back", false, nullptr,
        [&a, &r] {
            if (a.shellFrames_ < 90 || a.create_ == nullptr || a.store_ == nullptr || !a.store_->session.projectOpen() ||
                r.capturesPending()) {
                return false;
            }
            if (a.store_->workspace.current != ui::shell::WorkspaceId::Create) {
                (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Create);
                return false;
            }
            const ws::IterationLog& log = a.create_->model().log();
            std::size_t iterations = 0;
            std::size_t delegations = 0;
            std::set<std::string> agents;
            std::size_t live = 0;
            for (const ws::Iteration& it : log.iterations()) {
                iterations += ws::isConversation(it) ? 0 : 1; // ADR-2651: chat turns are not iterations
                live += it.live() ? 1 : 0;
                delegations += it.delegations.size();
                for (const app::JournalDelegation& d : it.delegations) {
                    agents.insert(d.agent);
                }
            }
            if (delegations == 0) {
                return false;
            }
            a.create_->expandDelegations(true);
            if (r.phaseSeconds() < 1.0) {
                return false;
            }
            r.capture("10b-reopened-thread.png");
            std::string who;
            for (const std::string& ag : agents) {
                who += (who.empty() ? "" : ", ") + ws::agentLabel(ag);
            }
            const std::string say = fmt::format("a new Studio process read {} iteration(s) from the journal with {} delegation(s) "
                                                "({}); {} of them live in this run", iterations, delegations, who, live);
            // "Live" is an iteration with a running task in THIS process (Iteration::live()); a reopened journal has none.
            // The first launch wrote what it recorded; the journal must give back exactly that.
            std::size_t wantIts = 0;
            std::size_t wantDels = 0;
            const bool haveWant = static_cast<bool>(std::ifstream(r.outDir() / "c2demo-journal.txt") >> wantIts >> wantDels);
            const bool same = !haveWant || (iterations == wantIts && delegations == wantDels);
            const std::string full = say + (haveWant ? fmt::format("; the first launch recorded {} iteration(s) and {} delegation(s)",
                                                                   wantIts, wantDels)
                                                     : "; no record from the first launch");
            live == 0 && same ? r.pass("10b", full) : r.fail("10b", full);
            return true;
        }});
}

// ---- J1: the owner's acceptance journey, end to end (Phase G, G-8) -----------------------------------------------

void DemoDriver::buildJourney() {
    DemoRun& r = run_;
    State& st = *s_;
    Application& a = app_;
    r.declare("1", "launch to Home");
    r.declare("2", "new project with music");
    r.declare("3", "lands in Create");
    r.declare("4", "describe; agents build");
    r.declare("5", "results; region note");
    r.declare("6", "Inspect; ask about it");
    r.declare("7", "revision; #2 beside #1");
    r.declare("8", "nudge in Inspect");
    r.declare("9a", "render");
    r.declare("9b", "perform");
    r.declare("10", "save; relaunch offers Continue");

    r.addPhase(DemoPhase{
        "home", scaled(600.0), {"1"}, false, "Home did not appear", true, nullptr, [&a, &r] {
            if (a.shellFrames_ < 90 || a.store_ == nullptr || a.projectUi_ == nullptr || r.capturesPending()) {
                return false;
            }
            if (a.store_->session.projectOpen()) {
                r.fail("1", "a project was already open; the journey starts from Home (no --project)");
                r.stop("not at Home");
                return true;
            }
            if (a.store_->workspace.current != ui::shell::WorkspaceId::Home) {
                return false;
            }
            const ui::studio::HomeModel home = a.projectUi_->home(ui::studio::ExampleFilter::All);
            r.capture("01-home.png");
            r.pass("1", fmt::format("Home with New project; {} recent, {} example(s)", home.recent.size(), home.examples.size()));
            return true;
        }});

    r.addPhase(DemoPhase{
        "new project", scaled(300.0), {"2"}, false, "the project did not open", true,
        [&a, &r, &st] {
            const std::string stamp = fmt::format("{:%Y%m%d-%H%M%S}", std::chrono::system_clock::now());
            st.projectName = "Tide Garden " + stamp;
            // The music: AVGEN_DEMO_MUSIC, else a generated click track in the output folder. A named .wav that does not
            // exist yet is where the click track is written (the fake run's scratch HOME reads only its own Desktop).
            std::filesystem::path music = envOr("AVGEN_DEMO_MUSIC");
            std::error_code ec;
            if (music.empty() || (music.extension() == ".wav" && !std::filesystem::exists(music, ec))) {
                if (music.empty()) {
                    music = r.outDir() / "tide-garden-click.wav";
                }
                if (!writeClickTrack(music)) {
                    log::warn("ui-script journey: could not write the click track {}", music.string());
                    music.clear();
                }
            }
            ui::studio::NewProjectRequest req;
            req.name = st.projectName;
            // ADR-2660: no default projects folder. The journey names its own, as a person would choose one:
            // AVGEN_DEMO_PROJECTS, else a folder in the run's output (granted by the controller like a chosen one).
            req.location = envOr("AVGEN_DEMO_PROJECTS");
            if (req.location.empty()) {
                req.location = r.outDir() / "projects";
            }
            std::error_code mkEc;
            std::filesystem::create_directories(req.location, mkEc);
            req.start = ui::studio::StartingPoint::Empty;
            req.music = music;
            st.projectFile = ui::studio::projectFileFor(req.location, req.name);
            if (!a.projectUi_->newProject(req)) {
                r.fail("2", "New project was refused");
                r.stop("no project");
            }
        },
        [this, &a, &r] {
            if (!a.store_->session.projectOpen() || a.projectUi_->busy()) {
                return false;
            }
            const bool audio = a.engine_->hasAudio();
            if (!audio && r.phaseSeconds() < scaled(60.0)) {
                return false;
            }
            r.capture("02-project-created.png");
            std::string why;
            if (!audio) {
                for (const auto& n : a.store_->notifications.history) {
                    if (n.title.find("music") != std::string::npos) {
                        why = ": " + n.title;
                    }
                }
            }
            const std::string say = fmt::format("project.create made {}; music {}{}", a.store_->session.project.file,
                                                audio ? "imported" : "NOT imported", why);
            audio ? r.pass("2", say) : r.fail("2", say);
            return true;
        }});

    r.addPhase(DemoPhase{"landing", scaled(30.0), {"3"}, false, "", false, nullptr, [&a, &r] {
                             if (a.store_->workspace.current != ui::shell::WorkspaceId::Create) {
                                 return false;
                             }
                             r.capture("03-landed-in-create.png");
                             r.pass("3", "a new project lands in Create");
                             return true;
                         }});

    r.addPhase(DemoPhase{
        "describe", scaled(1800.0), {"4"}, false, "the iteration did not finish", false,
        [&a, &st] {
            st.tasksBefore = a.ai_ != nullptr ? a.ai_->history().size() : 0;
            a.create_->setDraft(envOr("AVGEN_DEMO_PROMPT", kJourneyPrompt));
        },
        [this, &a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            if (st.task == nullptr) {
                std::string why;
                if (!a.create_->draft().empty() && !invoke(ws::cmd::kSend, why) && r.phaseSeconds() > 5.0) {
                    r.fail("4", "Send: " + why);
                    return true;
                }
                const ws::Iteration* it = a.create_->model().log().newest();
                if (it != nullptr && it->task != nullptr) {
                    st.task = it->task;
                    st.iteration1 = it->id;
                }
                return false;
            }
            const ws::Iteration* it = a.create_->model().log().find(st.iteration1);
            const ui::studio::AgentTask* active = a.store_->agents.active();
            if (st.tipFrame < 0 && active != nullptr && active->lines.size() >= 2) {
                a.shell_.showAgentTip();
                st.tipFrame = 3;
            } else if (st.tipFrame > 0 && --st.tipFrame == 0) {
                r.capture("04-agents-working.png");
            } else if (st.tipFrame == 0 && !r.capturesPending()) {
                a.shell_.hideAgentTip();
                st.tipFrame = -2;
            }
            if (st.task->state() == ai::TaskState::Held) {
                if (const std::optional<ws::HeldCard> card = ws::heldCardFor(*st.task);
                    card && card->hasDecision() && st.answered.insert(card->decisionId).second) {
                    for (const ws::HeldOption& o : card->options) {
                        if (o.isDefault) {
                            a.create_->answerDecision(card->decisionId, o.id);
                        }
                    }
                }
            }
            if (!st.task->finished() || it == nullptr) {
                return false;
            }
            const std::vector<ws::DelegationView> views = ws::delegationViews(*it);
            std::set<std::string> agents;
            for (const ws::DelegationView& v : views) {
                agents.insert(v.agent);
            }
            const std::size_t models = filesIn(projectFolder() / "assets" / "models", ".glb");
            const std::string say = fmt::format("iteration {} {}: {} delegation(s) ({}), {} model(s) imported", it->n,
                                                ai::taskStateName(st.task->state()), views.size(),
                                                agents.contains("art") && agents.contains("engine") ? "art + engine"
                                                                                                    : "not both agents",
                                                models);
            (st.task->state() == ai::TaskState::Completed && !views.empty()) ? r.pass("4", say) : r.fail("4", say);
            return true;
        }});

    r.addPhase(DemoPhase{
        "annotate", scaled(600.0), {"5"}, false, "no result arrived to annotate", false, nullptr, [&a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            ws::CreateWorkspace& create = *a.create_;
            if (!st.notePinned) {
                const ws::ViewerState& v = create.viewer().state();
                // The groups are a value (results() builds them): a card points into them, so they outlive the card.
                const std::vector<ws::ResultGroup> groups = create.results();
                const ws::ResultCard* card = v.a.empty() ? nullptr : ws::findCard(groups, v.a);
                if (card == nullptr) {
                    return false;
                }
                st.notesBefore = create.model().notes().openCount();
                create.notes().scriptPaneGesture(*card, 0.2, 0.45, 0.8, 0.85, "the rings read as black slabs");
                st.notePinned = true;
                st.noteJob = fmt::format("\"{}\" by {}", card->title, card->author.empty() ? "?" : card->author);
                return false;
            }
            if (create.model().notes().openCount() <= st.notesBefore || create.notes().snapPending()) {
                return false;
            }
            r.capture("05-region-note.png");
            r.pass("5", fmt::format("a result arrived ({}) and a region note \"the rings read as black slabs\" is pinned on it",
                                    st.noteJob));
            return true;
        }});

    r.addPhase(DemoPhase{
        "inspect", scaled(120.0), {"6"}, false, "", false,
        [&a] { (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Inspect); },
        [&a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            if (st.stage == 0) {
                const scene::Composition* c = a.engine_->composition();
                std::string node;
                for (const char* name : {"ring_b", "ring_a", "ring_c"}) {
                    if (c != nullptr && c->findNode(name) != nullptr) {
                        node = name;
                        break;
                    }
                }
                if (node.empty() && c != nullptr && !c->nodes().empty() && c->nodes().front()) {
                    node = c->nodes().front()->name;
                }
                if (node.empty()) {
                    r.fail("6", "the scene has no node to select");
                    return true;
                }
                a.store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Node, node}});
                st.noteJob = node;
                st.stage = 1;
                st.stageAt = r.now();
                return false;
            }
            if (st.stage == 1) {
                if (r.now() - st.stageAt < 1.5) {
                    return false;
                }
                r.capture("06-inspect-selected.png");
                // "Ask the art agent" from Inspect: the reference goes to Create's composer, which opens.
                if (a.inspect_->host.askArtAgent) {
                    a.inspect_->host.askArtAgent(st.noteJob);
                }
                st.stage = 2;
                st.stageAt = r.now();
                return false;
            }
            if (r.now() - st.stageAt < 0.5) {
                return false;
            }
            const std::string draft = a.create_->draft();
            a.create_->setDraft(draft + "make it glow from inside.");
            r.capture("06-ask-about-this.png");
            const bool ok = draft.find(st.noteJob) != std::string::npos &&
                            a.store_->workspace.current == ui::shell::WorkspaceId::Create;
            const std::string say = fmt::format("Inspect selected {}; Ask the art agent opened Create with \"{}\"", st.noteJob,
                                                demoClip(draft, 80));
            ok ? r.pass("6", say) : r.fail("6", say);
            st.stage = 0;
            return true;
        }});

    r.addPhase(DemoPhase{
        "iterate", scaled(1500.0), {"7"}, false, "the revision did not finish", false, nullptr, [this, &a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            ws::CreateWorkspace& create = *a.create_;
            if (st.stage == 0) {
                std::string why;
                if (!invoke(ws::cmd::kRequestRevision, why)) {
                    r.fail("7", "Request revision: " + why);
                    return true;
                }
                st.stage = 1;
                return false;
            }
            if (st.stage == 1) {
                const ws::Iteration* it = create.model().log().newest();
                if (it == nullptr || it->id == st.iteration1 || it->task == nullptr) {
                    return false;
                }
                st.iteration2 = it->id;
                st.task = it->task;
                st.stage = 2;
                return false;
            }
            if (st.stage == 2) {
                if (!st.task->finished()) {
                    return false;
                }
                st.stage = 3;
                st.stageAt = r.now();
                return false;
            }
            const std::vector<ws::ResultGroup> groups = create.results();
            const ws::ViewerState& v = create.viewer().state();
            const ws::ResultCard* ca = v.a.empty() ? nullptr : ws::findCard(groups, v.a);
            const ws::ResultCard* cb = v.b.empty() ? nullptr : ws::findCard(groups, v.b);
            if (ca != nullptr && cb != nullptr && ca->iteration == st.iteration2 && cb->iteration == st.iteration1) {
                ws::setMode(create.viewer().state(), ws::ViewMode::SideBySide);
                r.capture("07-round2-beside-round1.png");
                r.pass("7", fmt::format("the revision ran; the viewer shows #{} \"{}\" beside #{} \"{}\"{}", ca->n, ca->title,
                                        cb->n, cb->title, cb->older ? " (marked older version)" : ""));
                st.stage = 0;
                return true;
            }
            if (r.now() - st.stageAt > scaled(300.0)) {
                r.fail("7", fmt::format("iteration 2 ended {} but the viewer did not pair it with #1",
                                        ai::taskStateName(st.task->state())));
                return true;
            }
            return false;
        }});

    r.addPhase(DemoPhase{
        "inspect nudge", scaled(120.0), {"8"}, false, "the Edit drag did not land", false,
        [&a, &st] {
            (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Inspect);
            a.store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Node, st.noteJob}});
            a.editDemoStage_ = 0;
            a.editDemoDrag_ = 0;
            a.editDemoAt_ = a.shellFrames_;
            a.editDemoFrames_ = 0;
            a.editDemoLook_.clear();
            st.historyBefore = a.edits_.history().undoSize();
        },
        [&a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            std::string say;
            const bool more = a.stepEditGestures(1, say);
            if (!say.empty()) {
                log::info("ui-script journey: {}", say);
            }
            if (more) {
                return false;
            }
            const std::size_t after = a.edits_.history().undoSize();
            r.capture("08-edit-nudge.png");
            const std::string verdict = fmt::format("a row drag in Inspect on {}: {} (history {} -> {}, the same history as the "
                                                    "agents' iterations: top entry \"{}\")",
                                                    st.noteJob, demoClip(say, 100), st.historyBefore, after,
                                                    a.edits_.history().undoLabel());
            after == st.historyBefore + 1 ? r.pass("8", verdict) : r.fail("8", verdict);
            return true;
        }});

    r.addPhase(DemoPhase{
        "render", scaled(900.0), {"9a"}, false, "the render did not finish", false,
        [&a, &st] {
            (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Render);
            for (const ui::session::JobEntry& j : a.store_->jobs.jobs) {
                st.jobsBefore.insert(j.job.id);
            }
            ws::RenderForm& form = a.render_->form();
            form.wholeSong = false;
            form.start = 0.0;
            form.end = 2.0;
            form.width = 640;
            form.height = 360;
            form.fps = 24.0;
            a.render_->renderNow();
            log::info("ui-script journey: Render now ({})", a.render_->problem());
        },
        [&a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            for (const ui::session::JobEntry& j : a.store_->jobs.jobs) {
                if (st.jobsBefore.contains(j.job.id)) {
                    continue;
                }
                if (st.renderJob.empty()) {
                    st.renderJob = j.job.id;
                    r.capture("09a-render-running.png");
                }
                if (j.job.id == st.renderJob && j.job.finished()) {
                    r.capture("09a-render-done.png");
                    const std::string say = fmt::format("{} {} ({} frames)", j.job.id, api::jobStateName(j.job.state),
                                                        j.job.framesDone);
                    j.job.state == api::JobState::Succeeded ? r.pass("9a", say) : r.fail("9a", say);
                    return true;
                }
            }
            return false;
        }});

    r.addPhase(DemoPhase{
        "perform", scaled(120.0), {"9b"}, false, "the show did not start", false,
        [&a] {
            a.performController_->enter();
            (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Perform);
        },
        [&a, &r, &st] {
            if (r.capturesPending()) {
                return false;
            }
            if (st.stage == 0) {
                if (!a.store_->show.active || a.store_->workspace.current != ui::shell::WorkspaceId::Perform ||
                    r.phaseSeconds() < 2.0) {
                    return false;
                }
                r.capture("09b-perform.png");
                st.stage = 1;
                return false;
            }
            a.performController_->leave();
            (void)a.store_->setWorkspace(ui::shell::WorkspaceId::Create);
            std::string reasons;
            for (const std::string& s : a.store_->show.reasons) {
                reasons += (reasons.empty() ? "" : ", ") + s;
            }
            r.pass("9b", "performance mode on: the Perform workspace with the show running (" + reasons + "); then left");
            st.stage = 0;
            return true;
        }});

    r.addPhase(DemoPhase{
        "save", scaled(120.0), {"10"}, false, "the project did not save", false,
        [&a] { (void)a.projectUi_->save(); },
        [&a, &r, &st] {
            if (a.projectUi_->busy() || a.store_->session.dirty() || a.store_->show.active) {
                return false;
            }
            std::ofstream(r.outDir() / "journey-project.txt") << a.store_->session.project.file << "\n" << st.projectName << "\n";
            r.skip("10", fmt::format("saved {} (clean); the relaunch launch (AVGEN_DEMO_REOPEN=1) checks Home offers Continue",
                                     a.store_->session.project.file));
            return true;
        }});
}

void DemoDriver::buildJourneyReopen() {
    DemoRun& r = run_;
    Application& a = app_;
    r.declare("10", "relaunch offers Continue");
    r.addPhase(DemoPhase{
        "relaunch", scaled(600.0), {"10"}, false, "Home did not appear", false, nullptr, [&a, &r] {
            if (a.shellFrames_ < 90 || a.store_ == nullptr || a.projectUi_ == nullptr || r.capturesPending()) {
                return false;
            }
            if (a.store_->workspace.current != ui::shell::WorkspaceId::Home) {
                return false;
            }
            std::string expected;
            {
                std::ifstream in(r.outDir() / "journey-project.txt");
                std::getline(in, expected);
            }
            const ui::studio::HomeModel home = a.projectUi_->home(ui::studio::ExampleFilter::All);
            r.capture("10-relaunch-home.png");
            if (!home.continueCard) {
                r.fail("10", "Home offers no Continue card");
                return true;
            }
            const std::string say = fmt::format("Home offers Continue \"{}\" ({})", home.continueCard->name,
                                                home.continueCard->file.string());
            (expected.empty() || home.continueCard->file == std::filesystem::path(expected)) ? r.pass("10", say)
                                                                                           : r.fail("10", say + "; expected " + expected);
            return true;
        }});
}

// ---- the host side ----------------------------------------------------------------------------------------------

void Application::bindDemoArm() {
    const auto arms = parseUiScript(options_.uiScript);
    if (!arms || !(has(*arms, UiScriptArm::C2Demo) || has(*arms, UiScriptArm::Journey))) {
        return;
    }
    std::filesystem::path out = envOr("AVGEN_DEMO_OUT");
    if (out.empty() && options_.demoOut) {
        out = *options_.demoOut;
    }
    if (out.empty()) {
        std::error_code ec;
        out = std::filesystem::current_path(ec) / "demo-out";
    }
    demo_ = std::make_unique<DemoDriver>(*this, has(*arms, UiScriptArm::C2Demo) ? DemoDriver::Kind::C2 : DemoDriver::Kind::Journey,
                                         out);
    uiScript_.setDemoStep([this] {
        if (demo_ == nullptr || demoQuit_) {
            return;
        }
        demo_->step();
        if (!demoCapture_) {
            demoCapture_ = demo_->takeCapture();
        }
        if (demo_->done() && !demoCapture_) {
            demoQuit_ = true;
            const int failures = demo_->run().failures();
            uiScript_.report(failures == 0,
                             fmt::format("{} step(s) failed or did not run", failures), demo_->run().arm().c_str());
        }
    });
}

// ADR-2690: `--e2e <filter>`, the Studio E2E suite (app/e2e/studio_e2e.hpp), hosted the way the demo is.
void Application::bindE2eArm() {
    const auto arms = parseUiScript(options_.uiScript);
    if (!arms || !has(*arms, UiScriptArm::E2E)) {
        return;
    }
    std::filesystem::path out = options_.e2eOut.value_or(std::filesystem::path());
    if (out.empty()) {
        std::error_code ec;
        out = std::filesystem::current_path(ec) / "studio-e2e-out";
    }
    e2e_ = std::make_unique<e2e::Driver>(*this, options_.e2eFilter.empty() ? std::string("smoke") : options_.e2eFilter, out);
    uiScript_.setE2eStep([this] {
        if (e2e_ == nullptr || demoQuit_) {
            return;
        }
        e2e_->step();
        if (!demoCapture_) {
            demoCapture_ = e2e_->takeCapture();
        }
        if (e2e_->done() && !demoCapture_) {
            demoQuit_ = true;
            const int failures = e2e_->failures();
            uiScript_.report(failures == 0, fmt::format("{} test(s) failed", failures), "studio-e2e");
        }
    });
}

} // namespace avgen::app
