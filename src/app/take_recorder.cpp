#include "app/take_recorder.hpp"

#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "sonic/live.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <type_traits>
#include <variant>

namespace avgen::app {

namespace {

// Input that stops arriving for longer than this is written as silence, so the audio stays on the clock: a device
// reopened or unplugged while recording.
constexpr double kLostSeconds = 0.25;

nlohmann::json valuesOf(const std::vector<float>& values) { return nlohmann::json(values); }

} // namespace

TakeRecorder::TakeRecorder(Engine& engine, TakeRecorderOptions options) : engine_(engine), options_(std::move(options)) {
    if (!options_.now) {
        options_.now = [] { return sonic::hostNowNs(); };
    }
}

TakeRecorder::~TakeRecorder() { (void)stop(); }

Result<std::unique_ptr<TakeRecorder>> TakeRecorder::start(Engine& engine, TakeRecorderOptions options) {
    if (engine.takeRun_ != nullptr) {
        return fail("stop the take that is playing before recording");
    }
    if (engine.takeRecorder_ != nullptr) {
        return fail("a take is already being recorded");
    }
    if (options.takesDir.empty()) {
        if (engine.projectPath_.empty()) {
            return fail("save the project before recording: a take is kept beside it");
        }
        options.takesDir = engine.projectPath_.parent_path() / "takes";
    }
    std::unique_ptr<TakeRecorder> recorder(new TakeRecorder(engine, std::move(options)));
    const audio::AudioInput* input = engine.input_.get();
    if (input != nullptr) {
        recorder->sampleRate_ = input->sampleRate();
        recorder->channels_ = input->channels();
    }
    ControlHub& hub = engine.controlHub_;
    const control::ControlMap& map = hub.activeMap();

    // The setup (ADR-3337): only what a performance moves. Everything else is the project's, so that a take played on
    // a changed scene keeps the changes.
    nlohmann::json setup = nlohmann::json::object();
    std::set<std::string> performed;
    for (const auto* list : {&map.midi, &map.midiRig}) {
        for (const control::MidiBinding& b : *list) {
            performed.insert(b.target.parameter);
        }
    }
    for (const control::OscBinding& b : map.osc) {
        performed.insert(b.target.parameter);
    }
    for (const params::IParameter* p : engine.params_.ordered()) {
        if (p->path().starts_with("sonic/response/") || p == engine.inputGain_) {
            performed.insert(p->path());
        }
    }
    nlohmann::json values = nlohmann::json::object();
    for (const std::string& path : performed) {
        if (const params::IParameter* p = engine.params_.find(path); p != nullptr) {
            values[path] = valuesOf(engine.runWrites_.beneathKeys(*p)); // a key held now is not the knob's value
        }
    }
    setup["values"] = std::move(values);
    nlohmann::json controls = nlohmann::json::object();
    const signals::ControlSource& control = engine.controlSource();
    for (const std::string& channel : control.channels()) {
        if (!control.isEventChannel(channel) && control.value(channel) != control.rest(channel)) {
            controls[channel] = control.value(channel);
        }
    }
    setup["controls"] = std::move(controls);
    nlohmann::json sources = nlohmann::json::array();
    for (const audio::InputSource& s : engine.inputSources_) {
        sources.push_back({{"key", s.key}, {"label", s.label}, {"channel", s.channel}, {"pair", s.pair},
                           {"role", audio::sourceRoleName(s.role)}, {"gainDb", s.gainDb}});
    }
    setup["sources"] = std::move(sources);
    setup["main"] = engine.inputMain_;
    nlohmann::json devices = nlohmann::json::array();
    for (const control::MidiDeviceSlot& d : hub.devices_) {
        devices.push_back({{"id", d.id}, {"name", d.name}});
        recorder->devices_.push_back(d.id + '\x1f' + d.name);
    }
    setup["devices"] = std::move(devices);
    nlohmann::json pedals = nlohmann::json::array();
    for (const auto& [device, channel] : hub.pedals_) {
        pedals.push_back({{"device", device}, {"channel", channel}});
    }
    setup["pedals"] = std::move(pedals);
    setup["toggles"] = hub.mapper_.latchedToggles();
    setup["control"] = map.toJson();
    setup["clockDevice"] = hub.clockDevice_;
    setup["liveSonic"] = engine.liveSonic_.running();
    if (engine.liveTempo()) { // ADR-3359: the tempo it was played with, and where the beat stood
        recorder->tempo_ = engine.tempoOverride_.available ? engine.tempoOverride_.bpm : 0.0;
        setup["tempo"] = recorder->tempo_;
        setup["beat"] = engine.clock_.live.position;
        setup["markedBar"] = engine.clock_.live.markedBar;
    }
    recorder->scene_ = engine.midiSceneKey();
    setup["scene"] = recorder->scene_;
    if (recorder->options_.countInSeconds > 0.0) {
        setup["startAt"] = recorder->options_.countInSeconds;
    }

    take::TakeWriterOptions writer;
    writer.takesDir = recorder->options_.takesDir;
    writer.name = recorder->options_.name;
    recorder->startNs_ = recorder->options_.now();
    writer.startHostNs = recorder->startNs_;
    writer.sampleRate = recorder->sampleRate_;
    writer.channels = recorder->channels_;
    writer.setup = std::move(setup);
    writer.startThread = recorder->options_.startThread;
    auto made = take::TakeWriter::create(std::move(writer));
    if (!made) {
        return std::unexpected(made.error());
    }
    recorder->writer_ = std::move(*made);
    recorder->recording_ = true;
    recorder->frame(); // the transport as it is at the start
    engine.takeRecorder_ = recorder.get();
    if (recorder->hasAudio()) {
        engine.setInputTap(recorder.get());
    }
    return recorder;
}

Result<void> TakeRecorder::stop() {
    if (!recording_) {
        return {};
    }
    recording_ = false;
    engine_.setInputTap(nullptr); // returns when the capture thread is out of it
    engine_.takeRecorder_ = nullptr;
    const std::uint64_t now = options_.now();
    if (hasAudio()) {
        if (const std::uint64_t silent = silenceBefore(0, 0, now); silent != 0 && arrivedNs_ != 0) {
            writer_->audioGap(silent);
        }
    }
    return writer_->stop(now);
}

double TakeRecorder::seconds() const {
    return recording_ ? static_cast<double>(options_.now() - startNs_) * 1e-9 : 0.0;
}

std::uint64_t TakeRecorder::silenceBefore(std::uint32_t frames, std::uint64_t lost, std::uint64_t now) const noexcept {
    const std::uint64_t since = arrivedNs_ != 0 ? arrivedNs_ : startNs_;
    if (now <= since) {
        return lost;
    }
    const auto elapsed = static_cast<std::uint64_t>(static_cast<double>(now - since) * 1e-9 * sampleRate_);
    const auto slack = static_cast<std::uint64_t>(kLostSeconds * sampleRate_);
    return elapsed > frames + lost + slack ? elapsed - frames : lost;
}

void TakeRecorder::arrived(std::uint64_t frames, std::uint64_t now) noexcept {
    samples_ += frames;
    arrivedNs_ = now;
    stampTurn_.fetch_add(1, std::memory_order_acq_rel);
    stampSample_.store(samples_, std::memory_order_release);
    stampNs_.store(now, std::memory_order_release);
    stampTurn_.fetch_add(1, std::memory_order_acq_rel);
}

void TakeRecorder::tapPlanar(const float* const* channels, std::uint32_t channelCount, std::uint32_t frames,
                             std::uint32_t sampleRate, std::uint64_t lost) noexcept {
    if (sampleRate != sampleRate_ || channelCount != channels_) {
        return; // reopened in another format: silence until it matches again
    }
    const std::uint64_t now = options_.now();
    const std::uint64_t silent = silenceBefore(frames, lost, now);
    writer_->audioGap(silent);
    writer_->audioPlanar(channels, channelCount, frames);
    arrived(silent + frames, now);
}

void TakeRecorder::tapInterleaved(const float* samples, std::uint32_t channelCount, std::uint32_t frames,
                                  std::uint32_t sampleRate) noexcept {
    if (sampleRate != sampleRate_ || channelCount != channels_) {
        return;
    }
    const std::uint64_t now = options_.now();
    const std::uint64_t silent = silenceBefore(frames, 0, now);
    writer_->audioGap(silent);
    writer_->audioInterleaved(samples, channelCount, frames);
    arrived(silent + frames, now);
}

void TakeRecorder::event(take::TakeEvent e, std::uint64_t hostNs) {
    e.hostNs = hostNs;
    (void)writer_->event(e); // a refused or dropped one is counted in the header
}

void TakeRecorder::midi(const control::MidiMessage& message) {
    take::TakeEvent e;
    e.kind = take::TakeEventKind::Midi;
    e.midi = message;
    event(e, message.timestampNs != 0 ? message.timestampNs : options_.now());
}

void TakeRecorder::osc(const control::OscMessage& message) {
    take::TakeEvent e;
    e.kind = take::TakeEventKind::Osc;
    e.setText(message.address);
    for (const auto& arg : message.args) {
        if (e.argCount == take::TakeEvent::kMaxArgs) {
            break;
        }
        std::visit(
            [&](const auto& v) { // numbers only (ADR-3335)
                if constexpr (std::is_arithmetic_v<std::decay_t<decltype(v)>>) {
                    e.args[e.argCount++] = static_cast<float>(v);
                }
            },
            arg);
    }
    event(e, options_.now());
}

void TakeRecorder::beatMark(int beatsAfterBarStart) {
    if (!recording_) {
        return;
    }
    take::TakeEvent e;
    e.kind = take::TakeEventKind::BeatMark;
    e.position = beatsAfterBarStart;
    event(e, options_.now());
}

void TakeRecorder::frame() {
    const std::uint64_t now = options_.now();

    const TransportSnapshot transport = engine_.transport_.snapshot();
    const auto line = [&](take::TransportAction action) {
        take::TakeEvent e;
        e.kind = take::TakeEventKind::Transport;
        e.action = action;
        e.position = transport.positionSeconds;
        event(e, framed_ ? now : startNs_);
    };
    const double expected =
        position_ + (playing_ ? static_cast<double>(now - positionNs_) * 1e-9 * rate_ : 0.0);
    if (!framed_) {
        line(take::TransportAction::Seek);
        if (transport.playing()) {
            line(take::TransportAction::Play);
        }
    } else if (transport.playing() != playing_) {
        line(transport.playing() ? take::TransportAction::Play
             : transport.positionSeconds < 0.001 ? take::TransportAction::Stop
                                                 : take::TransportAction::Pause);
    } else if (std::abs(transport.positionSeconds - expected) > 0.25) {
        line(take::TransportAction::Seek);
    }
    if (engine_.liveTempo()) {
        const double tempo = engine_.tempoOverride_.available ? engine_.tempoOverride_.bpm : 0.0;
        if (tempo != tempo_) {
            tempo_ = tempo;
            take::TakeEvent e;
            e.kind = take::TakeEventKind::Tempo;
            e.position = tempo;
            event(e, now);
        }
    }
    framed_ = true;
    playing_ = transport.playing();
    position_ = transport.positionSeconds;
    rate_ = transport.rate;
    positionNs_ = now;

    if (std::string scene = engine_.midiSceneKey(); scene != scene_) {
        scene_ = std::move(scene);
        take::TakeEvent e;
        e.kind = take::TakeEventKind::Scene;
        e.setText(scene_);
        event(e, now);
    }

    const auto& slots = engine_.controlHub_.devices_;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const std::string device = slots[i].id + '\x1f' + slots[i].name;
        if (i < devices_.size() && devices_[i] == device) {
            continue;
        }
        devices_.resize(std::max(devices_.size(), i + 1));
        devices_[i] = device;
        take::TakeEvent e;
        e.kind = take::TakeEventKind::Device;
        e.slot = static_cast<std::uint16_t>(i);
        e.setText(device);
        event(e, now);
    }

    // About once a second: where the audio's sample count stands on the host clock.
    if (hasAudio() && (stampedNs_ == 0 || now - stampedNs_ >= 1'000'000'000ull)) {
        const std::uint32_t turn = stampTurn_.load(std::memory_order_acquire);
        const std::uint64_t sample = stampSample_.load(std::memory_order_acquire);
        const std::uint64_t at = stampNs_.load(std::memory_order_acquire);
        if ((turn & 1u) == 0 && turn == stampTurn_.load(std::memory_order_acquire) && at != 0) {
            take::TakeEvent e;
            e.kind = take::TakeEventKind::Clock;
            e.sample = sample;
            event(e, at);
            stampedNs_ = now;
        }
    }
}

} // namespace avgen::app
