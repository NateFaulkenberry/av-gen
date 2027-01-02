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
#include "ui/kit/meter_logic.hpp"
#include "ui/session/session_client.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/go_live_gate.hpp"
#include "ui/studio/perform_monitor.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/set_list_view.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/takes_list.hpp"

#include <imgui.h>

#include <chrono>
#include <functional>
#include <optional>
#include <string>

namespace avgen::ui::workspace {

// What Perform shows of recording a take. The app owns the recording (app::TakeControl).
struct RecordFacts {
    bool recording = false;
    bool noSound = false;  // no audio input: the take will have none
    std::string refusal;   // why Record cannot be pressed ("" when it can)
    double countIn = 0.0;  // seconds of count-in left
    std::string status;    // "0:12, 3 MB, 40.2 GB free"
    float level = 0.0f;    // the input, 0..1
    std::string notice;    // what the last take came to
};

// ADR-3459: how far the show is while the projection still shows the logo; after it, what came late.
struct OpeningView {
    bool preparing = false;
    int done = 0, total = 0; // total 0: nothing to count
    std::string text;        // "Preparing, 12 of 31", "Started, 3 not loaded yet"; empty: nothing to say
    bool warning = false;
};

struct PerformHost {
    std::function<OpeningView()> openingView;
    std::function<RecordFacts()> recordFacts;
    std::function<void()> toggleRecord;
    // The Takes button's list. Play and Render... run once Perform is left and its question answered.
    TakesHost takes;
    std::function<std::string()> playRefusal;       // why no take can be played now, asked before Perform is left
    std::function<void(const std::string&)> say;    // why a take did not play, once Perform is gone
    // ControlPlane::stopCurrentTask(keepChanges); false when nothing stopped.
    std::function<bool(bool keepChanges)> stopTask;
    // The frame's numbers, from what the editor already measures.
    std::function<studio::MonitorInputs()> monitorInputs;
    // ADR-3444: for a project with a song, what its show reacts to unless the person says otherwise (true: their live
    // input), no value without a song; and the answer the show goes live with.
    std::function<std::optional<bool>()> songAnswer;
    std::function<void(bool liveInput)> answerSong;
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
    // ADR-3343: told once a frame while Perform shows: the room (points) the live target is sized for. The show is
    // drawn there whether or not anything is shown it yet.
    std::function<void(float maxWidth, float maxHeight)> liveRoom;
    // ADR-3343: the projection Show setup starts and stops.
    std::function<bool()> projecting;
    std::function<bool()> canProject;
    std::function<void()> startProjection;
    std::function<void()> stopProjection;
    // ADR-3342: the status bar's line about playing while the assistant works; Perform has no status bar.
    std::function<std::string()> playingLine;
    kit::ModalPolicy* modals = nullptr;
};

class PerformWorkspace {
public:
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

    [[nodiscard]] const kit::Meter& recordMeter() const { return recordMeter_; } // ADR-3445, as last drawn

private:
    std::string playingShown_;
    void perform(const studio::GoLiveStep& step);
    void begin();      // performance mode came on
    void ended();      // it went off
    void drawHeader();
    void drawRecord(ImVec2 at, float end);
    void drawTakes(bool recording);
    void closeTakes();
    void drawMonitor(float height);
    void drawGraph(float height);
    void askLiveRoom(ImVec2 window);
    void drawProjectionButton(float width);
    void drawControls();
    void drawLiveInput();
    void drawProjectControls(); // ADR-3421
    void drawSetList();
    void drawGoLiveSheet();
    void drawQuestion();

    float takesEnd_ = 0.0f; // where the Takes button ends on the screen
    session::SessionClient* client_;
    studio::StudioStore* store_;
    app::PerformController* controller_;
    studio::EnginePerformerPort* port_;
    studio::PerformerControls controls_;
    [[nodiscard]] studio::GoLiveFacts goLiveFacts() const; // the store's, and the song's answer
    studio::GoLiveGate gate_;
    studio::PerformMonitor monitor_;
    studio::ShowRides rides_;
    std::uint64_t ridesProject_ = 0; // the store's session generation rides_ began in
    studio::HeldChord chord_;
    studio::MonitorView view_;
    std::optional<studio::RideQuestion> question_;
    TakesList takes_;
    ImGuiID takesPopup_ = 0;
    std::function<void()> afterShow_; // what was pressed in the takes list, once the show is over
    bool live_ = false;
    bool sheetWanted_ = false;
    bool strayHandled_ = false;
    double now_ = 0.0;
    double dt_ = 0.0;
    kit::Meter recordMeter_; // ADR-3445
};

} // namespace avgen::ui::workspace
