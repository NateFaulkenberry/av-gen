// The Studio E2E suite's driver (ADR-2690..2693). See app/e2e/studio_e2e.hpp.

#include "app/e2e/studio_e2e.hpp"

#include "app/application.hpp"
#include "app/take_control.hpp"
#include "app/take_playback.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "platform/window.hpp"
#include "ui/workspace/perform_workspace.hpp"
#include "ui/workspace/render_workspace.hpp"
#include "gpu/readback.hpp"
#include "params/parameter.hpp"
#include "scene/composition.hpp"
#include "ui/control_panel.hpp"
#include "ui/imgui_layer.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/store.hpp"

#include <thread>
#include <atomic>
#include <SDL3/SDL.h>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <spdlog/sinks/callback_sink.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdlib>
#include <fstream>
#include <cstdio>
#include <iterator>
#include <mutex>

namespace avgen::app::e2e {

namespace fs = std::filesystem;
using ui::e2e::Verdict;

// ---- T: building a test ------------------------------------------------------------------------------------------

T::T(std::string id, std::string category, std::string title) {
    def_.id = std::move(id);
    def_.category = std::move(category);
    def_.title = std::move(title);
}
T& T::screen(std::string s) {
    def_.screen = std::move(s);
    return *this;
}
T& T::component(std::string c) {
    def_.component = std::move(c);
    return *this;
}
T& T::expect(std::string e) {
    def_.expected = std::move(e);
    return *this;
}
T& T::tag(std::string tag) {
    def_.tags.push_back(std::move(tag));
    return *this;
}
T& T::knownDefect(std::string branch) {
    def_.knownDefect = std::move(branch);
    return *this;
}
T& T::home() {
    def_.home = true;
    def_.tags.emplace_back("home");
    return *this;
}
T& T::handed() {
    def_.handed = true;
    def_.tags.emplace_back("handed");
    return *this;
}
T& T::step(std::string name, StepFn fn, double timeout) {
    def_.steps.push_back(Step{std::move(name), std::move(fn), timeout, 0.0});
    return *this;
}
T& T::cleanup(std::string name, StepFn fn, double timeout) {
    def_.cleanup.push_back(Step{std::move(name), std::move(fn), timeout, 0.0});
    return *this;
}
T& T::timed(std::string name, StepFn fn, double budgetMs, double timeout) {
    def_.steps.push_back(Step{std::move(name), std::move(fn), timeout, budgetMs});
    return *this;
}
T& T::click(std::string name, Query q) {
    return step(std::move(name), [q](Driver& d) { return d.click(q); });
}
T& T::rightClick(std::string name, Query q) {
    return step(std::move(name), [q](Driver& d) { return d.click(q, 1); });
}
T& T::doubleClick(std::string name, Query q) {
    return step(std::move(name), [q](Driver& d) { return d.click(q, 0, 2); });
}
T& T::hover(std::string name, Query q) {
    return step(std::move(name), [q](Driver& d) { return d.hover(q); });
}
T& T::type(std::string name, Query q, std::string text, bool replace) {
    return step(std::move(name), [q, text, replace](Driver& d) { return d.type(q, text, replace); });
}
T& T::key(std::string name, std::string chord) {
    return step(std::move(name), [chord](Driver& d) { return d.key(chord); });
}
T& T::waitFor(std::string name, std::function<bool(Driver&)> ok, std::string what, double timeout) {
    return step(
        std::move(name),
        [ok, what](Driver& d) { return ok(d) ? StepResult::done() : StepResult::running("waiting for " + what); },
        timeout);
}
T& T::check(std::string name, std::function<std::optional<std::string>(Driver&)> problem) {
    return step(std::move(name), [problem](Driver& d) {
        if (auto p = problem(d)) {
            return StepResult::fail(*p);
        }
        return StepResult::done();
    });
}
T& T::frames(std::string name, int n) {
    return step(std::move(name), [n](Driver& d) { return d.wait(n); });
}
T& T::capture(std::string name) {
    return step("capture " + name, [name](Driver& d) {
        if (d.phase() == 0) {
            d.capture(name);
            d.setPhase(1);
            return StepResult::running();
        }
        return StepResult::done();
    });
}

// ---- the log tap -------------------------------------------------------------------------------------------------

struct Driver::LogTap {
    std::mutex mutex;
    std::vector<std::string> lines;
    std::shared_ptr<spdlog::sinks::sink> sink;
};

namespace {

constexpr int kWarmupFrames = 60;   // Studio's first frames lay the docks out and load the fonts
constexpr int kSettleFrames = 3;    // between tests
constexpr float kNoPointer = -FLT_MAX;

std::string envOr(const char* name, std::string fallback = {}) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::string(v) : std::move(fallback);
}

std::string safeName(std::string s) {
    for (char& c : s) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '.') {
            c = '-';
        }
    }
    return s;
}

// "Cmd+Shift+Z" -> keycode and modifiers. Unknown key names give 0.
struct Chord {
    SDL_Keycode key = 0;
    SDL_Keymod mods = SDL_KMOD_NONE;
};
Chord parseChord(const std::string& spec) {
    Chord c;
    std::size_t start = 0;
    std::vector<std::string> parts;
    while (start <= spec.size()) {
        const std::size_t plus = spec.find('+', start + 1 > spec.size() ? spec.size() : start + 1);
        // a chord ending in "+" (the key itself) keeps it
        std::string part = spec.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        parts.push_back(part);
        if (plus == std::string::npos) {
            break;
        }
        start = plus + 1;
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string& p = parts[i];
        const bool last = i + 1 == parts.size();
        if (!last) {
            if (p == "Cmd") c.mods = static_cast<SDL_Keymod>(c.mods | SDL_KMOD_LGUI);
            else if (p == "Shift") c.mods = static_cast<SDL_Keymod>(c.mods | SDL_KMOD_LSHIFT);
            else if (p == "Alt" || p == "Option") c.mods = static_cast<SDL_Keymod>(c.mods | SDL_KMOD_LALT);
            else if (p == "Ctrl") c.mods = static_cast<SDL_Keymod>(c.mods | SDL_KMOD_LCTRL);
            continue;
        }
        static const std::map<std::string, SDL_Keycode> named{
            {"Escape", SDLK_ESCAPE}, {"Enter", SDLK_RETURN},  {"Return", SDLK_RETURN}, {"Tab", SDLK_TAB},
            {"Space", SDLK_SPACE},   {"Shift", SDLK_LSHIFT}, {"Backspace", SDLK_BACKSPACE}, {"Delete", SDLK_DELETE},
            {"Up", SDLK_UP},         {"Down", SDLK_DOWN},     {"Left", SDLK_LEFT},     {"Right", SDLK_RIGHT},
            {"Home", SDLK_HOME},     {"End", SDLK_END},       {"PageUp", SDLK_PAGEUP}, {"PageDown", SDLK_PAGEDOWN},
            {",", SDLK_COMMA},       {".", SDLK_PERIOD},      {"/", SDLK_SLASH},       {"F1", SDLK_F1}};
        if (auto it = named.find(p); it != named.end()) {
            c.key = it->second;
        } else if (p.size() == 1 && std::isalnum(static_cast<unsigned char>(p[0]))) {
            c.key = static_cast<SDL_Keycode>(std::tolower(static_cast<unsigned char>(p[0])));
        }
        if (c.key == SDLK_LSHIFT) {
            c.mods = static_cast<SDL_Keymod>(c.mods | SDL_KMOD_LSHIFT); // Shift held on its own
        }
    }
    return c;
}

std::string workspaceKey(ui::shell::WorkspaceId id) { return std::string(ui::shell::workspace(id).key); }

} // namespace

// ---- construction ------------------------------------------------------------------------------------------------

Driver::Driver(Application& app, std::string filter, fs::path outDir)
    : app_(app), filter_(std::move(filter)), outDir_(std::move(outDir)) {
    std::error_code ec;
    fs::create_directories(outDir_ / "captures", ec);
    scratch_ = outDir_ / "scratch";
    fs::create_directories(scratch_, ec);
    visual_ = envOr("AVGEN_E2E_VISUAL") == "1";
    acceptBaselines_ = envOr("AVGEN_E2E_ACCEPT") == "1";
    baselines_ = envOr("AVGEN_E2E_BASELINES");
    if (baselines_.empty()) {
        if (const char* home = std::getenv("HOME")) {
            baselines_ = fs::path(home) / "Library" / "Caches" / "avgen-studio-e2e" / "baselines";
        }
    }
    std::vector<ui::e2e::TestTags> tags;
    const std::string group = envOr("AVGEN_E2E_GROUP");
    for (TestDef& t : allTests()) {
        tags.push_back({t.id, t.category, t.tags});
        if (ui::e2e::filterSelects(filter_, tags.back()) && inGroup(t, group)) {
            tests_.push_back(std::move(t));
        }
    }
    // What a double click in Finder does to Studio while it starts: the event is there before the first frame looks for one.
    if (const std::string package = envOr("AVGEN_E2E_OPEN"); !package.empty()) {
        (void)openFromFinder(package);
        phase_ = 0;
    }
    report_.run = filter_ + (group.empty() ? std::string() : " (" + group + ")");
    // A typo is reported once, by the Home process (or by the only process).
    for (const std::string& unknown : !group.empty() && group != "home" ? std::vector<std::string>{} : ui::e2e::unknownTerms(filter_, tags)) {
        ui::e2e::TestResult r;
        r.id = "filter." + unknown;
        r.category = "filter";
        r.title = "the filter names a test, category or tag";
        r.verdict = Verdict::Fail;
        r.detail = fmt::format("'{}' selects no test (a typo runs nothing; see --e2e-list)", unknown);
        report_.results.push_back(r);
    }
    // The warn and error lines, kept per test.
    logTap_ = std::make_shared<LogTap>();
    std::weak_ptr<LogTap> weak = logTap_;
    logTap_->sink = std::make_shared<spdlog::sinks::callback_sink_mt>([weak](const spdlog::details::log_msg& msg) {
        if (msg.level < spdlog::level::warn) {
            return;
        }
        if (auto tap = weak.lock()) {
            std::lock_guard lock(tap->mutex);
            tap->lines.push_back(fmt::format("[{}] {}", spdlog::level::to_string_view(msg.level),
                                             std::string_view(msg.payload.data(), msg.payload.size())));
        }
    });
    spdlog::default_logger()->sinks().push_back(logTap_->sink);
    log::info("studio-e2e: {} test(s) selected by '{}'; out {}", tests_.size(), filter_, outDir_.string());
}

