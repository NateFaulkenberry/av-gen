#include "app/take_player.hpp"

#include "app/engine.hpp"
#include "audio/audio_input.hpp"
#include "control/control_map.hpp"
#include "take/wav_file.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <unistd.h>

// The take's header `setup` (ADR-3335), every key optional:
//   values    {parameter path: [components]}  knob positions, toggles and response controls at the start
//   sources   [{key, label, channel, pair, role, gainDb}]   the input's sources
//   main      [channel]                        its main channels
//   devices   [{id, name}]                     the MIDI device table the messages' slots index
//   pedals    [{device, channel}]              sustain pedals that were down
//   toggles   [mapping id]                     toggle mappings that were on
//   control   a control map                    the mappings of the night (used only when asked for)
//   liveSonic bool                             live Sonic input was on
//   controls  {channel: value}                 control channels a knob had moved

namespace avgen::app {

namespace {

constexpr std::uint8_t kSustainController = 64;

control::MidiMessage controller(std::uint16_t device, std::uint8_t channel, std::uint8_t number, std::uint8_t value) {
    control::MidiMessage m;
    m.kind = control::MidiKind::ControlChange;
    m.device = device;
    m.channel = channel;
    m.data1 = number;
    m.data2 = value;
    return m;
}

} // namespace

TakePlayer::TakePlayer(Engine& engine, take::Take taken, TakePlayerOptions options)
    : engine_(engine), take_(std::move(taken)), options_(options) {
    const take::TakeClock clock(take_.header, take_.events);
    events_.reserve(take_.events.size());
    for (const take::TakeEvent& e : take_.events) {
        if (e.kind == take::TakeEventKind::Midi || e.kind == take::TakeEventKind::Osc ||
            e.kind == take::TakeEventKind::Transport || e.kind == take::TakeEventKind::Tempo ||
            e.kind == take::TakeEventKind::BeatMark) {
            events_.push_back({clock.nanos(e.hostNs), e});
        }
    }
    std::stable_sort(events_.begin(), events_.end(),
                     [](const Timed& a, const Timed& b) { return a.nanos < b.nanos; });
    // The frames whose time is within the take.
    const double seconds = take_.header.seconds();
    frames_ = static_cast<std::uint64_t>(seconds * options_.rate.numerator / options_.rate.denominator) + 1;
}

void TakePlayer::useTempo(double bpm) {
    if (bpm > 0.0) {
        engine_.setTempoOverride(bpm);
    } else {
        engine_.clearTempoOverride();
    }
}

TakePlayer::~TakePlayer() {
    stop();
    std::error_code ec;
    if (!keepCopy_) {
        std::filesystem::remove(projectCopy_, ec);
    }
}

Result<std::unique_ptr<TakePlayer>> TakePlayer::open(Engine& engine, const std::filesystem::path& takeDir,
                                                     TakePlayerOptions options) {
    if (engine.takeRun_ != nullptr) {
        return fail("a take is already playing");
    }
    if (engine.input_ != nullptr) {
        return fail("turn live input off to play a take"); // ADR-3336: live and recorded input never mix
    }
    auto taken = take::loadTake(takeDir);
    if (!taken) {
        return std::unexpected(taken.error());
    }
    std::unique_ptr<TakePlayer> player(new TakePlayer(engine, std::move(*taken), options));
    static std::atomic<std::uint64_t> serial{0};
    std::error_code ec;
    player->projectCopy_ = std::filesystem::temp_directory_path(ec) /
                           fmt::format("avgen-take-{}-{}.json", static_cast<long long>(::getpid()), ++serial);
    if (player->take_.header.hasAudio()) {
        player->wav_ = std::make_unique<take::WavReader>();
        if (auto r = player->wav_->open(takeDir / take::kAudioFile); !r) {
            return std::unexpected(r.error());
        }
    }
    return player;
}

Result<void> TakePlayer::begin() {
    // Every pass starts here: the project as it is now, the person's edits with it (ADR-3339), and nothing that an
    // earlier pass ran.
    if (auto r = engine_.reloadCurrentProject(projectCopy_); !r) {
        return std::unexpected(r.error());
    }
    const nlohmann::json& setup = take_.header.setup;
    run_ = TakeRun{};
    engine_.takeRun_ = &run_;
    running_ = true;
    next_ = 0;
    nextEvent_ = 0;
    playing_ = false;
    positionBase_ = 0.0;
    playingSince_ = 0;
    written_.clear();
    clock_ = std::make_unique<FixedStepClock>(static_cast<double>(options_.rate.numerator) / options_.rate.denominator);

    if (options_.useTakeMappings && setup.contains("control")) {
        auto map = control::ControlMap::fromJson(setup.at("control"));
        if (!map) {
            return std::unexpected(map.error());
        }
        engine_.controlHub_.setPlayingMap(std::move(*map));
    }
    ControlHub& hub = engine_.controlHub_;
    hub.devices_.clear();
    for (const nlohmann::json& d : setup.value("devices", nlohmann::json::array())) {
        hub.devices_.push_back({d.value("id", std::string{}), d.value("name", std::string{}), true, false});
    }
    hub.activity_.resize(hub.devices_.size());
    hub.deviceDisabled_.assign(hub.devices_.size(), false);
    hub.deviceGeneration_ = hub.midi_.deviceGeneration();
    hub.mapper_.setDevices(hub.devices_);
    hub.replayClockDevice_ = setup.value("clockDevice", std::string{});
    hub.clockSlot_.reset();
    hub.latchToggles(engine_, setup.value("toggles", std::vector<std::string>{}));
    if (setup.contains("tempo")) {
        useTempo(setup.value("tempo", 0.0));
    }
    engine_.clock_.live = {};
    if (const double beat = setup.value("beat", 0.0); beat > 0.0) {
        engine_.clock_.live.started = true;
        engine_.clock_.live.position = beat;
        engine_.clock_.live.lastPulsed = static_cast<std::int64_t>(beat);
    }
    engine_.clock_.live.markedBar = setup.value("markedBar", 0.0);

    // Where the knobs and toggles were. Recorded as the run's writes, so a save keeps the author's (ADR-3339).
    for (const auto& [path, values] : setup.value("values", nlohmann::json::object()).items()) {
        if (params::IParameter* p = engine_.params_.find(path); p != nullptr && values.is_array()) {
            const auto write = engine_.runWrites_.before(*p);
            params::setBaseOf(*p, values.get<std::vector<float>>());
            write->last = params::baseOf(*p);
            written_.insert(path);
        }
    }

    // Knobs that move a control channel and no parameter.
    for (const auto& [channel, value] : setup.value("controls", nlohmann::json::object()).items()) {
        if (value.is_number()) {
            engine_.controlSource().set(channel, value.get<float>());
        }
    }

    if (setup.value("liveSonic", engine_.projectIsLive())) {
        engine_.liveSonic_.beginAt(take::kReplayOriginNs);
    }
    if (take_.header.hasAudio()) {
        sourcesBefore_ = engine_.inputSources_;
        mainBefore_ = engine_.inputMain_;
        std::vector<audio::InputSource> sources;
        for (const nlohmann::json& s : setup.value("sources", nlohmann::json::array())) {
            audio::InputSource source;
            source.key = s.value("key", std::string{});
            source.label = s.value("label", source.key);
            source.channel = s.value("channel", 0u);
            source.pair = s.value("pair", false);
            source.role = audio::sourceRoleFromName(s.value("role", std::string{})).value_or(audio::SourceRole::Other);
            source.gainDb = s.value("gainDb", 0.0f);
            sources.push_back(std::move(source));
        }
        engine_.setInputSources(std::move(sources));
        engine_.inputMain_ = setup.value("main", std::vector<std::uint32_t>{});
        takeSources_ = engine_.inputSources_;
        takeMain_ = engine_.inputMain_;
        auto backend = std::make_unique<take::TakeCapture>(wav_->sampleRate(), wav_->channels());
        capture_ = backend.get();
        auto input = std::make_unique<audio::AudioInput>();
        input->setSources(engine_.inputSources_);
        input->setMainChannels(engine_.inputMain_);
        if (auto r = input->openBackend(std::move(backend)); !r) {
            return std::unexpected(r.error());
        }
        if (engine_.inputGain_ != nullptr) {
            input->setGain(engine_.inputGain_->value()); // it applies to blocks as they arrive
        }
        if (auto r = engine_.adoptAudioInput(std::move(input)); !r) {
            return std::unexpected(r.error());
        }
        feeder_ = std::make_unique<take::AudioFeeder>(*wav_, *capture_);
    }
    if (engine_.liveSonic_.running() && engine_.liveTimbre_) {
        engine_.liveTimbre_->setEnabled(true);
    }
    return {};
}

void TakePlayer::step() {
    const std::uint64_t frame = next_++;
    const std::int64_t now = take::frameNanos(frame, options_.rate);
    run_.nanos = now;
    run_.midi.clear();
    run_.osc.clear();
    if (frame == 0) {
        for (const nlohmann::json& p : take_.header.setup.value("pedals", nlohmann::json::array())) {
            run_.midi.push_back(controller(p.value("device", std::uint16_t{0}), p.value("channel", std::uint8_t{0}),
                                           kSustainController, 127));
        }
    }
    // An event takes effect on the first frame at or after its time.
    for (; nextEvent_ < events_.size() && events_[nextEvent_].nanos <= now; ++nextEvent_) {
        const Timed& timed = events_[nextEvent_];
        const take::TakeEvent& e = timed.event;
        if (e.kind == take::TakeEventKind::Midi) {
            control::MidiMessage m = e.midi;
            m.timestampNs = take::replayHostNs(timed.nanos);
            run_.midi.push_back(m);
        } else if (e.kind == take::TakeEventKind::Osc) {
            control::OscMessage m;
            m.address = std::string(e.textView());
            for (std::size_t i = 0; i < e.argCount; ++i) {
                m.args.emplace_back(e.args[i]);
            }
            run_.osc.push_back(std::move(m));
        } else if (e.kind == take::TakeEventKind::Tempo) {
            useTempo(e.position);
        } else if (e.kind == take::TakeEventKind::BeatMark) {
            engine_.markBeat(static_cast<int>(e.position));
        } else {
            switch (e.action) {
            case take::TransportAction::Play: playing_ = true; break;
            case take::TransportAction::Pause: playing_ = false; break;
            case take::TransportAction::Stop: playing_ = false; break;
            case take::TransportAction::Seek: break;
            case take::TransportAction::LoopOn:
            case take::TransportAction::LoopOff: continue;
            }
            positionBase_ = e.position;
            playingSince_ = timed.nanos;
        }
    }
    run_.position = positionBase_ + (playing_ ? static_cast<double>(now - playingSince_) * 1e-9 : 0.0);

    if (feeder_) {
        feeder_->advanceTo(take::samplesAt(now, wav_->sampleRate()), [this] {
            if (engine_.channels_) {
                engine_.channels_->pump();
            }
            engine_.runner_->pump();
        });
    }
    // Every parameter a message of this frame may write, taken before and after, as a held key is.
    std::vector<std::pair<params::IParameter*, std::shared_ptr<params::RunWrite>>> watched;
    const auto watch = [&](const std::string& path) {
        if (params::IParameter* p = engine_.params_.find(path); p != nullptr) {
            watched.emplace_back(p, engine_.runWrites_.before(*p));
            written_.insert(path);
        }
    };
    const control::ControlMap& map = engine_.controlHub_.activeMap();
    for (const auto* list : {&map.midi, &map.midiRig}) {
        for (const control::MidiBinding& b : *list) {
            if (!b.target.parameter.empty()) {
                watch(b.target.parameter);
            }
        }
    }
    for (const control::OscBinding& b : map.osc) {
        if (!b.target.parameter.empty()) {
            watch(b.target.parameter);
        }
    }
    for (const control::OscMessage& m : run_.osc) {
        if (const auto command = control::parseDirectOsc(m, map.oscPrefix);
            command && command->kind == control::DirectCommand::Kind::SetParameter) {
            watch(command->path);
        }
    }
    engine_.update(clock_->tick());
    for (const auto& [p, write] : watched) {
        write->last = params::baseOf(*p);
    }
}

Result<void> TakePlayer::seek(std::uint64_t frame) {
    frame = std::min(frame, frames_ - 1);
    if (!running_ || frame + 1 < next_) {
        stop();
        if (auto r = begin(); !r) {
            stop();
            // The copy may be all that is left of an unsaved edit.
            keepCopy_ = true;
            return fail("{} (the project as it was is in '{}')", r.error().message, projectCopy_.string());
        }
    }
    while (next_ <= frame) {
        step();
    }
    return {};
}

void TakePlayer::stop() {
    if (!running_) {
        return;
    }
    running_ = false;
    // Keys the take left down let go before the values go back, and what the release writes is the take's too.
    std::vector<std::pair<params::IParameter*, std::shared_ptr<params::RunWrite>>> watched;
    for (const std::string& path : written_) {
        if (params::IParameter* p = engine_.params_.find(path); p != nullptr) {
            watched.emplace_back(p, engine_.runWrites_.before(*p));
        }
    }
    engine_.controlHub_.releaseGates(engine_);
    for (const auto& [p, write] : watched) {
        write->last = params::baseOf(*p);
    }
    engine_.runWrites_.putBack(engine_.params_, written_);
    written_.clear();
    feeder_.reset();
    capture_ = nullptr;
    if (engine_.liveSonic_.running()) {
        engine_.liveSonic_.end();
        if (engine_.liveTimbre_) {
            engine_.liveTimbre_->setEnabled(false);
        }
        engine_.clock_.sonic.reset();
    }
    if (engine_.input_ != nullptr) {
        engine_.stopAudioInput();
        // Sources or main channels somebody set during the take stay as they set them.
        if (engine_.inputMain_ == takeMain_) {
            engine_.inputMain_ = mainBefore_;
        }
        if (engine_.inputSources_ == takeSources_) {
            engine_.setInputSources(sourcesBefore_);
        }
    }
    engine_.controlHub_.setPlayingMap(std::nullopt);
    engine_.takeRun_ = nullptr;
    engine_.controlHub_.deviceGeneration_ = ~0ull; // this machine's devices again
    engine_.controlHub_.mappingsChanged();
}

} // namespace avgen::app
