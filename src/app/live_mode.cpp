#include "app/live_mode.hpp"

#include "app/engine.hpp"
#include "app/live_audio_policy.hpp"
#include "audio/audio_input.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <utility>

namespace avgen::app {

// ---- ADR-3389: what may start the transport ----------------------------------------------------------------------------

namespace {
void startTransport(Engine& engine, const char* why) {
    if (!engine.isPlaying()) {
        if (auto r = engine.play(); !r) {
            log::warn("{}: transport: {}", why, r.error().message);
        }
    }
}
} // namespace

bool serviceLiveInput(Engine& engine, LiveShow& show, bool performing, bool projecting, bool& wasOn,
                      const std::string& midiFilter, float smoothing) {
    // ADR-3444: a show (Perform, or projection of a project with no song) opens what it needs and puts it back.
    const bool wasShowing = show.active();
    show.service(performing, projecting);
    if (show.active() || wasShowing) {
        // The show did the opening and the closing; nothing below is to repeat or undo it.
        wasOn = engine.liveSonic() && !engine.liveSonicFromEdit();
        return false;
    }
    // ADR-3320: live input an edit switched on (the assistant's live mode, or its undo) is signals only: no MIDI input is
    // chosen and no capture device opened. A person's own switch still does both.
    if (engine.liveSonicFromEdit() && !wasOn) {
        engine.setLiveSonicSmoothing(smoothing);
    }
    const bool on = engine.liveSonic() && !engine.liveSonicFromEdit();
    const bool justOn = on && !wasOn;
    if (justOn) {
        // Just turned on (by a live project or --live): this machine's rig. Not in the hub's map: that is the project's.
        engine.control().setMachineMidi(midiFilter);
        engine.setLiveSonicSmoothing(smoothing);
    }
    if (!on) {
        engine.control().setMachineMidi(std::nullopt);
    }
    wasOn = on;
    return justOn;
}

std::string liveInputName(const Engine& engine, const std::string& saved) {
    const std::string name = engine.audioInput() != nullptr ? engine.audioInput()->deviceName() : std::string();
    return name.empty() ? saved : name;
}

void playOnLaunch(Engine& engine, bool autoplay) {
    if (autoplay) {
        startTransport(engine, "autoplay");
    }
}

void playOnStartProjection(Engine& engine) {
    if (engine.projectIsLive()) {
        startTransport(engine, "projection");
    }
}

bool switchKeepsPlaying(const Engine& engine, bool projecting) { return engine.isPlaying() || projecting; }

void resumeAfterSwitch(Engine& engine, std::optional<std::filesystem::path>& resume, bool loaded) {
    if (resume && loaded) {
        startTransport(engine, "live scene switch");
    }
    resume.reset(); // once: the open finished (or failed)
}

// ---- LiveShow (ADR-3444) ------------------------------------------------------------------------------------------------

LiveShow::LiveShow(Engine& engine, AppSettings& settings, Hooks hooks)
    : engine_(&engine), settings_(&settings), hooks_(std::move(hooks)) {}

std::string LiveShow::projectKey() const {
    const std::filesystem::path& path = engine_->projectPath();
    return path.empty() ? std::string() : std::filesystem::absolute(path).lexically_normal().string();
}

void LiveShow::personOpenedInput(bool open) {
    personOpened_ = open;
    problem_.clear();
}

std::optional<bool> LiveShow::songAnswer() const {
    if (!engine_->hasSong()) {
        return std::nullopt;
    }
    if (personChoseMidi_ || (personOpened_ && engine_->hasLiveInput())) {
        return true;
    }
    if (const auto it = settings_->live.reactsToInput.find(projectKey()); it != settings_->live.reactsToInput.end()) {
        return it->second;
    }
    return engine_->projectIsLive();
}

void LiveShow::answer(bool liveInput) {
    answered_ = liveInput;
    const std::string key = projectKey();
    if (key.empty() || !engine_->hasSong()) {
        return; // never saved: nothing to remember it by
    }
    settings_->live.reactsToInput[key] = liveInput;
    if (hooks_.saveSettings) {
        hooks_.saveSettings();
    }
}

void LiveShow::service(bool performing, bool projecting) {
    const std::uint64_t generation = engine_->projectGeneration();
    // A show that begins because another project was opened was not started by the person.
    const bool opened = seenGeneration_.has_value() && *seenGeneration_ != generation;
    seenGeneration_ = generation;
    const bool wanted = performing || (projecting && !engine_->hasSong());
    if (wanted && !active_) {
        begin(!opened);
    } else if (!wanted && active_) {
        end();
    } else if (active_ && generation_ != generation) {
        answered_.reset(); // another project of the set: its own answer
        apply(false);
    }
}

void LiveShow::begin(bool startTransport) {
    active_ = true;
    inputBefore_ = engine_->hasLiveInput() ? engine_->audioInput()->deviceName() : std::string();
    startedTransport_ = false;
    apply(startTransport);
}

void LiveShow::apply(bool startTransport) {
    generation_ = engine_->projectGeneration();
    problem_.clear();
    const bool live = !engine_->hasSong() || answered_.value_or(songAnswer().value_or(false));
    auto& hub = engine_->control();
    if (!live) {
        engine_->setShowReaction(Engine::ShowReaction::Song);
        hub.setShowMidi(std::nullopt);
        if (engine_->hasLiveInput()) {
            engine_->stopAudioInput(); // the song is silent while an input is open
        }
        return;
    }
    engine_->setShowReaction(Engine::ShowReaction::LiveInput);
    if (!hub.runAsk().midi) { // --midi stays the run's
        hub.setShowMidi(settings_->live.midiInput);
    }
    engine_->setLiveSonicSmoothing(settings_->live.smoothing);
    const std::string& saved = settings_->live.audioInput;
    if (liveSonicOpensSavedInput(engine_->hasLiveInput(), commandLineSound_, false, saved) && hooks_.openInput) {
        if (auto r = hooks_.openInput(saved); !r) {
            problem_ = "The saved audio input could not be opened. Choose one in Show setup.";
            log::warn("show: audio input '{}': {}", saved, r.error().message);
        }
    }
    if ((engine_->hasLiveInput() || !saved.empty()) && hooks_.microphoneRefused && hooks_.microphoneRefused()) {
        problem_ = "macOS is not letting AV Gen hear audio inputs. Allow it in System Settings, Privacy & Security, "
                   "Microphone.";
    }
    if (startTransport && !engine_->isPlaying()) {
        if (auto r = engine_->play(); r) {
            startedTransport_ = true;
        } else {
            log::warn("show: transport: {}", r.error().message);
        }
    }
}

void LiveShow::end() {
    active_ = false;
    answered_.reset();
    problem_.clear();
    if (std::exchange(startedTransport_, false)) {
        engine_->stop();
    }
    engine_->control().setShowMidi(std::nullopt);
    if (inputBefore_.empty()) {
        if (engine_->hasLiveInput()) {
            engine_->stopAudioInput();
        }
    } else if (!engine_->hasLiveInput() && hooks_.openInput) {
        if (auto r = hooks_.openInput(inputBefore_); !r) {
            problem_ = "The audio input did not come back after the show. Choose it in Show setup.";
            log::warn("show: audio input '{}': {}", inputBefore_, r.error().message);
        }
    }
    engine_->setShowReaction(Engine::ShowReaction::None);
}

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