Driver::~Driver() {
    if (logTap_ != nullptr && logTap_->sink != nullptr) {
        auto& sinks = spdlog::default_logger()->sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), logTap_->sink), sinks.end());
    }
    ui::e2e::ItemRegistry::get().enable(false);
    if (app_.window_ != nullptr) {
        app_.window_->scriptedDialog = nullptr;
    }
    if (app_.imgui_ != nullptr) {
        app_.imgui_->afterBackendFrame = nullptr;
    }
}

std::optional<fs::path> Driver::takeCapture() {
    if (captures_.empty()) {
        return std::nullopt;
    }
    fs::path p = captures_.front();
    captures_.pop_front();
    return p;
}

double Driver::num(const std::string& k) const {
    auto it = vars.find(k);
    return it == vars.end() ? 0.0 : std::atof(it->second.c_str());
}

void Driver::capture(const std::string& name) {
    const std::string file = safeName(name.ends_with(".png") ? name : name + ".png");
    captures_.push_back(outDir_ / "captures" / file);
    testCaptures_.push_back("captures/" + file);
}

void Driver::coverage(std::string screen, std::string kind, std::string label, std::string status) {
    report_.coverage.push_back({std::move(screen), std::move(kind), std::move(label), std::move(status)});
}

void Driver::timing(std::string what, double ms, int frames, double budgetMs, double worstFrameMs) {
    const std::string test = test_ < tests_.size() ? tests_[test_].id : std::string();
    report_.timings.push_back({test, std::move(what), ms, frames, budgetMs, worstFrameMs < 0.0 ? ms : worstFrameMs});
}

void Driver::note(const std::string& line) { testSteps_.push_back(line); }

// ---- reading Studio ------------------------------------------------------------------------------------------------

bool Driver::windowOpen(const std::string& name) const {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return false;
    }
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && ui::e2e::windowMatches(w->Name, w->RootWindow ? w->RootWindow->Name : "", name)) {
            return true;
        }
    }
    return false;
}

std::string Driver::hoveredWindow() const {
    ImGuiContext* g = ImGui::GetCurrentContext();
    return g != nullptr && g->HoveredWindow != nullptr ? std::string(g->HoveredWindow->Name) : std::string();
}

std::string Driver::topWindow() const {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return {};
    }
    // g->Windows is in display order, back to front. Tooltips do not take input and are not "on top" for this.
    for (int i = g->Windows.Size - 1; i >= 0; --i) {
        ImGuiWindow* w = g->Windows[i];
        if (w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_Tooltip) == 0 &&
            (w->Flags & ImGuiWindowFlags_ChildWindow) == 0) {
            return w->Name;
        }
    }
    return {};
}

std::vector<std::string> Driver::openPopups() const {
    std::vector<std::string> out;
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return out;
    }
    for (const ImGuiPopupData& p : g->OpenPopupStack) {
        out.push_back(p.Window != nullptr ? std::string(p.Window->Name) : fmt::format("popup {:08x}", p.PopupId));
    }
    return out;
}

bool Driver::anyModal() const {
    ImGuiContext* g = ImGui::GetCurrentContext();
    return g != nullptr && ImGui::GetTopMostPopupModal() != nullptr;
}

std::string Driver::workspace() const {
    return app_.store_ != nullptr ? workspaceKey(app_.store_->workspace.current) : std::string();
}

ui::studio::StudioStore& Driver::store() { return *app_.store_; }
ui::shell::StudioShell& Driver::shell() { return app_.shell_; }
ui::workspace::CreateWorkspace* Driver::create() { return app_.create_.get(); }
ui::inspect::InspectWorkspace* Driver::inspect() { return app_.inspect_.get(); }

std::string Driver::problemText() const {
    return app_.projectUi_ != nullptr && app_.projectUi_->failure() ? app_.projectUi_->failure()->error.message : std::string();
}

std::uint64_t Driver::worldFramesDrawn() const { return app_.worldFramesDrawn_; }

bool Driver::worldUnwatched() const { return app_.viewportWasUnwatched_; }
bool Driver::renderJobInLoop() const { return app_.host_ != nullptr && app_.host_->jobInLoop(); }
bool Driver::worldSuspended() const { return app_.viewportSuspended_; }
bool Driver::speedRunning() const { return app_.profilePause_->running(); }
bool Driver::worldPausedForSpeed() const { return app_.profilePaused_; }
bool Driver::lastSpeedRunShared() const { return app_.profilePause_->lastShared(); }

namespace {
std::shared_ptr<std::atomic<bool>> heldSave; // the release flag of the hold in force
} // namespace

bool Driver::saving() const { return app_.engine_->savePending(); }

