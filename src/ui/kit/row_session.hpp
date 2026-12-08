#pragma once

// The property row's two Session halves, ImGui-free (ADR-2406; plan Phase E, E-1).
//
//   RowReader   polls `parameter.get` for the rows on screen at 10 Hz (the modulated value moves without a revision, so
//               the revision-keyed cache cannot carry it), in chunks of 32, one call in flight, none with no row shown
//   RowGesture  one open drag on one row, bound to a `GestureTransaction`: press opens "label", drag sends the latest
//               value once per frame, release commits one history entry, Esc puts the before value back and commits
//               nothing (the sink drops an empty command, so no hundreds-of-milliseconds rollback; plan RE3)
//
// A refused press (the show, the writer, the session) opens nothing: the row shows the base value again, whatever the
// widget did, and a one-line notice says why. The gate is the caller's (`availability.gate(...)` over the tools the
// gesture needs, `rowEditGate`); nothing here knows about a show. A refused call is never queued.
//
// UI thread only.

#include "ui/kit/property_row_logic.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/session_client.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace avgen::ui::kit {

// The gate for editing a value: `transaction.begin` and the tool that writes it, combined (the worst wins).
[[nodiscard]] session::Gate rowEditGate(const session::AvailabilityCache& availability);

class RowReader {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kChunk = 32; // parameter.get's own cap

    explicit RowReader(session::SessionClient& client) : client_(&client) {}

    // Once a frame with the paths of the rows drawn this frame (empty: nothing is read).
    void update(Clock::time_point now, const std::vector<std::string>& paths);
    // Routes aimed at each target, from `modulation.list` (the caller reads it revision-keyed).
    void setRoutes(std::map<std::string, int, std::less<>> routes);
    // The facts last read for `path`, or null before the first answer.
    [[nodiscard]] const RowFacts* facts(const std::string& path) const;
    // The engine said it has no such parameter (`parameter.get`'s `notFound`): this scene does not register it. A path
    // not yet answered is neither found nor absent.
    [[nodiscard]] bool absent(const std::string& path) const { return absent_.contains(path); }
    // `parameter.get` calls made, for the steady-state tests.
    [[nodiscard]] std::uint64_t polls() const { return polls_; }
    // A value the person just committed: shown at once, not after the next poll.
    void noteBase(const std::string& path, const std::vector<float>& base);
    // Forget every answer (another project opened).
    void clear();

private:
    void take(const nlohmann::json& result);

    session::SessionClient* client_;
    PollGate gate_;
    std::vector<std::string> asked_;
    struct Flight {
        session::CallHandle call;
        std::vector<std::string> paths;
    };
    std::vector<Flight> inFlight_;
    std::map<std::string, RowFacts, std::less<>> facts_;
    std::set<std::string, std::less<>> absent_;
    std::map<std::string, int, std::less<>> routes_;
    std::uint64_t polls_ = 0;
};

class RowGesture {
public:
    using Clock = std::chrono::steady_clock;
    enum class Phase : std::uint8_t {
        Idle,
        Dragging, // a transaction is open
        Refused,  // the press was refused: the row shows its base value until release
    };

    explicit RowGesture(session::SessionClient& client) : client_(&client) {}
    ~RowGesture(); // an open gesture is rolled back

    // Press. `before` is the base value now. False when refused (the notice is set, `phase()` is Refused).
    bool press(const session::Gate& gate, std::string label, std::string path, std::vector<float> before, Clock::time_point now);
    // Drag: the latest value; sent at the client's next frame. Ignored unless Dragging.
    void drag(const std::vector<float>& values);
    // Release: one history entry when the value moved. True when committed.
    bool release(Clock::time_point now);
    // Esc: the before value goes back and nothing is committed.
    void cancel();

    // One call, one entry: `parameter.reset` labelled "Reset <label>".
    bool reset(const session::Gate& gate, const std::string& label, const std::string& path, Clock::time_point now);

    [[nodiscard]] Phase phase() const { return phase_; }
    [[nodiscard]] bool active() const { return phase_ != Phase::Idle; }
    [[nodiscard]] const std::string& path() const { return path_; }
    // The value being dragged to (the base while idle).
    [[nodiscard]] const std::vector<float>& latest() const { return latest_; }
    // The value the row must show while a drag is refused (the base from before the press), else null.
    // Also while an open drag's writes are being refused (the writer guard refuses the first value, not the press).
    [[nodiscard]] const std::vector<float>* snapBack() const {
        return phase_ == Phase::Refused || writesRefused_ ? &before_ : nullptr;
    }
    // Once a frame while the row is drawn: notices that the session refused the drag's values and says why.
    void poll(Clock::time_point now);
    // The one-line refusal notice while it lives, else null.
    [[nodiscard]] const std::string* notice(Clock::time_point now) const;
    void clearNotice() { notice_.clear(); }

private:
    void refuse(std::string text, Clock::time_point now);
    void finish();

    session::SessionClient* client_;
    std::unique_ptr<session::GestureTransaction> gesture_;
    Phase phase_ = Phase::Idle;
    std::string path_;
    std::string label_;
    std::vector<float> before_;
    std::vector<float> latest_;
    std::string notice_;
    bool writesRefused_ = false;
    Clock::time_point noticeAt_{};
};

} // namespace avgen::ui::kit
