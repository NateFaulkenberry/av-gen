#include "app/live_mode.hpp"

#include "app/engine.hpp"

namespace avgen::app {

PerformController::PerformController(api::LocalHost& host, ui::studio::StudioStore& store)
    : host_(&host), store_(&store) {
    sync();
}

bool PerformController::enter() {
    host_->setPerformanceMode(true);
    sync();
    return host_->performanceMode();
}

void PerformController::leave() {
    host_->setPerformanceMode(false);
    sync();
}

bool PerformController::sync() {
    const bool on = host_->performanceMode();
    if (store_->show.performanceMode == on) {
        return false;
    }
    store_->setPerformanceMode(on);
    // Leaving ends the show: playback stops and the playhead goes back to the start, as the transport's Stop does.
    // Here and only here, because every way out reaches this line (the Leave control, the shortcut, another client,
    // the host turning the mode off by itself).
    if (!on) {
        host_->engine().stop();
    }
    return true;
}

bool PerformController::request(api::ClientKind kind, bool on) {
    if (!api::maySetPerformanceMode(kind)) {
        return false;
    }
    on ? static_cast<void>(enter()) : leave();
    return true;
}

} // namespace avgen::app