void Driver::holdSaves(std::string fails) {
    heldSave = std::make_shared<std::atomic<bool>>(false);
    app_.engine_->beforeSaveRenameForTest = [released = heldSave, fails = std::move(fails)] {
        // Never for good: a test that fails before releasing must not keep Studio from closing.
        for (int i = 0; i < 3000 && !released->load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return fails;
    };
}

void Driver::releaseSaves() {
    if (heldSave != nullptr) {
        heldSave->store(true);
    }
    app_.engine_->beforeSaveRenameForTest = nullptr;
}
bool Driver::sceneHasNode(const std::string& name) {
    return app_.engine_ != nullptr && app_.engine_->composition() != nullptr &&
           app_.engine_->composition()->findNode(name) != nullptr;
}
ui::SequencePanel* Driver::sequencePanel() { return app_.panel_ != nullptr ? &app_.panel_->sequence : nullptr; }
ContactSoundPreview::State Driver::contactSounds() const { return app_.contactSounds_.state(); }
std::array<float, 2> Driver::clockFromSize() const {
    if (app_.panel_ == nullptr) {
        return {};
    }
    const auto box = app_.panel_->midi.clockBox();
    return {box.maxX - box.minX, box.maxY - box.minY};
}

Engine* Driver::engine() { return app_.engine_.get(); }
void Driver::setSavedAudioInput(const std::string& name) { app_.settings_.live.audioInput = name; }
std::string Driver::openSyntheticInput() {
    app_.settings_.live.audioInput = "synthetic:2";
    const auto r = app_.openAudioInput(app_.settings_.live.audioInput);
    return r ? std::string() : r.error().message;
}
void Driver::closeSyntheticInput() {
    app_.settings_.live.audioInput.clear();
    if (app_.engine_ != nullptr) {
        app_.engine_->stopAudioInput();
    }
}
Driver::TakeNow Driver::takeNow() const {
    TakeNow n;
    if (app_.takes_ != nullptr) {
        n.recording = app_.takes_->recording();
        n.countIn = app_.takes_->countIn();
        n.seconds = app_.takes_->seconds();
        n.directory = app_.takes_->directory();
    }
    if (app_.watching_ != nullptr) {
        n.watching = app_.watching_->name();
    }
    return n;
}
std::string Driver::renderTake() const { return app_.render_ != nullptr ? app_.render_->form().take : std::string(); }
std::vector<std::string> Driver::historyLabels() const { return app_.edits_.history().labels(); }
std::string Driver::newestAuthor() const {
    const auto entries = app_.edits_.history().undoEntries();
    return entries.empty() || entries.back().command == nullptr ? std::string{} : entries.back().command->author;
}
ui::ControlPanel* Driver::advancedPanel() { return app_.panel_.get(); }
std::size_t Driver::undoDepth() { return app_.edits_.history().undoSize(); }
std::string Driver::undoLabel() { return app_.edits_.history().undoLabel(); }
void Driver::openSettingsFromSheet() { app_.projectSurfaceHost().openSettings(); }
void Driver::autosaveEvery(double seconds) {
    app_.autosaveInScripted_ = seconds > 0.0;
    app_.autosaveSecondsForTest_ = seconds;
}
void Driver::cleanUpAfter(double quietSeconds) {
    app_.cleanupQuietForTest_ = quietSeconds > 0.0 ? std::optional(quietSeconds) : std::nullopt;
}
bool Driver::cleaningUp() const { return app_.cleanup_ != nullptr && app_.cleanup_->cleaner().running(); }
bool Driver::cleanupDue() const { return app_.cleanup_ != nullptr && app_.cleanup_->cleaner().due(); }
std::string Driver::cleanupPausedLine() const { return app_.panel_ != nullptr ? app_.panel_->settings.cleanupPaused : std::string(); }

bool Driver::projectOpen() const { return app_.store_ != nullptr && app_.store_->session.projectOpen(); }

bool Driver::opening() const {
    return app_.projectUi_ != nullptr && app_.projectUi_->appState().phase == ui::studio::AppPhase::Opening;
}

std::string Driver::openingStage() const {
    return app_.projectUi_ != nullptr ? app_.projectUi_->appState().openingStage : std::string();
}

fs::path Driver::projectFile() const {
    return app_.store_ != nullptr ? fs::path(app_.store_->session.project.file) : fs::path();
}

nlohmann::json Driver::callTool(const std::string& tool, const nlohmann::json& args, std::string* error) {
    if (app_.operator_ == nullptr) {
        if (error != nullptr) {
            *error = "no operator session";
        }
        return nullptr;
    }
    const api::CallResult r = app_.operator_->session().call(tool, args);
    if (!r.success) {
        if (error != nullptr) {
            *error = r.error ? r.error->message : "failed";
        }
        return nullptr;
    }
    return r.result;
}

nlohmann::json Driver::callAssistantTool(const std::string& tool, const nlohmann::json& args, std::string* error) {
    if (app_.ai_ == nullptr) {
        if (error != nullptr) {
            *error = "no assistant session";
        }
        return nullptr;
    }
    const api::CallResult r = app_.ai_->session().call(tool, args);
    if (!r.success) {
        if (error != nullptr) {
            *error = r.error ? r.error->message : "failed";
        }
        return nullptr;
    }
    return r.result;
}

std::vector<ui::e2e::ClipFinding> Driver::clipped(const std::string& window) const {
    std::vector<ui::e2e::LayoutItem> layout;
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (const Item& it : items().items()) {
        if (!it.labelled || !ui::e2e::windowMatches(it.window, it.rootWindow, window)) {
            continue;
        }
        // A window that scrolls sideways shows the rest by scrolling: nothing in it is cut.
        if (g != nullptr) {
            if (ImGuiWindow* w = ImGui::FindWindowByID(it.windowId); w != nullptr && w->ScrollbarX) {
                continue;
            }
        }
        layout.push_back({it.shown(), it.window, it.rect, it.clip});
    }
    // An item's rectangle is its frame, which for a Selectable or a row spans the window's padding past the end of its
    // text; a few points of frame under the edge hide nothing a person reads. A label cut by more than this is.
    constexpr float kFrameSlack = 8.0f;
    return ui::e2e::clippedAtRightEdge(layout, kFrameSlack);
}

float Driver::windowWidth() const {
    return ImGui::GetCurrentContext() != nullptr ? ImGui::GetIO().DisplaySize.x : 0.0f;
}
float Driver::windowHeight() const {
    return ImGui::GetCurrentContext() != nullptr ? ImGui::GetIO().DisplaySize.y : 0.0f;
}

// ---- input ---------------------------------------------------------------------------------------------------------

void Driver::pushFrame(std::vector<Input> frame) { queue_.push_back(std::move(frame)); }

void Driver::feed(const Input& in) {
    SDL_Event e{};
    const std::uint32_t win = in.window != 0 ? in.window : app_.window_->id();
    switch (in.kind) {
    case Input::Kind::Move:
        pointerX_ = in.x;
        pointerY_ = in.y;
        pointerSet_ = true;
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.timestamp = SDL_GetTicksNS();
        e.motion.windowID = win;
        e.motion.x = in.x;
        e.motion.y = in.y;
        break;
    case Input::Kind::Down:
    case Input::Kind::Up:
        e.type = in.kind == Input::Kind::Down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.timestamp = SDL_GetTicksNS();
        e.button.windowID = win;
        e.button.button = in.button == 1 ? SDL_BUTTON_RIGHT : in.button == 2 ? SDL_BUTTON_MIDDLE : SDL_BUTTON_LEFT;
        e.button.down = in.kind == Input::Kind::Down;
        e.button.clicks = static_cast<Uint8>(in.clicks);
        e.button.x = pointerX_;
        e.button.y = pointerY_;
        break;
    case Input::Kind::Key:
        heldMods_ = in.down ? in.mods : 0;
        SDL_SetModState(static_cast<SDL_Keymod>(in.down ? in.mods : 0));
        e.type = in.down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.timestamp = SDL_GetTicksNS();
        e.key.windowID = win;
        e.key.key = static_cast<SDL_Keycode>(in.key);
        e.key.scancode = SDL_GetScancodeFromKey(static_cast<SDL_Keycode>(in.key), nullptr);
        e.key.mod = static_cast<SDL_Keymod>(in.mods);
        e.key.down = in.down;
        break;
    case Input::Kind::Wheel:
        e.type = SDL_EVENT_MOUSE_WHEEL;
        e.wheel.timestamp = SDL_GetTicksNS();
        e.wheel.windowID = win;
        e.wheel.y = in.y;
        e.wheel.mouse_x = pointerX_;
        e.wheel.mouse_y = pointerY_;
        break;
    case Input::Kind::Text:
        e.type = SDL_EVENT_TEXT_INPUT;
        e.text.timestamp = SDL_GetTicksNS();
        e.text.windowID = win;
        e.text.text = in.text.c_str();
        break;
    case Input::Kind::Wait:
        return;
    }
    injecting_ = true;
    app_.handleInputEvent(e);
    injecting_ = false;
}

void Driver::afterBackendFrame() {
    // The backend has just queued the OS cursor (when the window has focus and the cursor is outside it); the scripted
    // pointer goes in after it, so it is the one this frame uses.
    if (pointerSet_) {
        ImGui::GetIO().AddMousePosEvent(pointerX_, pointerY_);
    }
}

StepResult Driver::gesture(const char* what) {
    if (!queue_.empty()) {
        return StepResult::running(what);
    }
    return StepResult::done();
}

bool Driver::hoverOk(const Item& target, std::string& why) const {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        why = "no ImGui context";
        return false;
    }
    // The item itself is hovered: nothing is in the way, whichever window drew it (a dock tab is the panel's item but
    // drawn in its dock host).
    if (!target.disabled && g->HoveredId == target.id) {
        return true;
    }
    ImGuiWindow* hw = g->HoveredWindow;
    const std::string hovered = hw != nullptr ? hw->Name : "(no window)";
    const bool sameWindow = hw != nullptr && (hw->ID == target.windowId || (hw->RootWindow != nullptr &&
                                                                            hw->RootWindow->ID == target.rootWindowId));
    if (!sameWindow) {
        why = fmt::format("the pointer over \"{}\" (in \"{}\") is over window \"{}\" instead: something drawn on top "
                          "takes the click",
                          target.shown(), target.window, hovered);
        return false;
    }
    if (!target.disabled && g->HoveredId != target.id) {
        const Item* other = items().findId(g->HoveredId);
        why = fmt::format("the pointer over \"{}\" hovers {} instead", target.shown(),
                          other != nullptr ? "\"" + other->shown() + "\"" : g->HoveredId == 0 ? std::string("nothing")
                                                                                              : fmt::format("item {:08x}", g->HoveredId));
        return false;
    }
    return true;
}

StepResult Driver::moveTo(float x, float y) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x;
        m.y = y;
        pushFrame({m});
        phase_ = 1;
        return StepResult::running("moving");
    }
    return gesture("moving");
}

StepResult Driver::hover(const Query& q) {
    if (phase_ == 0) {
        const Item* it = find(q);
        if (it == nullptr) {
            return StepResult::running(fmt::format("no \"{}\" in \"{}\"; there: {}", q.label, q.window, items().near(q.window)));
        }
        vars["_target"] = std::to_string(it->id);
        const ImVec2 c = it->centre();
        Input m;
        m.kind = Input::Kind::Move;
        m.x = c.x;
        m.y = c.y;
        pushFrame({m});
        pushFrame({}); // a frame for the hover to register
        phase_ = 1;
        return StepResult::running("hovering");
    }
    if (!queue_.empty()) {
        return StepResult::running("hovering");
    }
    const Item* it = items().findId(static_cast<ImGuiID>(std::stoul(vars["_target"])));
    if (it == nullptr) {
        return StepResult::fail(fmt::format("\"{}\" went away when the pointer reached it", q.label));
    }
    std::string why;
    if (!hoverOk(*it, why)) {
        return StepResult::fail(why);
    }
    return StepResult::done();
}

StepResult Driver::dropFile(const std::filesystem::path& file) {
    if (phase_ == 0) {
        dropPath_ = file.string();
        SDL_Event e{};
        e.type = SDL_EVENT_DROP_FILE;
        e.drop.windowID = SDL_GetWindowID(app_.window_->handle());
        e.drop.data = dropPath_.c_str();
        if (!SDL_PushEvent(&e)) {
            return StepResult::fail(fmt::format("could not push the drop event: {}", SDL_GetError()));
        }
        phase_ = 1;
        return StepResult::running("the drop is delivered");
    }
    return StepResult::done();
}

StepResult Driver::openFromFinder(const std::filesystem::path& file) {
    if (phase_ != 0) {
        return StepResult::done();
    }
    dropPath_ = file.string();
    SDL_Event e{};
    e.type = SDL_EVENT_DROP_FILE;
    e.drop.data = dropPath_.c_str();
    if (!SDL_PushEvent(&e)) {
        return StepResult::fail(fmt::format("could not push the open event: {}", SDL_GetError()));
    }
    phase_ = 1;
    return StepResult::running("the open is delivered");
}

