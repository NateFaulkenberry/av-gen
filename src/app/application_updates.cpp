// Application's side of background updates (ADR-3417): the facts, the notices and the menu. The rules are in updates/updates.cpp.

#include "app/application.hpp"

#include "api/version.hpp"
#include "app/updates/going_back.hpp"
#include "core/log.hpp"
#include "ui/control_panel.hpp"
#include "ui/shell/command_table.hpp"

#include <SDL3/SDL.h>

#include <chrono>
#include <filesystem>

namespace avgen::app {

namespace {

constexpr const char* kInstallPage = "https://github.com/NateFaulkenberry/av-gen/blob/main/docs/install.md";
constexpr double kLookForOthersEvery = 10.0; // seconds: it walks every process of this Mac

double secondsNow() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

} // namespace

void Application::initUpdates() {
    namespace cmd = ui::shell::cmd;
    // A copy that a script drives, or that has no settings of its own, neither asks GitHub nor changes itself.
    const bool scripted = settingsPath_.empty() || options_.frames >= 0 || !options_.uiScript.empty() || options_.captureUi ||
                          !options_.uiAb.empty() || options_.liveProfile.enabled || options_.headless;
    appFolder_ = updates::appFolderOf(executablePath_.string());
    std::unique_ptr<updates::Installer> installer;
    if (!appFolder_.empty() && !scripted) {
        installer = updates::makeInstaller(appFolder_);
    }
    const updates::Place place =
        updates::findPlace(api::version().engine, appFolder_, installer != nullptr, updates::publicUpdateKey());
    updates::Memory& memory = settings_.studio.updates;
    if (!scripted) {
        reopen_ = std::exchange(memory.reopen, {});
        const bool ours = std::exchange(memory.reopenFor, {}) == api::version().engine;
        if (!reopen_.empty()) {
            saveSettings(); // before it is opened: a project that crashes AV Gen is not opened a second time
        }
        if (!ours) {
            reopen_.clear();
        }
        startCounts_ = updates::readyBuilt() && !appFolder_.empty();
    }
    const std::string heldBack = updates::heldBack(updates::keptFolder());
    updates_ = std::make_unique<updates::Updates>(
        api::version().engine, place, std::move(installer), memory,
        [this, heldBack] {
            updates::World w;
            w.now = secondsNow();
            w.heldBack = heldBack;
            w.live = (host_ != nullptr ? host_->local().showState() : currentShowState()).active ||
                     (store_ != nullptr && store_->show.performanceMode);
            w.rendering = host_ != nullptr && host_->hasJobs();
            const std::shared_ptr<ai::AgentTask> task = ai_ != nullptr ? ai_->currentTask() : nullptr;
            w.assistant = task != nullptr && !task->finished();
            if (!w.live && (othersLookedAt_ > w.now || w.now - othersLookedAt_ >= kLookForOthersEvery)) {
                othersOpen_ = updates::otherCopiesRun(appFolder_);
                othersLookedAt_ = w.now;
            }
            w.othersOpen = othersOpen_;
            std::error_code ec;
            const std::filesystem::space_info room = std::filesystem::space(appFolder_, ec);
            w.freeBytes = ec ? 0 : room.available;
            return w;
        },
        [this](const updates::Notice& n) {
            store_->notify({.title = n.title, .body = n.body, .source = "AV Gen", .actionCommand = n.command, .secondCommand = n.secondCommand},
                           std::chrono::steady_clock::now());
        },
        [this] { saveSettings(); }, [this] { quitting_ = true; });
    updates_->beforeReplacing = [this] {
        if (auto r = updates::keepApp(appFolder_, updates::keptFolder()); !r) {
            log::warn("updates: this version could not be kept for going back: {}", r.error().message);
        }
    };

    const auto shownWhen = [](std::function<bool()> yes) {
        return [yes = std::move(yes)] {
            return yes() ? ui::session::Gate::ok() : ui::session::Gate{ui::session::GateState::Hidden, "There is no newer version ready", {}};
        };
    };
    commands_.rebind(cmd::kCheckForUpdates, [this] {
        othersLookedAt_ = 0.0;
        updates_->checkNow();
    });
    commands_.rebind(cmd::kUpdateRestart, [this] { restartToUpdate(); },
                     shownWhen([this] { return updates_ != nullptr && updates_->state() == updates::Updates::State::Ready; }));
    commands_.rebind(cmd::kUpdateFetch, [this] { updates_->fetch(); }, shownWhen([this] { return updates_ != nullptr && updates_->offers(); }));
    commands_.rebind(cmd::kUpdatePage, [] { (void)SDL_OpenURL(kInstallPage); }, [] { return ui::session::Gate::ok(); });
    if (panel_ != nullptr) {
        panel_->settings.updateStatus = [this] { return updates_ != nullptr ? updates_->status() : std::string(); };
        panel_->settings.updatesPossible = [this] {
            return updates_ != nullptr && (updates_->place() == updates::Place::Ready || updates_->place() == updates::Place::NotAllowed);
        };
        panel_->settings.onAutomaticUpdates = [this](bool on) { updates_->setAutomatic(on); };
        panel_->settings.onCheckForUpdates = [this] { (void)commands_.invoke(ui::shell::cmd::kCheckForUpdates, shellHost().gates); };
    }
}

void Application::serviceUpdates() {
    if (updates_ == nullptr) {
        return;
    }
    if (!reopen_.empty() && projectUi_ != nullptr) {
        const std::filesystem::path project = std::exchange(reopen_, {});
        if (!options_.project && engine_->projectPath().empty()) {
            (void)projectUi_->openRecent(project);
        }
    }
    // Every frame, not every second: from its first frame on, a crash in a show has to bring back the same version.
    const bool live = (host_ != nullptr ? host_->local().showState() : currentShowState()).active ||
                      (store_ != nullptr && store_->show.performanceMode);
    if (live && !updatesHeldForShow_) {
        updates_->showBegins();
    }
    updatesHeldForShow_ = live;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now >= nextUpdateTick_) {
        if (startCounts_ && nextUpdateTick_ > 0.0 && (startedAt_ += 1.0) >= updates::kStartedAfter) {
            startCounts_ = false;
            updates::startedWell(updates::keptFolder());
        }
        nextUpdateTick_ = now + 1.0;
        updates_->tick();
    }
}

void Application::restartToUpdate() {
    othersLookedAt_ = 0.0;
    if (!updates_->mayRestart()) {
        return;
    }
    requestClose(ui::CloseIntent::Quit, [this] {
        othersLookedAt_ = 0.0;
        (void)updates_->restart(engine_->projectPath().string());
    });
}

} // namespace avgen::app
