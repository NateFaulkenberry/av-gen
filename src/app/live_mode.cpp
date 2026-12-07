#include "app/live_mode.hpp"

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