StepResult Driver::click(const Query& q, int button, int clicks, bool checkHover) {
    if (phase_ == 0) {
        const Item* it = find(q);
        if (it == nullptr) {
            const auto any = items().findAll(Query{q.window, q.label, q.exact, q.fullLabel, 0, false});
            // Scrolled out of sight in a panel that scrolls: scroll it into view, as a person scrolls to it.
            if (!any.empty()) {
                if (ImGuiWindow* w = ImGui::FindWindowByID(any.front()->windowId); w != nullptr && w->ScrollMax.y > 0.0f) {
                    const float target = w->Scroll.y + (any.front()->rect.y0 - w->InnerRect.Min.y) - w->InnerRect.GetHeight() * 0.3f;
                    ImGui::SetScrollY(w, std::clamp(target, 0.0f, w->ScrollMax.y));
                }
            }
            return StepResult::running(any.empty()
                                           ? fmt::format("no \"{}\" in \"{}\"; there: {}", q.label,
                                                         q.window.empty() ? "any window" : q.window, items().near(q.window))
                                           : fmt::format("\"{}\" is there but out of sight (clipped or scrolled away)",
                                                         q.label));
        }
        if (checkHover && it->disabled) {
            // A click on a disabled control does nothing: the test meant to use it, so say why it could not.
            return StepResult::fail(fmt::format("\"{}\" is disabled", it->shown().empty() ? q.label : it->shown()));
        }
        vars["_target"] = std::to_string(it->id);
        const ImVec2 c = it->centre();
        Input m;
        m.kind = Input::Kind::Move;
        m.x = c.x;
        m.y = c.y;
        pushFrame({m});
        phase_ = 1;
        return StepResult::running("moving to " + q.label);
    }
    if (phase_ == 1) {
        if (!queue_.empty()) {
            return StepResult::running("moving to " + q.label);
        }
        const Item* it = items().findId(static_cast<ImGuiID>(std::stoul(vars["_target"])));
        if (it == nullptr) {
            return StepResult::fail(fmt::format("\"{}\" went away when the pointer reached it", q.label));
        }
        std::string why;
        if (checkHover && !hoverOk(*it, why)) {
            return StepResult::fail(why);
        }
        for (int i = 0; i < clicks; ++i) {
            Input d;
            d.kind = Input::Kind::Down;
            d.button = button;
            d.clicks = i + 1;
            Input u = d;
            u.kind = Input::Kind::Up;
            pushFrame({d});
            pushFrame({u});
        }
        pushFrame({}); // one frame for the click's consequence to be drawn
        phase_ = 2;
        return StepResult::running("clicking " + q.label);
    }
    return gesture("clicking");
}

StepResult Driver::clickAt(float x, float y, int button, int clicks) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x;
        m.y = y;
        pushFrame({m});
        // A double-click goes out as one gesture, its presses on back-to-back frames, as click() does.
        for (int i = 0; i < std::max(1, clicks); ++i) {
            Input d;
            d.kind = Input::Kind::Down;
            d.button = button;
            d.clicks = i + 1;
            Input u = d;
            u.kind = Input::Kind::Up;
            pushFrame({d});
            pushFrame({u});
        }
        pushFrame({});
        phase_ = 1;
        return StepResult::running("clicking");
    }
    return gesture("clicking");
}

StepResult Driver::cmdClickAt(float x, float y) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x;
        m.y = y;
        Input cmd;
        cmd.kind = Input::Kind::Key;
        cmd.key = static_cast<int>(SDLK_LGUI);
        cmd.mods = SDL_KMOD_LGUI;
        Input d;
        d.kind = Input::Kind::Down;
        Input u = d;
        u.kind = Input::Kind::Up;
        Input cmdUp = cmd;
        cmdUp.mods = 0;
        cmdUp.down = false;
        pushFrame({m});
        pushFrame({cmd});
        pushFrame({d});
        pushFrame({u});
        pushFrame({cmdUp});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("Cmd+clicking");
    }
    return gesture("Cmd+clicking");
}

StepResult Driver::drag(float x0, float y0, float x1, float y1, int steps) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x0;
        m.y = y0;
        pushFrame({m});
        Input d;
        d.kind = Input::Kind::Down;
        pushFrame({d});
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            Input s;
            s.kind = Input::Kind::Move;
            s.x = x0 + (x1 - x0) * t;
            s.y = y0 + (y1 - y0) * t;
            pushFrame({s});
        }
        Input u;
        u.kind = Input::Kind::Up;
        pushFrame({u});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("dragging");
    }
    return gesture("dragging");
}

StepResult Driver::cmdDrag(float x0, float y0, float x1, float y1, int steps) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x0;
        m.y = y0;
        pushFrame({m});
        Input shift;
        shift.kind = Input::Kind::Key;
        shift.key = SDLK_LGUI;
        shift.mods = SDL_KMOD_GUI;
        pushFrame({shift});
        Input d;
        d.kind = Input::Kind::Down;
        pushFrame({d});
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            Input s;
            s.kind = Input::Kind::Move;
            s.x = x0 + (x1 - x0) * t;
            s.y = y0 + (y1 - y0) * t;
            pushFrame({s});
        }
        Input u;
        u.kind = Input::Kind::Up;
        pushFrame({u});
        Input release = shift;
        release.down = false;
        release.mods = 0;
        pushFrame({release});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("dragging");
    }
    return gesture("dragging");
}

StepResult Driver::dragHeld(const std::string& chord, float x0, float y0, float x1, float y1, int steps) {
    if (phase_ == 0) {
        const Chord c = parseChord(chord);
        if (c.key == 0) {
            return StepResult::fail(fmt::format("the test names a key this driver does not know: '{}'", chord));
        }
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x0;
        m.y = y0;
        pushFrame({m});
        Input held;
        held.kind = Input::Kind::Key;
        held.key = static_cast<int>(c.key);
        held.mods = c.mods;
        pushFrame({held});
        pushFrame({});
        Input d;
        d.kind = Input::Kind::Down;
        pushFrame({d});
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            Input s;
            s.kind = Input::Kind::Move;
            s.x = x0 + (x1 - x0) * t;
            s.y = y0 + (y1 - y0) * t;
            pushFrame({s});
        }
        Input u;
        u.kind = Input::Kind::Up;
        pushFrame({u});
        pushFrame({});
        Input release = held;
        release.down = false;
        pushFrame({release});
        pushFrame({});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("dragging");
    }
    return gesture("dragging");
}

StepResult Driver::key(const std::string& chord) {
    if (phase_ == 0) {
        const Chord c = parseChord(chord);
        if (c.key == 0) {
            return StepResult::fail(fmt::format("the test names a key this driver does not know: '{}'", chord));
        }
        Input down;
        down.kind = Input::Kind::Key;
        down.key = static_cast<int>(c.key);
        down.mods = c.mods;
        Input up = down;
        up.down = false;
        pushFrame({down});
        std::vector<Input> release{up};
        if (c.mods != SDL_KMOD_NONE) {
            // The modifier keys themselves go up too, so ImGui does not think Cmd is still held.
            for (SDL_Keycode m : {SDLK_LGUI, SDLK_LSHIFT, SDLK_LALT, SDLK_LCTRL}) {
                Input mu;
                mu.kind = Input::Kind::Key;
                mu.key = static_cast<int>(m);
                mu.mods = 0;
                mu.down = false;
                release.push_back(mu);
            }
        }
        pushFrame(release);
        pushFrame({});
        phase_ = 1;
        return StepResult::running("pressing " + chord);
    }
    return gesture("pressing keys");
}

StepResult Driver::holdKey(const std::string& chord, int frames) {
    if (phase_ == 0) {
        const Chord c = parseChord(chord);
        if (c.key == 0) {
            return StepResult::fail(fmt::format("the test names a key this driver does not know: '{}'", chord));
        }
        Input down;
        down.kind = Input::Kind::Key;
        down.key = static_cast<int>(c.key);
        down.mods = c.mods;
        Input up = down;
        up.down = false;
        pushFrame({down});
        for (int i = 0; i < frames; ++i) {
            pushFrame({});
        }
        pushFrame({up});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("holding " + chord);
    }
    return gesture("holding keys");
}

StepResult Driver::holdKeyInProjection(const std::string& chord, int frames) {
    if (phase_ == 0) {
        std::uint32_t projection = 0;
        int count = 0;
        if (SDL_Window** windows = SDL_GetWindows(&count); windows != nullptr) {
            for (int i = 0; i < count; ++i) {
                if (windows[i] != app_.window_->handle()) {
                    projection = SDL_GetWindowID(windows[i]);
                }
            }
            SDL_free(windows);
        }
        const Chord c = parseChord(chord);
        if (projection == 0 || c.key == 0) {
            return StepResult::fail("there is no projection window to type into");
        }
        Input down;
        down.kind = Input::Kind::Key;
        down.key = static_cast<int>(c.key);
        down.mods = c.mods;
        down.window = projection;
        Input up = down;
        up.down = false;
        pushFrame({down});
        for (int i = 0; i < frames; ++i) {
            pushFrame({});
        }
        pushFrame({up});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("holding " + chord);
    }
    return gesture("holding keys");
}

StepResult Driver::scroll(float x, float y, float notches, int events) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x;
        m.y = y;
        pushFrame({m});
        pushFrame({});
        for (int i = 0; i < events; ++i) {
            Input w;
            w.kind = Input::Kind::Wheel;
            w.y = notches / static_cast<float>(std::max(events, 1));
            pushFrame({w});
        }
        pushFrame({});
        phase_ = 1;
        return StepResult::running("scrolling");
    }
    return gesture("scrolling");
}

