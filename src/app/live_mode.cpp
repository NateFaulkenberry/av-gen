#include "app/live_mode.hpp"

#include "app/engine.hpp"
#include "app/live_audio_policy.hpp"
#include "audio/audio_input.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <utility>

namespace avgen::app {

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
    const bool wanted = performing || (projecting && !engine_->hasSong());
    if (wanted && !active_) {
        begin();
    } else if (!wanted && active_) {
        end();
    } else if (active_ && generation_ != engine_->projectGeneration()) {
        answered_.reset(); // another project of the set: its own answer
        apply();
    }
}

void LiveShow::begin() {
    active_ = true;
    inputBefore_ = engine_->hasLiveInput() ? engine_->audioInput()->deviceName() : std::string();
    startedTransport_ = false;
    apply();
}

void LiveShow::apply() {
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
    if (!hub.midiFilterIsStrict(hub.map().midiFilter)) { // --midi stays the run's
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
    if (!engine_->isPlaying()) {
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
