#pragma once

// The Draft view's state and calls, ImGui-free (114 Phase D2; A3 section 4.4). `DraftControls` draws it.
//
// One `view.get_state` read a frame (the only Session read the plan allows per frame besides `session.info`), the
// switch and the popover through `view.set_mode`, "Render this view" through `render.capture`.

#include "ui/draft/draft_logic.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::draft {

// What the model needs from Studio. All Studio-owned.
struct DraftHost {
    // The view the person is looking at now: the viewport pose, the revisions, the transport time, the canvas.
    std::function<StillKey()> key;
    // The folder the full frame is written beside (empty: the project has none yet).
    std::function<std::filesystem::path()> projectFolder;
    // Opens Create's results (the still is an output there).
    std::function<void()> openResults;
    // The transport.
    std::function<bool()> playing;
    // The viewport image cache the still is drawn from (1920 x 1080 slots). May be null: the still stays a label.
    std::function<kit::ImageCache*()> images;
};

class DraftModel {
public:
    DraftModel(session::SessionClient& client, studio::StudioStore& store);

    DraftHost host;

    // Every frame, whichever workspace shows: reads view.get_state, follows the job, drops a stale still.
    void update(Clock::time_point now, double dt);

    [[nodiscard]] const Report& report() const { return report_; }
    [[nodiscard]] ViewCapture& capture() { return capture_; }
    [[nodiscard]] const ViewCapture& capture() const { return capture_; }
    [[nodiscard]] ParticleSettle& particles() { return particles_; }
    [[nodiscard]] const ForcedChip& forcedChip() const { return forced_; }
    [[nodiscard]] SwitchFacts switchFacts() const;
    [[nodiscard]] CaptureFacts captureFacts() const;
    [[nodiscard]] Clock::time_point now() const { return now_; }
    [[nodiscard]] const std::string& switchNote() const { return switchNote_; }
    // The person moved the playhead: the particle badge's seed. `prerollSeconds` is the longest particle lifetime alive
    // at `time` (0: none).
    void scrubbed(double time, double prerollSeconds) { particles_.scrubbed(time, prerollSeconds); }

    // Asks for Full or Draft. A refusal is toasted with its recovery text, never retried.
    void setMode(bool draft);
    // The popover's overrides, for this session.
    void setOverride(const std::string& feature, const std::string& treatment);
    void setClock(const std::string& clock);
    // The Layers panel: turn one layer off or on for looking at the scene, in either view (session state, never the
    // project; one `view.set_mode` call). `showAllLayers` turns every one back on.
    void setLayerHidden(const std::string& feature, bool hidden);
    void showAllLayers();
    void resetOverrides();
    // "Render this view".
    void renderThisView();
    void cancelCapture() { capture_.cancel(*client_); }

private:
    void toast(const std::string& title, const std::string& body, studio::Severity severity);

    session::SessionClient* client_;
    studio::StudioStore* store_;
    Report report_;
    ForcedChip forced_;
    ViewCapture capture_;
    ParticleSettle particles_;
    std::uint64_t generation_ = 0;
    Clock::time_point now_{};
    session::CallHandle read_;
    std::vector<std::pair<std::string, std::string>> sessionOverrides_; // what the person set this session
    std::string sessionClock_;
    std::vector<std::string> hidden_; // the layers asked off (the engine's list is read back in the report)
    std::string switchNote_; // the last refusal
};

} // namespace avgen::ui::draft