StepResult Driver::dragRight(float x0, float y0, float x1, float y1, int steps) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x0;
        m.y = y0;
        pushFrame({m});
        Input d;
        d.kind = Input::Kind::Down;
        d.button = 1;
        pushFrame({d});
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            Input s;
            s.kind = Input::Kind::Move;
            s.x = x0 + (x1 - x0) * t;
            s.y = y0 + (y1 - y0) * t;
            pushFrame({s});
        }
        Input u;
        u.kind = Input::Kind::Up;
        u.button = 1;
        pushFrame({u});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("dragging with the right button");
    }
    return gesture("dragging");
}

StepResult Driver::dragButton(int button, float x0, float y0, float x1, float y1, int steps) {
    if (phase_ == 0) {
        Input m;
        m.kind = Input::Kind::Move;
        m.x = x0;
        m.y = y0;
        pushFrame({m});
        Input d;
        d.kind = Input::Kind::Down;
        d.button = button;
        pushFrame({d});
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            Input s;
            s.kind = Input::Kind::Move;
            s.x = x0 + (x1 - x0) * t;
            s.y = y0 + (y1 - y0) * t;
            pushFrame({s});
        }
        Input u;
        u.kind = Input::Kind::Up;
        u.button = button;
        pushFrame({u});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("dragging with a button");
    }
    return gesture("dragging");
}

Driver::Sphere Driver::nodeSphere(const std::string& name) {
    Sphere out;
    if (app_.engine_ == nullptr || app_.engine_->composition() == nullptr) {
        return out;
    }
    const scene::WorldBounds b = app_.engine_->composition()->nodeBounds(name);
    if (!b.valid) {
        return out;
    }
    const glm::vec3 c = b.centre();
    out.ok = true;
    out.centre = {c.x, c.y, c.z};
    out.radius = b.radius();
    return out;
}

