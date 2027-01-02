#pragma once

// The Perform controller (ADR-2407; Studio UI overhaul plan Phase F, piece F-1).
//
// Until now nothing called `LocalHost::setPerformanceMode`, so "performance" was a show reason no one could raise.
// This is the one place that does. It belongs to Studio's person, never to the assistant:
//
//   * `enter` / `leave` write the host's flag and mirror it into `store.show.performanceMode` in the same call;
//   * `sync` (once a frame) re-reads the host, so the store can never disagree with it for longer than a frame, whoever
//     else touched the host;
//   * `request` is the entry for anything that arrives with a client kind (the setter ADR-2176 proposes, a future
//     tool): it refuses every kind `api::maySetPerformanceMode` refuses, the assistant's included.
//
// It does not run the Go-live gate (ui/studio/go_live_gate.hpp) and does not change the workspace: the gate decides
// whether to enter, the shell moves to Perform. Turning the mode on is the last step of a go-live; the gate has already
// handled saving, the agent task and the view (RF4: the gate runs before the mode turns on).

#include "api/session.hpp"
#include "app/settings.hpp"
#include "core/error.hpp"
#include "ui/studio/store.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace avgen::app {

class Engine;

// What a show does with live input (ADR-3444). There is no switch: a project with no song is always for live input, and
// for one with a song the person answers "The song" or "My live input" on the Go-live sheet. This opens what the show
// needs when it begins and puts it back when it ends. It never writes to the project.
class LiveShow {
public:
    struct Hooks {
        std::function<Result<void>(const std::string&)> openInput; // a device id or name, as Show setup opens one
        std::function<bool()> microphoneRefused;                  // macOS does not let the app hear the microphone
        std::function<void()> saveSettings;
    };

    LiveShow(Engine& engine, AppSettings& settings, Hooks hooks);

    // The person picked an audio input in Show setup this session (false: they picked none).
    void personOpenedInput(bool open);
    // ...or a MIDI device in particular (false: they went back to all inputs). It does not silence a song.
    void personChoseMidiDevice(bool one) { personChoseMidi_ = one; }
    // The run was given its sound on the command line (--input, --audio): the saved device does not replace it.
    void setCommandLineSound(bool given) { commandLineSound_ = given; }

    // For a project with a song, what its show reacts to if the person says nothing (true: their live input); no value
    // for a project with no song, which is asked nothing.
    [[nodiscard]] std::optional<bool> songAnswer() const;
    // The answer a show goes live with: kept for this project, on this machine.
    void answer(bool liveInput);

    // Every frame. Performing is a show; projecting without Perform is one only for a project with no song.
    // A show the person starts (Go live, Start projection) starts the transport; a project opened does not (ADR-3389).
    void service(bool performing, bool projecting);
    [[nodiscard]] bool active() const { return active_; }
    // Why the saved audio input is not being heard, in words for the person; empty when nothing is wrong.
    [[nodiscard]] const std::string& problem() const { return problem_; }

private:
    void begin(bool startTransport);
    void apply(bool startTransport); // the open project's rule
    void end();
    [[nodiscard]] std::string projectKey() const;

    Engine* engine_;
    AppSettings* settings_;
    Hooks hooks_;
    bool personOpened_ = false;
    bool personChoseMidi_ = false;
    bool commandLineSound_ = false;
    bool active_ = false;
    std::uint64_t generation_ = 0;
    std::optional<std::uint64_t> seenGeneration_; // the project at the last `service`, show or not
    // As it was before the show.
    std::string inputBefore_; // the open input's name; empty: none
    std::optional<bool> answered_; // the Go-live sheet's answer for the show that is beginning
    bool startedTransport_ = false;
    std::string problem_;
};

// ---- ADR-3389: opening a project never starts the transport ----------------------------------------------------------
// The places that do start it are here, so that they can be tested without a window.

// The editor's live input, once a frame. A show opens what it needs; outside one, the frame live input turns on sets
// this machine's MIDI filter and smoothing, and returns true: the caller then opens the saved audio input. `wasOn` is
// the caller's memory of the last frame. Nothing here starts the transport outside a show.
[[nodiscard]] bool serviceLiveInput(Engine& engine, LiveShow& show, bool performing, bool projecting, bool& wasOn,
                                    const std::string& midiFilter, float smoothing);

// What a person calls the audio input that is open: the device's name, or `saved` (its id) where no name is known.
[[nodiscard]] std::string liveInputName(const Engine& engine, const std::string& saved);

// `--play`, and the live speed test: the run asked for playback, with or without an audio file.
void playOnLaunch(Engine& engine, bool autoplay);

// ADR-1342: a live scene's camera moves only while the transport plays, so Start projection starts it.
void playOnStartProjection(Engine& engine);

// ADR-1342: a set-list switch made while the picture moves keeps playing in the next scene...
[[nodiscard]] bool switchKeepsPlaying(const Engine& engine, bool projecting);
// ...once it has loaded. `resume` is the scene that switch asked for, and is spent either way.
void resumeAfterSwitch(Engine& engine, std::optional<std::filesystem::path>& resume, bool loaded);

class PerformController {
public:
    PerformController(api::LocalHost& host, ui::studio::StudioStore& store);

    // Turns performance mode on. Returns the mode after the call (true). Idempotent.
    bool enter();
    // Turns it off. A show that an open output or a share keeps alive stays active: the host's `showState` still says
    // so ("SHOW · output"), which is the point of RF5. Playback stops and the playhead returns to the start (an open
    // output then shows that frame); nothing is marked unsaved.
    void leave();
    [[nodiscard]] bool active() const { return host_->performanceMode(); }

    // Per frame: the store follows the host. Returns true when the store changed. A mode that went off stops the
    // transport here.
    bool sync();

    // A request from a session of `kind`. Only the person's Studio session may set it; everything else is refused and
    // leaves host and store as they were. Returns whether the request was honoured.
    bool request(api::ClientKind kind, bool on);

private:
    api::LocalHost* host_;
    ui::studio::StudioStore* store_;
};

} // namespace avgen::app
