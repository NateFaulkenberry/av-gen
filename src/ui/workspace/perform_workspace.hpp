#pragma once

// The Perform workspace (ADR-2416; plan Phase F, piece F-3): a full-window screen over a running show.
//
//   ┌ PERFORM   SHOW · performance                                          [Leave Perform]  hold Cmd+Shift+L ┐
//   │ ┌ Monitor ───────────────────────────────────┐ ┌ Live input: not undone ─────────────────────────────┐ │
//   │ │ frame graph, the budget line                │ │ Gain         ─────●───────  +2.0 dB                  │ │
//   │ │ 16.4 ms, 60 fps · GPU 11.2 of 16.7 ms       │ │ Sensitivity  ...                                    │ │
//   │ │ headroom +2.3 ms · High (auto) [Auto|U..E]  │ │ Attack, Release, Smoothing                          │ │
//   │ │ dropped this show: 0                        │ └─────────────────────────────────────────────────────┘ │
//   │ │ MIDI nanoKONTROL2 · OSC off · audio in      │   Assistant task #3: held during the show               │
//   │ └─────────────────────────────────────────────┘                                                         │
//
// What Perform changes about the program, and where each is done:
//   * no menu bar, project bar, status bar or banners (the shell draws only this window);
//   * no toasts and no modals (the shell's policy, ADR-2293), so nothing can cover the show;
//   * no shortcuts but the registry's live-safe ones; the editor's and the transport's keys are swallowed
//     (Application::handleEvent), and Esc is not bound to anything;
//   * the palette lists live-safe commands only (palette_logic);
//   * the only way out is Leave Perform, or Cmd+Shift+L held for a moment (`HeldChord`); the store refuses every other
//     workspace change while performance mode is on, and leaving lands where the person left from.
// Going in is the Go-live sheet over `GoLiveGate`: this class performs the gate's steps (a Session call, an agent stop,
// performance mode on) and reports their outcomes. Rides do not mark the project unsaved; the show's end asks once
// whether to keep the values it ended on (`ShowRides`).
//
// `update` runs every frame, whichever workspace shows.

#include "app/live_mode.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/session/session_client.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/go_live_gate.hpp"
#include "ui/studio/perform_monitor.hpp"
#include "ui/studio/perform_preview.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/set_list_view.hpp"
#include "ui/studio/store.hpp"

#include <imgui.h>

#include <chrono>
#include <functional>
#include <optional>

namespace avgen::ui::workspace {

struct PerformHost {
    // ControlPlane::stopCurrentTask(keepChanges); false when nothing stopped.
    std::function<bool(bool keepChanges)> stopTask;
    // The frame's numbers, from what the editor already measures.
    std::function<studio::MonitorInputs()> monitorInputs;
    // The rung choice (0 Auto, 1.. a level): the machine's live quality pin.
    std::function<void(std::size_t choice)> setRung;
    // The person chose to keep the values the show ended on: the project is changed, so it is unsaved now.
    std::function<void()> noteKept;
    // Where Leave goes (the shell's landing rules, event ReturnedFromPerform).
    std::function<shell::WorkspaceId(const shell::LandingContext&)> land;
    // ADR-2425 (F-6): the set list the person cues from. Every cue here is the person's own button; the assistant and
    // other sessions have no way to reach `cue` or `step`.
    std::function<studio::SetListView()> setList;
    std::function<void(int index)> cue;
    std::function<void(int delta)> step; // -1 previous, +1 next
    // ADR-3343: the Output picture, asked once a frame while Perform shows, with the room it has (points).
    std::function<studio::PreviewView(float maxWidth, float maxHeight)> preview;
    // ADR-3343: the projection Show setup starts and stops.
    std::function<bool()> projecting;
    std::function<bool()> canProject;
    std::function<void()> startProjection;
    std::function<void()> stopProjection;
    // ADR-3342: the status bar's line about playing while the assistant works; Perform has no status bar.
    std::function<std::string()> playingLine;
    // ADR-3359: the live tempo, its source, Tap and "Beat 1 now".
    std::function<void()> drawTempo;
    kit::ModalPolicy* modals = nullptr;
};

class PerformWorkspace {
public:
    // What the Output picture was this frame: the texels drawn and the size they were drawn at (points).
    struct ShownPicture {
        bool shown = false;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        float shownWidth = 0.0f;
        float shownHeight = 0.0f;
    };
    [[nodiscard]] const ShownPicture& shownPicture() const { return picture_; }

    PerformWorkspace(session::SessionClient& client, studio::StudioStore& store, app::PerformController& controller,
                     studio::EnginePerformerPort& port)
        : client_(&client), store_(&store), controller_(&controller), port_(&port), controls_(port) {}
    PerformHost host;
    // The playing line as last drawn here ("" when none).
    [[nodiscard]] const std::string& shownPlayingLine() const { return playingShown_; }

    // The Perform command: the Go-live sheet (or, with nothing to decide, straight in). Does nothing in Perform.
    void requestGoLive();
    // Leave Perform: performance mode off, back to where the person was.
    void leave();

    // Every frame, whichever workspace shows: follows the host's mode, runs the sheet's steps, feeds the monitor.
    void update(studio::Clock::time_point now, double dtSeconds);
    // The workspace body (docked into the shell's `ws/perform` tree).
    void draw(ImGuiID dockspace);
    // The Go-live sheet and the end-of-show question; drawn every frame by the shell's host, over any workspace but
    // Perform (where no modal may open).
    void drawSheets();

    [[nodiscard]] bool live() const { return live_; }
    [[nodiscard]] const studio::GoLiveGate& gate() const { return gate_; }
    [[nodiscard]] bool questionOpen() const { return question_.has_value(); }
    // The end-of-show answers (buttons run these).
    void keepRides();
    void putRidesBack();

private:
    std::string playingShown_;
    void perform(const studio::GoLiveStep& step);
    void begin();      // performance mode came on
    void ended();      // it went off
    void drawHeader();
    void drawMonitor();
    void drawPreview();
    void drawProjectionButton(float width);
    void drawControls();
    void drawSetList();
    void drawGoLiveSheet();
    void drawQuestion();

    ShownPicture picture_;
    session::SessionClient* client_;
    studio::StudioStore* store_;
    app::PerformController* controller_;
    studio::EnginePerformerPort* port_;
    studio::PerformerControls controls_;
    studio::GoLiveGate gate_;
    studio::PerformMonitor monitor_;
    studio::ShowRides rides_;
    studio::HeldChord chord_;
    studio::HeldChord stopProjectionHold_; // Stop takes the hold leaving takes
    studio::MonitorView view_;
    std::optional<studio::RideQuestion> question_;
    bool live_ = false;
    bool sheetWanted_ = false;
    bool strayHandled_ = false;
    double now_ = 0.0;
    double dt_ = 0.0;
    std::size_t rungChoice_ = 0;
};

} // namespace avgen::ui::workspace