std::optional<std::array<float, 2>> Driver::gizmoHandlePoint() {
    // A point on one of the move gizmo's axis arms, found the way the editor finds it: by asking `pickHandle`.
    if (app_.panel_ == nullptr || app_.engine_ == nullptr || !app_.canvas_.valid() ||
        !app_.panel_->editor.visuals().showGizmo) {
        return std::nullopt;
    }
    const ui::WorldEditor& ed = app_.panel_->editor;
    const scene::Camera& camera = app_.engine_->scene().camera;
    const ui::CanvasRect& cv = app_.canvas_;
    const float aspect = cv.width / std::max(cv.height, 1.0f);
    for (const ui::GizmoHandle want : {ui::GizmoHandle::AxisX, ui::GizmoHandle::AxisZ, ui::GizmoHandle::AxisY}) {
        for (float y = cv.y; y < cv.y + cv.height; y += 3.0f) {
            for (float x = cv.x; x < cv.x + cv.width; x += 3.0f) {
                const glm::vec2 ndc((x - cv.x) / cv.width * 2.0f - 1.0f, 1.0f - (y - cv.y) / cv.height * 2.0f);
                if (ui::pickHandle(camera, aspect, ed.visuals().gizmo, ed.gizmoMode, ndc, ui::kHandlePickRadius) == want) {
                    return std::array<float, 2>{x, y};
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<std::array<float, 2>> Driver::pickablePointOf(const std::string& name) {
    // The nearest point to the object's centre where the viewport's own pick (the identifier target a click reads)
    // answers with this object: the centre of a distribution's bounds, or of a ring, is often empty air.
    const auto centre = screenPointOf(name);
    if (!centre || app_.engine_ == nullptr || app_.engine_->composition() == nullptr || app_.renderer_ == nullptr ||
        app_.context_ == nullptr || !app_.canvas_.valid() || app_.renderWidth_ == 0 || app_.renderHeight_ == 0) {
        return std::nullopt;
    }
    const scene::Camera& camera = app_.engine_->scene().camera;
    const float aspect = static_cast<float>(app_.renderWidth_) / static_cast<float>(app_.renderHeight_);
    PickView view;
    view.size = glm::uvec2(app_.renderWidth_, app_.renderHeight_);
    view.invViewProj = glm::inverse(camera.projection(aspect) * camera.view());
    view.cameraPosition = camera.position;
    view.cameraForward = glm::normalize(camera.target - camera.position);
    const scene::Composition& comp = *app_.engine_->composition();
    const float reach = std::min(app_.canvas_.width, app_.canvas_.height) * 0.3f;
    std::vector<std::array<float, 2>> probes;
    for (int iy = -6; iy <= 6; ++iy) {
        for (int ix = -6; ix <= 6; ++ix) {
            probes.push_back({(*centre)[0] + reach * static_cast<float>(ix) / 6.0f,
                              (*centre)[1] + reach * static_cast<float>(iy) / 6.0f});
        }
    }
    std::sort(probes.begin(), probes.end(), [&](const auto& a, const auto& b) {
        return std::hypot(a[0] - (*centre)[0], a[1] - (*centre)[1]) < std::hypot(b[0] - (*centre)[0], b[1] - (*centre)[1]);
    });
    for (const auto& pt : probes) {
        const float u = (pt[0] - app_.canvas_.x) / app_.canvas_.width;
        const float v = (pt[1] - app_.canvas_.y) / app_.canvas_.height;
        if (u < 0.02f || u > 0.98f || v < 0.02f || v > 0.98f) {
            continue;
        }
        const glm::uvec2 pixel(static_cast<std::uint32_t>(u * static_cast<float>(app_.renderWidth_)),
                               static_cast<std::uint32_t>(v * static_cast<float>(app_.renderHeight_)));
        auto result = pickAt(*app_.context_, app_.renderer_->identifierTexture(), app_.renderer_->linearDepthTexture(), view,
                             pixel);
        if (!result || !result->hit) {
            continue;
        }
        const std::uint32_t index = scene::pickIndexOf(result->objectId);
        const scene::CompositionNode* node = nullptr;
        switch (scene::pickSpaceOf(result->objectId)) {
        case scene::PickSpace::Entity: node = comp.nodeForEntity(index); break;
        case scene::PickSpace::Procedural: node = comp.nodeForProcedural(index); break;
        case scene::PickSpace::Sdf: break;
        }
        if (node != nullptr && node->name == name) {
            return pt;
        }
    }
    return std::nullopt;
}

std::optional<std::array<float, 2>> Driver::screenPointOf(const std::string& name) {
    const Sphere s = nodeSphere(name);
    if (!s.ok || !app_.canvas_.valid() || app_.renderHeight_ == 0) {
        return std::nullopt;
    }
    const scene::Camera& cam = app_.engine_->scene().camera;
    const float aspect = static_cast<float>(app_.renderWidth_) / static_cast<float>(app_.renderHeight_);
    const glm::vec4 clip = cam.projection(aspect) * cam.view() * glm::vec4(s.centre[0], s.centre[1], s.centre[2], 1.0f);
    if (clip.w <= 1e-4f) {
        return std::nullopt;
    }
    const glm::vec2 ndc(clip.x / clip.w, clip.y / clip.w);
    if (std::abs(ndc.x) > 0.95f || std::abs(ndc.y) > 0.95f) {
        return std::nullopt;
    }
    return std::array<float, 2>{app_.canvas_.x + (ndc.x * 0.5f + 0.5f) * app_.canvas_.width,
                                app_.canvas_.y + (0.5f - ndc.y * 0.5f) * app_.canvas_.height};
}

std::array<float, 2> Driver::canvasCentre() const {
    return {app_.canvas_.x + app_.canvas_.width * 0.5f, app_.canvas_.y + app_.canvas_.height * 0.5f};
}

Driver::RigPose Driver::rigPose(const std::string& name) {
    RigPose out;
    if (app_.engine_ == nullptr || app_.engine_->composition() == nullptr) {
        return out;
    }
    for (const scene::CameraRig& r : app_.engine_->composition()->cameraDirection().cameras) {
        if (r.name == name) {
            out.ok = true;
            out.eye = {r.position.x, r.position.y, r.position.z};
            out.target = {r.target.x, r.target.y, r.target.z};
            out.fovDegrees = r.fovDegrees;
        }
    }
    return out;
}

std::string Driver::viewportMode() {
    // What the canvas shows, not only what was chosen: a choice the app overrules (a preview mode, an output) is the film.
    const scene::ViewportView v = app_.effectiveViewportView();
    if (v.showsFilm()) {
        return "film";
    }
    if (v.mode == scene::ViewportCamera::Editor) {
        return "editor";
    }
    if (app_.engine_ != nullptr && app_.engine_->composition() != nullptr) {
        if (const scene::CameraRig* r = app_.engine_->composition()->cameraDirection().find(v.camera)) {
            return "through:" + r->name;
        }
    }
    return "through:?";
}

float Driver::viewportFovDegrees() {
    return app_.engine_ != nullptr ? glm::degrees(app_.engine_->scene().camera.fovYRadians) : 0.0f;
}

bool Driver::setProjectParam(const std::string& path, float value) {
    if (app_.engine_ == nullptr) {
        return false;
    }
    if (auto* p = app_.engine_->params().find(path)) {
        if (auto* f = dynamic_cast<params::Parameter<float>*>(p)) {
            f->setBase(value);
            return true;
        }
        if (auto* i = dynamic_cast<params::Parameter<int>*>(p)) {
            i->setBase(static_cast<int>(value));
            return true;
        }
    }
    return false;
}

void Driver::setPlaying(bool play) {
    if (app_.engine_ != nullptr && app_.engine_->isPlaying() != play) {
        app_.engine_->togglePlay();
    }
}

long Driver::canvasPixelsChanged(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (!app_.canvas_.valid()) {
        return -1;
    }
    const auto ia = assets::loadImage(a, false);
    const auto ib = assets::loadImage(b, false);
    if (!ia || !ib || ia->width != ib->width || ia->height != ib->height || ia->width == 0) {
        return -1;
    }
    const float scale = static_cast<float>(ia->width) / std::max(windowWidth(), 1.0f);
    // Below the toolbar's line, so its own button changing look is not counted.
    const int x0 = std::max(0, static_cast<int>(app_.canvas_.x * scale));
    const int x1 = std::min(static_cast<int>(ia->width), static_cast<int>((app_.canvas_.x + app_.canvas_.width) * scale));
    const int y0 = std::max(0, static_cast<int>((app_.canvas_.y + 60.0f) * scale));
    const int y1 = std::min(static_cast<int>(ia->height),
                            static_cast<int>((app_.canvas_.y + app_.canvas_.height - 50.0f) * scale));
    long changed = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * ia->width + static_cast<std::size_t>(x)) * 4;
            int diff = 0;
            for (int c = 0; c < 3; ++c) {
                diff += std::abs(static_cast<int>(ia->data[i + static_cast<std::size_t>(c)]) -
                                 static_cast<int>(ib->data[i + static_cast<std::size_t>(c)]));
            }
            if (diff > 24) {
                ++changed;
            }
        }
    }
    return changed;
}

void Driver::setViewportMode(const std::string& mode) {
    app_.viewportView_ = mode == "film" ? scene::ViewportView{scene::ViewportCamera::Film, scene::kNoCamera}
                                        : scene::ViewportView{scene::ViewportCamera::Editor, scene::kNoCamera};
    app_.applyViewportView();
}

void Driver::projectJustOpened() { app_.resetProjectViewState(rendering::DebugViewOptions{}, false); }

Driver::SceneNote Driver::newestSceneNote() {
    SceneNote out;
    if (app_.create_ == nullptr) {
        return out;
    }
    for (const auto* n : app_.create_->model().notes().live()) {
        ++out.live;
        if (n->world) {
            out.ok = true;
            out.id = n->id;
            out.node = n->node;
            out.world = *n->world;
        }
    }
    return out;
}

std::optional<std::array<float, 2>> Driver::screenPointOfWorld(const std::array<double, 3>& world) {
    const auto p = app_.sceneProject(world);
    if (!p || !app_.canvas_.valid()) {
        return std::nullopt;
    }
    return std::array<float, 2>{app_.canvas_.x + static_cast<float>((*p)[0]) * app_.canvas_.width,
                                app_.canvas_.y + static_cast<float>((*p)[1]) * app_.canvas_.height};
}

void Driver::clearNotes() {
    if (app_.create_ == nullptr) {
        return;
    }
    if (app_.panel_ != nullptr) {
        app_.panel_->editor.cleanView = false;
    }
    std::vector<std::string> ids;
    for (const auto* n : app_.create_->model().notes().live()) {
        ids.push_back(n->id);
    }
    for (const std::string& id : ids) {
        app_.create_->model().record(app_.create_->model().notes().remove(id));
    }
}

int Driver::noteMarksDrawn() { return app_.create_ != nullptr ? app_.create_->notes().marksDrawn() : -1; }

std::string Driver::statusPlayingLine() const { return app_.playingLineShown_; }

std::string Driver::performPlayingLine() const {
    return app_.perform_ != nullptr ? app_.perform_->shownPlayingLine() : std::string();
}

void Driver::setPreviewMode(const std::string& name) {
    ui::PreviewViewMode mode = ui::PreviewViewMode::Workspace;
    if (app_.panel_ != nullptr && ui::previewViewModeFromName(name, mode)) {
        app_.panel_->preview.mode = mode;
    }
}

std::string Driver::editorTool() const {
    if (app_.panel_ == nullptr) {
        return "";
    }
    const ui::WorldEditor& e = app_.panel_->editor;
    if (e.mode == ui::EditorMode::Place) {
        return "place";
    }
    return e.gizmoMode == ui::GizmoMode::Move ? "move" : e.gizmoMode == ui::GizmoMode::Rotate ? "rotate" : "scale";
}

void Driver::setEditorTool(const std::string& tool) {
    if (app_.panel_ == nullptr) {
        return;
    }
    ui::WorldEditor& e = app_.panel_->editor;
    e.mode = tool == "place" ? ui::EditorMode::Place : ui::EditorMode::Select;
    e.gizmoMode = tool == "rotate" ? ui::GizmoMode::Rotate : tool == "scale" ? ui::GizmoMode::Scale : ui::GizmoMode::Move;
}

bool Driver::cleanViewOn() const { return app_.panel_ != nullptr && app_.panel_->editor.cleanView; }
void Driver::setCleanView(bool on) {
    if (app_.panel_ != nullptr) {
        app_.panel_->editor.cleanView = on;
    }
}

Driver::Pose Driver::viewportPose() const {
    const CameraPose p = app_.viewportPose();
    return {{p.eye.x, p.eye.y, p.eye.z}, {p.target.x, p.target.y, p.target.z}};
}

Driver::Pose Driver::drawnPose() const {
    const scene::Camera& c = app_.engine_->scene().camera;
    return {{c.position.x, c.position.y, c.position.z}, {c.target.x, c.target.y, c.target.z}};
}

std::array<std::uint32_t, 2> Driver::liveTarget() const { return {app_.finalWidth_, app_.finalHeight_}; }

bool Driver::projecting() const { return app_.projection_.active(); }

void Driver::chooseWindowedProjection() {
    auto& pj = app_.settings_.projection;
    pj.fullscreen = false;
    pj.windowWidth = 640;
    pj.windowHeight = 360;
    for (const auto& d : platform::Window::displays()) {
        if (d.primary) {
            pj.display = d.name;
        }
    }
}

std::array<std::uint32_t, 2> Driver::outputFrame() const {
    const RenderSettings& s = app_.engine_->renderSettings();
    return {s.width, s.height};
}

Driver::TransportNow Driver::transportNow() const {
    const TransportSnapshot s = app_.engine_->transport().snapshot();
    return {s.playing(), s.positionSeconds, s.durationSeconds, s.rate, s.loop.enabled};
}

void Driver::setTransportRate(double rate) { (void)app_.engine_->transport().setRate(rate); }

void Driver::setViewportPose(const Pose& pose) {
    app_.ensureFreeCamera();
    CameraPose p;
    p.eye = {pose.eye[0], pose.eye[1], pose.eye[2]};
    p.target = {pose.target[0], pose.target[1], pose.target[2]};
    app_.setViewportPose(p);
}

Driver::PictureStats Driver::pictureStats() {
    PictureStats out;
    if (app_.context_ == nullptr || !app_.finalTexture_ || app_.finalWidth_ == 0) {
        return out;
    }
    auto image = gpu::readTexture8(*app_.context_, app_.finalTexture_, app_.finalWidth_, app_.finalHeight_, true);
    if (!image) {
        return out;
    }
    std::uint64_t h = 1469598103934665603ull;
    double sum = 0.0;
    const std::size_t n = static_cast<std::size_t>(image->width) * image->height;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t* px = image->rgba.data() + i * 4;
        sum += (px[0] + px[1] + px[2]) / (3.0 * 255.0);
        if (i % 7 == 0) {
            h = (h ^ px[0] ^ (static_cast<std::uint64_t>(px[1]) << 8) ^ (static_cast<std::uint64_t>(px[2]) << 16)) *
                1099511628211ull;
        }
    }
    out.ok = true;
    out.mean = n > 0 ? sum / static_cast<double>(n) : 0.0;
    out.hash = h;
    out.width = image->width;
    out.height = image->height;
    return out;
}

StepResult Driver::typeText(const std::string& text) {
    if (phase_ == 0) {
        Input t;
        t.kind = Input::Kind::Text;
        t.text = text;
        pushFrame({t});
        pushFrame({});
        phase_ = 1;
        return StepResult::running("typing");
    }
    return gesture("typing");
}

StepResult Driver::type(const Query& q, const std::string& text, bool replace) {
    // Click into the field (phases 0..2), select what is there (Cmd+A) and delete it when replacing, type, then Enter
    // is the test's to press.
    if (phase_ < 3) {
        StepResult r = click(q);
        if (r.state != StepState::Done) {
            return r;
        }
        phase_ = 3;
    }
    if (phase_ == 3) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        const bool typing = g != nullptr && g->ActiveId != 0 && ImGui::GetIO().WantTextInput;
        if (!typing) {
            return StepResult::fail(fmt::format("clicking \"{}\" did not start text entry", q.label));
        }
        if (replace) {
            Input a;
            a.kind = Input::Kind::Key;
            a.key = static_cast<int>(SDLK_A);
            a.mods = SDL_KMOD_LGUI;
            Input au = a;
            au.down = false;
            Input gu;
            gu.kind = Input::Kind::Key;
            gu.key = static_cast<int>(SDLK_LGUI);
            gu.down = false;
            Input bs;
            bs.kind = Input::Kind::Key;
            bs.key = static_cast<int>(SDLK_BACKSPACE);
            Input bsu = bs;
            bsu.down = false;
            pushFrame({a});
            pushFrame({au, gu});
            pushFrame({bs});
            pushFrame({bsu});
        }
        if (!text.empty()) {
            Input t;
            t.kind = Input::Kind::Text;
            t.text = text;
            pushFrame({t});
        }
        pushFrame({});
        phase_ = 4;
        return StepResult::running("typing");
    }
    return gesture("typing");
}

StepResult Driver::wait(int frames) {
    if (phase_ == 0) {
        for (int i = 0; i < frames; ++i) {
            pushFrame({});
        }
        phase_ = 1;
        return StepResult::running("waiting");
    }
    return gesture("waiting");
}

