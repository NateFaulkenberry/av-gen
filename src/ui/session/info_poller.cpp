#include "ui/session/info_poller.hpp"

#include "ui/session/tool_ids.gen.hpp"

namespace avgen::ui::session {

InfoPoller::InfoPoller(SessionClient& client, Options options) : client_(&client), options_(options) {}

bool InfoPoller::tick(Clock::time_point now, bool fast) {
    if (!inFlight_.pending()) {
        bool inWindow = false;
        if (const auto m = client_->lastMutation()) {
            inWindow = now - *m < options_.fastWindow;
        }
        const auto period = fast || inWindow ? options_.fastPeriod : options_.period;
        if (due_ || !lastIssued_ || now - *lastIssued_ >= period) {
            due_ = false;
            lastIssued_ = now;
            CallSpec spec;
            spec.onDone = [this, alive = std::weak_ptr<int>(alive_)](const api::CallResult& r) {
                if (!alive.expired()) {
                    accept(r);
                }
            };
            inFlight_ = client_->call(tool::session_info, nlohmann::json::object(), std::move(spec));
        }
    }
    const bool arrived = arrived_;
    arrived_ = false;
    return arrived;
}

void InfoPoller::accept(const api::CallResult& r) {
    if (!r.success) {
        return;
    }
    problems_.clear();
    SessionInfoView view = parseSessionInfo(r.result, &problems_);
    const bool moved = !latest_ || latest_->revisions.project != view.revisions.project ||
                       latest_->revisions.scene != view.revisions.scene || latest_->project.file != view.project.file ||
                       latest_->project.state != view.project.state;
    if (moved) {
        ++epoch_;
    }
    latest_ = std::move(view);
    ++received_;
    arrived_ = true;
}

} // namespace avgen::ui::session
