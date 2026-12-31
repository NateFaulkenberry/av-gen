#include "app/take_recorder.hpp"

#include "api/open_for_write.hpp"
#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "sonic/live.hpp"

#include <fmt/format.h>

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

    nlohmann::json setup = recorder->projectSetup();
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
    recorder->first_ = recorder->project_ = engine.projectPath_;
    recorder->tempo_ = setup.value("tempo", 0.0);
    setup["clockDevice"] = hub.clockDevice_; // this Mac's choice (ADR-3359): read by a replay, never set by it
    if (engine.liveTempo()) {                // where the running beat stood
        setup["beat"] = engine.clock_.live.position;
        setup["markedBar"] = engine.clock_.live.markedBar;
        const control::MidiClockTracker::Place at = hub.clock_.place(); // and the MIDI clock's count
        setup["clockRunning"] = at.running;
        setup["clockHaveTick"] = at.haveTick;
        setup["clockTicks"] = at.ticks;
    }
    setup["scene"] = engine.midiSceneKey();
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
    // Keys already down, and a bend, wheel or pressure away from rest: from what has arrived, no device is asked.
    const auto already = [&](control::MidiMessage m) {
        m.timestampNs = recorder->startNs_;
        recorder->midi(m);
    };
    for (const auto& [key, held] : hub.held_) {
        already(held);
    }
    // A key let go while its pedal is down is still sounding: down and up again, under the pedal the setup holds.
    for (const auto& [key, note] : hub.sustained_) {
        already(note.first);
        already(note.second);
    }
    recorder->frame(); // the transport as it is at the start
    engine.takeRecorder_ = recorder.get();
    if (recorder->hasAudio()) {
        engine.setInputTap(recorder.get());
    }
    return recorder;
}

// The setup (ADR-3337): only what a performance moves. Everything else is the project's, so that a take played on a
// changed scene keeps the changes.
nlohmann::json TakeRecorder::projectSetup() const {
    ControlHub& hub = engine_.controlHub_;
    const control::ControlMap& map = hub.activeMap();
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
    for (const params::IParameter* p : engine_.params_.ordered()) {
        if (p->path().starts_with("sonic/response/") || p == engine_.inputGain_) {
            performed.insert(p->path());
        }
    }
    nlohmann::json values = nlohmann::json::object();
    for (const std::string& path : performed) {
        if (const params::IParameter* p = engine_.params_.find(path); p != nullptr) {
            values[path] = valuesOf(engine_.runWrites_.beneathKeys(*p)); // a key held now is not the knob's value
        }
    }
    setup["values"] = std::move(values);
    nlohmann::json controls = nlohmann::json::object();
    const signals::ControlSource& control = engine_.controlSource();
    for (const std::string& channel : control.channels()) {
        if (!control.isEventChannel(channel) && control.value(channel) != control.rest(channel)) {
            controls[channel] = control.value(channel);
        }
    }
    setup["controls"] = std::move(controls);
    nlohmann::json pedals = nlohmann::json::array();
    for (const auto& [device, channel] : hub.pedals_) {
        pedals.push_back({{"device", device}, {"channel", channel}});
    }
    setup["pedals"] = std::move(pedals);
    setup["toggles"] = hub.mapper_.latchedToggles();
    setup["control"] = map.toJson();
    setup["liveSonic"] = engine_.liveSonic_.running();
    setup["smoothing"] = engine_.liveSonicSmoothing();
    if (!engine_.lookPickers_.empty()) { // ADR-3392
        nlohmann::json looks = nlohmann::json::object();
        for (const LookPickerStatus& s : engine_.lookPickers_.status()) {
            looks[s.name] = engine_.lookPickers_.spec(s.name)->lookToJson(s.look);
        }
        setup["looks"] = std::move(looks);
        if (nlohmann::json fades = engine_.lookPickers_.fadesUnderWay(); !fades.empty()) {
            setup["fades"] = std::move(fades); // a look still coming in when Record was pressed
        }
    }
    if (engine_.liveTempo()) { // ADR-3359: the project's own tempo, as it was played
        setup["tempo"] = engine_.tempoOverride_.available ? engine_.tempoOverride_.bpm : 0.0;
    }
    return setup;
}

void TakeRecorder::switched(std::uint64_t hostNs) {
    const std::string name = fmt::format("scene-{}.json", ++switches_);
    std::error_code ec;
    const nlohmann::json setup = projectSetup();
    tempo_ = setup.value("tempo", 0.0); // said by the setup, not again as a change
    const nlohmann::json doc = {{"file", project_.string()},
                                {"first", std::filesystem::equivalent(project_, first_, ec)},
                                {"setup", setup}};
    if (auto r = api::writeFileAtomic(writer_->directory() / name, doc.dump(1) + "\n"); !r) {
        switchProblem_ = r.error().message;
        return;
    }
    take::TakeEvent e;
    e.kind = take::TakeEventKind::Scene;
    e.setText(name);
    event(e, hostNs);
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

void TakeRecorder::moved(std::string_view path, std::span<const float> values) {
    take::TakeEvent e;
    e.kind = take::TakeEventKind::Set;
    e.setText(path);
    e.argCount = static_cast<std::uint8_t>(std::min(values.size(), take::TakeEvent::kMaxArgs));
    std::copy_n(values.begin(), e.argCount, e.args.begin());
    event(e, options_.now());
}

void TakeRecorder::looks(std::uint64_t hostNs) {
    for (const LookPickerStatus& s : engine_.lookPickers_.status()) {
        const auto [it, first] = looks_.try_emplace(s.name, s.look);
        if (first || it->second == s.look) {
            continue; // the setup has the first
        }
        it->second = s.look;
        const params::LookPickerSpec& spec = *engine_.lookPickers_.spec(s.name);
        for (std::size_t i = 0; i < s.look.size(); ++i) {
            const params::LookValue& v = s.look[i];
            take::TakeEvent e;
            e.kind = take::TakeEventKind::Look;
            const std::string option = v.option >= 0 ? spec.slots[i].options[static_cast<std::size_t>(v.option)].name : std::string();
            e.setText(s.name + '\x1f' + spec.slots[i].name + '\x1f' + option);
            e.args[0] = s.progress < 1.0f ? s.transition : 0.0f;
            e.args[1] = static_cast<float>(s.look.size() - 1 - i);
            e.argCount = 2;
            if (v.number) {
                e.args[2] = *v.number;
                e.argCount = 3;
            }
            event(e, hostNs);
        }
    }
}

void TakeRecorder::frame() {
    const std::uint64_t now = options_.now();

    // A project opened since the last frame took over right after that frame was drawn.
    if (framed_ && !engine_.projectPath_.empty() && engine_.projectPath_ != project_) {
        project_ = engine_.projectPath_;
        switched(positionNs_ + 1);
        framed_ = false; // the transport is said again, as it stands in the new project
        switchedAt_ = now;
        looks_.clear();
    }
    looks(now);

    const TransportSnapshot transport = engine_.transport_.snapshot();
    const auto line = [&](take::TransportAction action) {
        take::TakeEvent e;
        e.kind = take::TakeEventKind::Transport;
        e.action = action;
        e.position = transport.positionSeconds;
        event(e, framed_ ? now : switchedAt_ != 0 ? switchedAt_ : startNs_);
    };
    const double expected =
        position_ + (playing_ ? static_cast<double>(now - positionNs_) * 1e-9 * rate_ : 0.0);
    if (!framed_) {
        line(take::TransportAction::Seek);
        line(transport.playing() ? take::TransportAction::Play : take::TransportAction::Pause);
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