StepResult Driver::resizeWindow(int w, int h) {
    if (phase_ == 0) {
        SDL_SetWindowSize(app_.window_->handle(), w, h);
        for (int i = 0; i < 6; ++i) {
            pushFrame({}); // the resize event, the swapchain, then the docks relayout
        }
        phase_ = 1;
        return StepResult::running("resizing");
    }
    if (!queue_.empty()) {
        return StepResult::running("resizing");
    }
    const float tw = static_cast<float>(w);
    if (std::abs(windowWidth() - tw) > 2.0f) {
        return StepResult::running(fmt::format("waiting for the window to be {} wide (it is {:.0f})", w, windowWidth()));
    }
    return StepResult::done();
}

StepResult Driver::seq(const std::vector<StepFn>& parts) {
    const int index = phase_ / 1000;
    if (index >= static_cast<int>(parts.size())) {
        return StepResult::done();
    }
    phase_ = phase_ % 1000;
    StepResult r = parts[static_cast<std::size_t>(index)](*this);
    if (r.state == StepState::Done) {
        phase_ = (index + 1) * 1000;
        return index + 1 >= static_cast<int>(parts.size()) ? r : StepResult::running(r.message);
    }
    phase_ = index * 1000 + std::min(phase_, 999);
    return r;
}

// ---- the run -------------------------------------------------------------------------------------------------------

void Driver::step() {
    ++frames_;
    const auto frameAt = std::chrono::steady_clock::now();
    if (lastFrameAt_ != std::chrono::steady_clock::time_point{}) {
        const double frameMs = std::chrono::duration<double, std::milli>(frameAt - lastFrameAt_).count();
        worstFrameMs_ = std::max(worstFrameMs_, frameMs);
        stepWorstFrameMs_ = std::max(stepWorstFrameMs_, frameMs); // every frame, not only those that call a step (ADR-3356)
        ++timedFrames_;
        longFrames_ += frameMs > 100.0 / 3.0 ? 1 : 0;
    }
    lastFrameAt_ = frameAt;
    if (!started_) {
        started_ = true;
        runBegan_ = std::chrono::steady_clock::now();
        ui::e2e::ItemRegistry::get().enable(true);
        app_.imgui_->afterBackendFrame = [this] { afterBackendFrame(); };
        app_.window_->scriptedDialog = [this](const char* what) -> std::string {
            ++dialogsAsked_;
            if (dialogAnswers_.empty()) {
                log::warn("studio-e2e: an OS {} dialog was asked for with no answer ready: cancelled", what);
                return {};
            }
            std::string a = dialogAnswers_.front();
            dialogAnswers_.pop_front();
            log::info("studio-e2e: the OS {} dialog answers '{}'", what, a);
            return a;
        };
        // The pointer starts outside every window, so nothing is hovered by accident.
        pointerX_ = kNoPointer;
        pointerY_ = kNoPointer;
        pointerSet_ = true;
        warmup_ = kWarmupFrames;
        SDL_GetWindowSize(app_.window_->handle(), &homeW_, &homeH_);
        return;
    }
    if (done_) {
        return;
    }
    // AVGEN_E2E_TRACE: one line a frame of ImGui's focus, popup and input state, for finding why a gesture did nothing.
    if (std::getenv("AVGEN_E2E_TRACE") != nullptr) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        log::info("e2e-trace f{} active={:08x} nav={} popups={} escDown={} escOwner={:08x} wantText={} hoveredWin={} hoveredId={:08x} mouse=({:.0f},{:.0f}) q={}",
                  ImGui::GetFrameCount(), g->ActiveId, g->NavWindow ? g->NavWindow->Name : "-", g->OpenPopupStack.Size,
                  ImGui::IsKeyDown(ImGuiKey_Escape), ImGui::GetKeyOwner(ImGuiKey_Escape), ImGui::GetIO().WantTextInput,
                  g->HoveredWindow ? g->HoveredWindow->Name : "-", g->HoveredId, ImGui::GetIO().MousePos.x,
                  ImGui::GetIO().MousePos.y, g->InputEventsQueue.Size);
    }
    // Input first: one frame's worth per frame.
    if (!queue_.empty()) {
        std::vector<Input> frame = std::move(queue_.front());
        queue_.pop_front();
        for (const Input& in : frame) {
            feed(in);
        }
        ++stepFrames_;
        return;
    }
    if (warmup_ > 0) {
        --warmup_;
        return;
    }
    {
        std::lock_guard lock(logTap_->mutex);
        for (std::string& l : logTap_->lines) {
            testLog_.push_back(std::move(l));
        }
        logTap_->lines.clear();
    }
    if (!captures_.empty()) {
        return; // the host writes one capture a frame; the next step sees the state they photographed
    }
    if (settle_ > 0) {
        // Close what a failed test left open, as a person would: Escape, then look again.
        if (!openPopups().empty() && settleEscapes_ > 0) {
            --settleEscapes_;
            Input esc;
            esc.kind = Input::Kind::Key;
            esc.key = static_cast<int>(SDLK_ESCAPE);
            Input escUp = esc;
            escUp.down = false;
            pushFrame({esc});
            pushFrame({escUp});
            pushFrame({});
            settle_ = kSettleFrames;
            return;
        }
        // Settings is a window, not a popup, so Escape leaves it: over the workspace it would fail every test after this one.
        if (closeSettings_) {
            closeSettings_ = false;
            app_.shell_.closeSettings();
            settle_ = kSettleFrames;
            return;
        }
        --settle_;
        return;
    }
    if (cleaningUp_) {
        runCleanup();
        return;
    }
    if (test_ >= tests_.size()) {
        writeReport();
        done_ = true;
        return;
    }
    if (!testStarted_) {
        testStarted_ = true;
        startTest();
    }
    runStep();
}

void Driver::startTest() {
    const TestDef& t = tests_[test_];
    testBegan_ = std::chrono::steady_clock::now();
    stepBegan_ = testBegan_;
    testLog_.clear();
    testCaptures_.clear();
    vars.clear();
    stepFrames_ = 0;
    log::info("studio-e2e: --- {} ({})", t.id, t.title);
    if (!t.screen.empty()) {
        report_.screens.push_back(t.screen);
    }
}

void Driver::runStep() {
    const TestDef& t = tests_[test_];
    if (step_ >= t.steps.size()) {
        // Every step done: nothing may be left open that the test did not mean to leave.
        const std::vector<std::string> popups = openPopups();
        if (!t.keepPopups && !popups.empty()) {
            std::string list;
            for (const std::string& p : popups) {
                list += (list.empty() ? "" : ", ") + p;
            }
            finishTest(Verdict::Fail, "the test ended with popup(s) still open: " + list);
            return;
        }
        finishTest(Verdict::Pass, {});
        return;
    }
    const Step& s = t.steps[step_];
    const auto frameAt = std::chrono::steady_clock::now();
    if (phase_ == 0 && stepFrames_ == 0) {
        stepBegan_ = frameAt;
        stepWorstFrameMs_ = 0.0;
        testSteps_.push_back(s.name);
    }
    ++stepFrames_;
    // A step that throws (a check reading a field that is not there yet) fails its own test; it does not end Studio and hide
    // the tests behind it.
    StepResult r = StepResult::done();
    try {
        r = s.fn(*this);
    } catch (const std::exception& e) {
        r = StepResult::fail(fmt::format("the step threw: {}", e.what()));
    } catch (...) {
        r = StepResult::fail("the step threw something that is not an exception");
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - stepBegan_).count();
    if (r.state == StepState::Running) {
        stepWhy_ = r.message;
        if (seconds > s.timeout) {
            queue_.clear();
            finishTest(Verdict::Fail, fmt::format("timed out after {:.0f} s: {}", s.timeout,
                                                  stepWhy_.empty() ? std::string("still running") : stepWhy_));
        }
        return;
    }
    if (r.state == StepState::Failed) {
        queue_.clear();
        finishTest(Verdict::Fail, r.message);
        return;
    }
    if (r.state == StepState::Skipped) {
        queue_.clear();
        finishTest(Verdict::Skip, r.message);
        return;
    }
    if (s.budgetMs > 0.0) {
        timing(s.name, seconds * 1000.0, stepFrames_, s.budgetMs, stepFrames_ > 1 ? stepWorstFrameMs_ : -1.0);
    }
    if (!r.message.empty()) {
        testSteps_.back() += " -> " + r.message;
    }
    ++step_;
    phase_ = 0;
    stepFrames_ = 0;
    stepWhy_.clear();
}

