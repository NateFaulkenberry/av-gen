#include "app/updates/updates.hpp"

#include "core/log.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/whats_new.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <utility>

namespace avgen::app::updates {

namespace cmd = ui::shell::cmd;

Updates::Updates(std::string version, Place place, std::unique_ptr<Installer> installer, Memory& memory, std::function<World()> world,
                 std::function<void(const Notice&)> tell, std::function<void()> remember, std::function<void()> quit)
    : version_(std::move(version)), place_(place), installer_(std::move(installer)), memory_(memory), world_(std::move(world)),
      say_(std::move(tell)), remember_(std::move(remember)), quit_(std::move(quit)) {
    if (installer_ == nullptr) {
        if (place_ == Place::Ready) {
            place_ = Place::BuiltHere;
        }
        return;
    }
    installer_->events.found = [this](const Found& f) { return found(f); };
    installer_->events.ready = [this](const Found& f) { prepared(f); };
    installer_->events.failed = [this](Trouble t, const std::string& why) { failed(t, why); };
    installer_->events.none = [this] {
        if (state_ != State::Checking) {
            return;
        }
        state_ = State::Idle;
        memory_.lastCheck = static_cast<std::int64_t>(world_().now);
        remember_();
        if (std::exchange(asked_, false)) {
            say({.title = "AV Gen is up to date", .body = version_ + " is the newest version.", .command = {}, .secondCommand = {}, .asked = true});
        }
    };
    installer_->events.quitNow = [this] {
        if (state_ == State::Restarting) {
            quit_();
        }
    };
}

void Updates::start(bool asked) {
    state_ = State::Checking;
    asked_ = asked;
    again_ = false;
    installer_->check();
}

void Updates::drop() {
    if (state_ == State::Idle) {
        return;
    }
    state_ = State::Idle;
    asked_ = false;
    ready_ = {};
    again_ = true;
    droppedAt_ = world_().now;
    installer_->drop();
}

void Updates::tick() {
    if (installer_ == nullptr) {
        return;
    }
    const World w = world_();
    if (started_ < 0.0) {
        started_ = w.now;
    }
    // A clock that was set back must not stop the checks for years.
    if (static_cast<double>(memory_.lastCheck) > w.now) {
        memory_.lastCheck = 0;
    }
    started_ = std::min(started_, w.now);
    busyUntil_ = std::min(busyUntil_, w.now + kQuietAfterBusy);
    retryAt_ = std::min(retryAt_, w.now + kAfterTrouble);
    if (w.live || w.rendering || w.othersOpen) {
        busyUntil_ = w.now + kQuietAfterBusy;
    }
    if (droppedAt_ >= 0.0 && w.now - droppedAt_ >= kDisarmAfter) {
        droppedAt_ = -1.0;
        if (installer_->armed()) {
            log::warn("updates: the prepared update did not go away by itself; its installer is stopped");
            installer_->disarm();
        }
    }
    switch (state_) {
    case State::Restarting:
        if (w.now - restartAt_ > kRestartPatience) {
            memory_.reopen.clear();
            remember_();
            drop();
            retryAt_ = w.now + kAfterTrouble;
            say({.title = "The update could not start", .body = "AV Gen stays as it is and tries again later.", .command = {}, .secondCommand = {}, .asked = true});
        }
        return;
    case State::Checking:
    case State::Ready:
        if (w.live || w.othersOpen) {
            drop();
        }
        return;
    case State::Idle: break;
    }
    const bool due = again_ || w.now - static_cast<double>(memory_.lastCheck) >= kBetweenChecks;
    if (place_ == Place::Move && memory_.automatic && memory_.noticed != "move" && w.now - started_ >= kFirstCheckAfter && !w.live) {
        memory_.noticed = "move";
        remember_();
        say({.title = "AV Gen cannot update itself here", .body = status(), .command = {}, .secondCommand = {}});
    }
    if (place_ != Place::Ready && place_ != Place::NotAllowed) {
        return;
    }
    if (memory_.automatic && due && w.now >= busyUntil_ && w.now >= retryAt_ && w.now - started_ >= kFirstCheckAfter) {
        start(false);
    }
}

void Updates::showBegins() {
    drop();
    // Not left to the next tick: from here on a crash must bring back the same version.
    if (installer_ != nullptr && installer_->armed()) {
        installer_->disarm();
    }
}

void Updates::checkNow() {
    if (installer_ == nullptr || (place_ != Place::Ready && place_ != Place::NotAllowed)) {
        say({.title = "AV Gen does not update itself here", .body = status(), .command = {}, .secondCommand = {}, .asked = true});
        return;
    }
    switch (state_) {
    case State::Checking: asked_ = true; return;
    case State::Restarting: return;
    case State::Ready:
        memory_.noticed.clear();
        asked_ = true;
        prepared(ready_);
        return;
    case State::Idle: break;
    }
    const World w = world_();
    if (w.live || w.rendering || w.othersOpen) {
        say({.title = "Not now",
             .body = w.othersOpen ? "Another copy of AV Gen is open. Quit it first." : "AV Gen looks for updates after the show or the render.",
             .command = {}, .secondCommand = {}, .asked = true});
        return;
    }
    start(true);
}

void Updates::fetch() {
    if (offered_.empty() || state_ != State::Idle) {
        return;
    }
    wanted_ = offered_;
    checkNow();
}

void Updates::setAutomatic(bool on) {
    memory_.automatic = on;
    remember_();
    if (!on && !asked_ && wanted_.empty() && state_ != State::Restarting) {
        drop();
        again_ = false;
    }
}

bool Updates::found(const Found& f) {
    if (state_ != State::Checking) {
        return false;
    }
    const World w = world_();
    const auto leave = [&] {
        state_ = State::Idle;
        asked_ = false;
        memory_.lastCheck = static_cast<std::int64_t>(w.now);
        remember_();
        return false;
    };
    if (ui::shell::compareVersions(version_, f.version) != -1) {
        installer_->events.none(); // never backwards, whatever the feed says
        return false;
    }
    if (!w.heldBack.empty() && ui::shell::compareVersions(w.heldBack, f.version) != -1) {
        if (asked_) {
            say({.title = f.version + " is the newest", .body = "You went back from it, so it is not installed. The next version will be.",
                 .command = {}, .secondCommand = {}, .asked = true});
        }
        return leave();
    }
    if (place_ == Place::NotAllowed) {
        if (asked_ || memory_.noticed != f.version) {
            memory_.noticed = f.version;
            say({.title = f.version + " is out", .body = "An administrator of this Mac can install it, with AV Gen Installer.",
                 .command = cmd::kUpdatePage, .secondCommand = {}, .asked = asked_});
        }
        return leave();
    }
    if (!memory_.automatic && wanted_ != f.version) {
        offered_ = f.version;
        say({.title = f.version + " is out", .body = fmt::format("The download is {} MB.", (f.bytes + 500'000) / 1'000'000),
             .command = cmd::kUpdateFetch, .secondCommand = {}, .asked = true});
        return leave();
    }
    if (w.freeBytes < kRoom) {
        log::warn("updates: {} is out, but less than 1 GB is free", f.version);
        if (asked_) {
            say({.title = "Not enough room for the update", .body = "It needs 1 GB of free space.", .command = {}, .secondCommand = {}, .asked = true});
        }
        return leave();
    }
    if (asked_) {
        say({.title = "Downloading " + f.version, .body = "You can go on working.", .command = {}, .secondCommand = {}, .asked = true});
    }
    log::info("updates: {} is out; downloading", f.version);
    return true;
}

void Updates::prepared(const Found& f) {
    if (state_ != State::Checking && state_ != State::Ready) {
        installer_->drop();
        return;
    }
    const World w = world_();
    const bool fresh = state_ == State::Checking;
    // One that an earlier run prepared arrives here without found(): this app may have been replaced by hand since.
    if (ui::shell::compareVersions(version_, f.version) != -1 ||
        (!w.heldBack.empty() && ui::shell::compareVersions(w.heldBack, f.version) != -1)) {
        drop();
        again_ = false;
        memory_.lastCheck = static_cast<std::int64_t>(w.now);
        remember_();
        return;
    }
    if (fresh) {
        memory_.lastCheck = static_cast<std::int64_t>(w.now);
        log::info("updates: {} is ready", f.version);
    }
    state_ = State::Ready;
    if (&f != &ready_) {
        ready_ = f;
    }
    wanted_.clear();
    if (w.live || w.othersOpen) {
        drop();
        return;
    }
    if (fresh && beforeReplacing) {
        beforeReplacing();
    }
    if (std::exchange(asked_, false) || memory_.noticed != ready_.version) {
        memory_.noticed = ready_.version;
        say({.title = "AV Gen " + ready_.version + " is ready", .body = "It installs when you quit.", .command = cmd::kWhatsNew,
             .secondCommand = cmd::kUpdateRestart});
    }
    remember_();
}

void Updates::failed(Trouble t, const std::string& why) {
    log::warn("updates: {}", why);
    const bool asked = std::exchange(asked_, false);
    const bool restarting = state_ == State::Restarting;
    if (state_ == State::Idle) {
        return; // the end of something that was dropped
    }
    const World w = world_();
    state_ = State::Idle;
    ready_ = {};
    wanted_.clear();
    again_ = true;
    retryAt_ = w.now + kAfterTrouble;
    if (t == Trouble::NotGenuine) { // the same download would fail again
        again_ = false;
        memory_.lastCheck = static_cast<std::int64_t>(w.now);
    }
    if (restarting) {
        memory_.reopen.clear();
    }
    remember_();
    if (asked || restarting) {
        const char* body = t == Trouble::Unreachable  ? "GitHub could not be reached. AV Gen stays as it is."
                           : t == Trouble::NotGenuine ? "The download did not pass its check and was thrown away. AV Gen stays as it is."
                                                      : "It did not work this time. AV Gen stays as it is.";
        say({.title = "No update", .body = body, .command = {}, .secondCommand = {}, .asked = true});
    }
}

bool Updates::mayRestart() {
    if (state_ != State::Ready) {
        return false;
    }
    const World w = world_();
    if (w.live || w.othersOpen) {
        if (w.othersOpen) {
            say({.title = "Another copy of AV Gen is open", .body = "Quit it first, then update.", .command = {}, .secondCommand = {}, .asked = true});
        }
        drop();
        return false;
    }
    if (w.rendering || w.assistant) {
        say({.title = "Not yet",
             .body = std::string(w.rendering ? "A render is running." : "The assistant is working.") + " Restart to Update when it is done.",
             .command = {}, .secondCommand = {}, .asked = true});
        return false;
    }
    return true;
}

bool Updates::restart(const std::string& project) {
    if (!mayRestart()) {
        return false;
    }
    memory_.reopen = project;
    memory_.reopenFor = ready_.version;
    remember_();
    state_ = State::Restarting;
    restartAt_ = world_().now;
    installer_->restart();
    return true;
}

bool Updates::quitting() {
    if (installer_ == nullptr || state_ == State::Restarting) {
        return state_ == State::Restarting;
    }
    const World w = world_();
    if (state_ == State::Ready && !w.live && !w.othersOpen) {
        return true;
    }
    showBegins(); // a download under way, or another copy that is still open: nothing may be left behind
    return false;
}

std::string Updates::status() const {
    switch (place_) {
    case Place::BuiltHere: return "You built this copy. \"avgen update\" in Terminal updates it.";
    case Place::NotSetUp: return "Updates are not set up yet.";
    case Place::Move: return "Move AV Gen to the Applications folder to get updates.";
    case Place::NotAllowed: return "This account may not replace AV Gen. An administrator of this Mac can update it.";
    case Place::Ready: break;
    }
    switch (state_) {
    case State::Checking: return "Looking for a newer version...";
    case State::Ready: return ready_.version + " is ready and installs when you quit.";
    case State::Restarting: return "Restarting...";
    case State::Idle: break;
    }
    if (memory_.lastCheck == 0) {
        return "Not checked yet.";
    }
    const double hours = (world_().now - static_cast<double>(memory_.lastCheck)) / 3600.0;
    if (hours < 1.0) {
        return "Checked less than an hour ago.";
    }
    if (hours < 48.0) {
        return fmt::format("Checked {} hour{} ago.", static_cast<int>(hours), hours < 2.0 ? "" : "s");
    }
    return fmt::format("Checked {} days ago.", static_cast<int>(hours / 24.0));
}

} // namespace avgen::app::updates
