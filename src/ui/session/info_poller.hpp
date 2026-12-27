#pragma once

// `InfoPoller`: one `session.info` every 250 ms, and the revisions that key every cache (ADR-2266; plan section 8
// rule 4, A4 section 5.5).
//
// Measured: a `session.info` costs 0.25 ms or less in process, and its payload is about 3.5 KB. The poller makes it
// through the client like any read (inline under the budget). It polls every 100 ms instead for one second after
// the client's own mutation, and while `fast` is asked for (a job is running). When the engine sends change
// notifications (E16), they replace the timer and nothing else here changes.
//
// It keeps the latest view and an EPOCH that moves only when `revisions.project` or `revisions.scene` moves, or the
// open project changes: the read cache is keyed on it, so a steady project costs no re-reads at all.
//
// UI thread only. Time is passed in, so the tests drive it with a fake clock.

#include "ui/session/session_client.hpp"
#include "ui/session/views.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace avgen::ui::session {

class InfoPoller {
public:
    using Clock = std::chrono::steady_clock;
    struct Options {
        std::chrono::milliseconds period{250};
        std::chrono::milliseconds fastPeriod{100};
        std::chrono::milliseconds fastWindow{1000}; // after the client's own mutation
    };

    InfoPoller(SessionClient& client, Options options);
    explicit InfoPoller(SessionClient& client) : InfoPoller(client, Options{}) {}

    // Once per frame, after the client's beginFrame. Issues a poll when one is due. `fast`: poll at the fast period
    // (a job runs). Returns true when a new view arrived since the last tick.
    bool tick(Clock::time_point now, bool fast = false);
    // Polls on the next tick whatever the period (a project was just opened by this Studio).
    void pollSoon() { due_ = true; }
    // Corrects the last view's show flag to the engine's own answer, which is ahead of a view that was asked for up
    // to a period ago. Returns true when the view changed (apply it again). The next poll arrives as usual.
    bool correctShowActive(bool active) {
        if (!latest_ || latest_->show.active == active) {
            return false;
        }
        latest_->show.active = active;
        due_ = true;
        return true;
    }

    [[nodiscard]] const std::optional<SessionInfoView>& latest() const { return latest_; }
    // Moves when the project or scene revision moves, or another project is open.
    [[nodiscard]] std::uint64_t epoch() const { return epoch_; }
    // Views received.
    [[nodiscard]] std::uint64_t received() const { return received_; }
    // Parse problems in the last view (a field the view reads changed type): shown in Advanced, counted by tests.
    [[nodiscard]] const std::vector<std::string>& problems() const { return problems_; }

private:
    void accept(const api::CallResult& r);

    SessionClient* client_;
    Options options_;
    std::optional<Clock::time_point> lastIssued_;
    CallHandle inFlight_;
    bool due_ = true;
    bool arrived_ = false;
    std::optional<SessionInfoView> latest_;
    std::uint64_t epoch_ = 0;
    std::uint64_t received_ = 0;
    std::vector<std::string> problems_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0); // a carried poll delivered after this is gone does nothing
};

} // namespace avgen::ui::session