void Driver::finishTest(Verdict v, const std::string& detail) {
    const TestDef& t = tests_[test_];
    ui::e2e::TestResult r;
    r.id = t.id;
    r.category = t.category;
    r.title = t.title;
    r.screen = t.screen;
    r.component = t.component;
    r.expected = t.expected;
    r.detail = detail;
    r.steps = testSteps_;
    r.expectedFailure = t.knownDefect;
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - testBegan_).count();
    if (v == Verdict::Fail) {
        r.failedStep = step_ < t.steps.size() ? t.steps[step_].name : std::string("(after the last step)");
        // Evidence: the state at the failure, photographed on the next frame.
        capture("FAIL-" + t.id);
        closeSettings_ = true;
    }
    if (!t.knownDefect.empty()) {
        if (v == Verdict::Fail) {
            v = Verdict::ExpectedFail;
        } else if (v == Verdict::Pass) {
            v = Verdict::UnexpectedPass;
            r.detail = "passed, but it is marked as a known defect fixed on " + t.knownDefect +
                       ": take the mark off now that the fix is in";
        }
    }
    r.verdict = v;
    r.captures = testCaptures_;
    for (const std::string& l : testLog_) {
        // The suite's own lines are its bookkeeping, not the application's errors.
        if (l.find("studio-e2e:") == std::string::npos) {
            r.logErrors.push_back(l);
        }
    }
    const bool bad = v == Verdict::Fail || v == Verdict::UnexpectedPass;
    failures_ += bad ? 1 : 0;
    (bad ? log::error("studio-e2e: {} {}: {}", ui::e2e::verdictName(v), t.id, r.detail)
         : log::info("studio-e2e: {} {}{}{}", ui::e2e::verdictName(v), t.id, r.detail.empty() ? "" : ": ", r.detail));
    report_.results.push_back(std::move(r));
    queue_.clear(); // a failed step's unfinished gesture; the settling below is queued after it is dropped
    settleBetweenTests();
    if (!t.cleanup.empty()) {
        cleaningUp_ = true;
        cleanupStep_ = 0;
        phase_ = 0;
        stepFrames_ = 0;
        stepBegan_ = std::chrono::steady_clock::now();
        return;
    }
    nextTest();
}

void Driver::runCleanup() {
    const TestDef& t = tests_[test_];
    if (cleanupStep_ >= t.cleanup.size()) {
        cleaningUp_ = false;
        settleBetweenTests();
        nextTest();
        return;
    }
    const Step& s = t.cleanup[cleanupStep_];
    ++stepFrames_;
    // A step that throws (a check reading a field that is not there yet) fails its own test; it does not end Studio and hide
    // the tests behind it.
    StepResult r = StepResult::done();
    try {
        r = s.fn(*this);
    } catch (const std::exception& e) {
        r = StepResult::fail(fmt::format("the step threw: {}", e.what()));
    } catch (...) {
        r = StepResult::fail("the step threw something that is not an exception");
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - stepBegan_).count();
    if (r.state == StepState::Running && seconds <= s.timeout) {
        return;
    }
    if (r.state != StepState::Done) {
        queue_.clear();
        log::warn("studio-e2e: cleanup \"{}\" of {} did not finish: {}", s.name, t.id,
                  r.message.empty() ? std::string("timed out") : r.message);
    }
    ++cleanupStep_;
    phase_ = 0;
    stepFrames_ = 0;
    stepBegan_ = std::chrono::steady_clock::now();
}

void Driver::nextTest() {
    testStarted_ = false;
    ++test_;
    step_ = 0;
    phase_ = 0;
    stepFrames_ = 0;
    testSteps_.clear();
}

void Driver::settleBetweenTests() {
    // Let go of everything, close what a failed test left open (Escape, as a person would), and park the pointer.
    Input up;
    up.kind = Input::Kind::Up;
    pushFrame({up});
    settleEscapes_ = 6; // Escape, one at a time, while anything is still open (step())
    // A test that resized the window leaves it at the size the run began with, whether it passed or not.
    int w = 0;
    int h = 0;
    SDL_GetWindowSize(app_.window_->handle(), &w, &h);
    if (homeW_ > 0 && (w != homeW_ || h != homeH_)) {
        SDL_SetWindowSize(app_.window_->handle(), homeW_, homeH_);
        for (int i = 0; i < 8; ++i) {
            pushFrame({});
        }
    }
    Input park;
    park.kind = Input::Kind::Move;
    park.x = kNoPointer;
    park.y = kNoPointer;
    pushFrame({park});
    settle_ = kSettleFrames;
}

void Driver::writeReport() {
    // Visual comparison against the local baselines (never committed; never overwritten unless accepted).
    if (visual_ || acceptBaselines_) {
        for (ui::e2e::TestResult& r : report_.results) {
            for (const std::string& c : r.captures) {
                if (c.find("FAIL-") != std::string::npos) {
                    continue;
                }
                const fs::path shot = outDir_ / c;
                const fs::path base = baselines_ / fs::path(c).filename();
                std::error_code ec;
                if (!fs::exists(shot, ec)) {
                    continue;
                }
                if (acceptBaselines_) {
                    fs::create_directories(baselines_, ec);
                    fs::copy_file(shot, base, fs::copy_options::overwrite_existing, ec);
                    continue;
                }
                if (!fs::exists(base, ec)) {
                    r.detail += (r.detail.empty() ? "" : "; ") + fmt::format("no baseline for {} (run visual --accept)", c);
                    continue;
                }
                auto a = assets::loadImage(base, false);
                auto b = assets::loadImage(shot, false);
                if (!a || !b) {
                    continue;
                }
                std::vector<std::uint8_t> heat;
                const ui::e2e::ImageDiff d = ui::e2e::compareImages(
                    static_cast<int>(a->width), static_cast<int>(a->height), a->data.data(), static_cast<int>(b->width),
                    static_cast<int>(b->height), b->data.data(), ui::e2e::VisualTolerance{}.channel, &heat);
                if (!ui::e2e::withinTolerance(d, ui::e2e::VisualTolerance{})) {
                    const fs::path diff = outDir_ / "captures" / ("DIFF-" + fs::path(c).filename().string());
                    if (d.sizeMatches) {
                        (void)assets::writePng(diff, b->width, b->height, heat);
                    }
                    if (r.verdict == Verdict::Pass) {
                        r.verdict = Verdict::Fail;
                        ++failures_;
                    }
                    r.detail += (r.detail.empty() ? "" : "; ") +
                                (d.sizeMatches ? fmt::format("{} differs from its baseline: {:.2f}% of pixels (diff: "
                                                             "captures/{})",
                                                             c, d.fraction() * 100.0, diff.filename().string())
                                               : fmt::format("{} is {}x{}, its baseline {}x{}", c, b->width, b->height,
                                                             a->width, a->height));
                }
            }
        }
    }
    std::ofstream(outDir_ / "report.md") << ui::e2e::reportMarkdown(report_);
    std::ofstream(outDir_ / "report.json") << ui::e2e::reportJson(report_);
    log::info("studio-e2e: {} test(s): {} pass, {} fail, {} expected fail, {} unexpected pass, {} skip; report {}",
              report_.results.size(), report_.count(Verdict::Pass), report_.count(Verdict::Fail),
              report_.count(Verdict::ExpectedFail), report_.count(Verdict::UnexpectedPass), report_.count(Verdict::Skip),
              (outDir_ / "report.md").string());
    failures_ = report_.failures();
}

// ---- the commands that need no Studio --------------------------------------------------------------------------------

int runListCommand() {
    for (const TestDef& t : allTests()) {
        std::string tags;
        for (const std::string& tag : t.tags) {
            tags += (tags.empty() ? "" : ",") + tag;
        }
        std::printf("%-48s %-10s %-22s %s%s\n", t.id.c_str(), t.category.c_str(), tags.c_str(), t.title.c_str(),
                    t.knownDefect.empty() ? "" : fmt::format("  [known defect: {}]", t.knownDefect).c_str());
    }
    return 0;
}

bool inGroup(const TestDef& t, const std::string& group) {
    return group.empty() || group == (t.handed ? "handed" : t.home ? "home" : "project");
}

int runCountCommand(const std::string& filter, const std::string& group) {
    int n = 0;
    for (const TestDef& t : allTests()) {
        n += ui::e2e::filterSelects(filter, {t.id, t.category, t.tags}) && inGroup(t, group) ? 1 : 0;
    }
    // An unknown term is reported by the Home process, so it must run.
    std::vector<ui::e2e::TestTags> tags;
    for (const TestDef& t : allTests()) {
        tags.push_back({t.id, t.category, t.tags});
    }
    if (group == "home" && !ui::e2e::unknownTerms(filter, tags).empty()) {
        ++n;
    }
    std::printf("%d\n", n);
    return 0;
}

int runMergeCommand(const fs::path& dir) {
    std::vector<ui::e2e::Report> parts;
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.path().filename() == "report.json" && e.path().parent_path() != dir) {
            files.push_back(e.path());
        }
    }
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) {
        std::ifstream in(f);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (auto r = ui::e2e::reportFromJson(text)) {
            // Captures are relative to each part's folder; the merged report is one level up.
            const std::string sub = fs::relative(f.parent_path(), dir, ec).string();
            for (ui::e2e::TestResult& t : r->results) {
                for (std::string& c : t.captures) {
                    c = sub + "/" + c;
                }
            }
            parts.push_back(std::move(*r));
        } else {
            std::fprintf(stderr, "studio-e2e: %s is not a report\n", f.string().c_str());
        }
    }
    const ui::e2e::Report merged = ui::e2e::mergeReports(parts);
    std::ofstream(dir / "report.md") << ui::e2e::reportMarkdown(merged);
    std::ofstream(dir / "report.json") << ui::e2e::reportJson(merged);
    std::printf("studio-e2e: %zu test(s): %d pass, %d FAIL, %d expected fail (known defects), %d UNEXPECTED PASS, %d "
                "skip, %d NOT RUN\nstudio-e2e: report %s\n",
                merged.results.size(), merged.count(ui::e2e::Verdict::Pass), merged.count(ui::e2e::Verdict::Fail),
                merged.count(ui::e2e::Verdict::ExpectedFail), merged.count(ui::e2e::Verdict::UnexpectedPass),
                merged.count(ui::e2e::Verdict::Skip), merged.count(ui::e2e::Verdict::NotRun),
                (dir / "report.md").string().c_str());
    return merged.failures() == 0 && !parts.empty() ? 0 : 8;
}

} // namespace avgen::app::e2e
