#include "app/take_player.hpp"

#include "app/take_recorder.hpp"
#include "app/engine.hpp"
#include "audio/audio_input.hpp"
#include "control/control_map.hpp"
#include "core/log.hpp"
#include "sonic/live.hpp"
#include "take/wav_file.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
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
            e.kind == take::TakeEventKind::BeatMark || e.kind == take::TakeEventKind::Set || e.kind == take::TakeEventKind::Look ||
            e.kind == take::TakeEventKind::Scene) {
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

void TakePlayer::restoreTempo() {
    engine_.tempoOverride_ = tempoBefore_;
    engine_.beatAnchor_ = anchorBefore_;
    if (engine_.beatAnchor_) {
        engine_.rebuildFeeds();
    }
    engine_.refreshTransport();
}

TakePlayer::~TakePlayer() {
    stop();
    if (opened_) {
        engine_.audioCameBack(audioBefore_);
        // Live input is on or off as it was: playing a take ends the input it ran on, the person's with it. No device is
        // opened here, and an input an edit switched on stays marked as one (ADR-3320).
        if (engine_.liveSonic_.running() != liveBefore_) {
            if (auto r = engine_.setLiveSonic(liveBefore_); !r) {
                log::warn("take: live input did not come back: {}", r.error().message);
            }
        }
        engine_.liveSonicFromEdit_ = liveFromEditBefore_;
        engine_.setTakeReplaying(false);
    }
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
    // Every project the take goes to is read and looked for now, not in the middle of playing.
    for (Timed& timed : player->events_) {
        if (timed.event.kind != take::TakeEventKind::Scene) {
            continue;
        }
        const std::filesystem::path kept = takeDir / std::filesystem::path(timed.event.textView()).filename();
        std::ifstream f(kept, std::ios::binary);
        const nlohmann::json doc = nlohmann::json::parse(f, nullptr, false);
        if (!doc.is_object() || !doc.contains("file") || !doc.contains("setup")) {
            return fail("the take switches projects and '{}' of it cannot be read", kept.filename().string());
        }
        Switch to;
        to.file = doc.value("file", std::string{});
        to.first = doc.value("first", false);
        to.setup = doc.at("setup");
        if (!to.first && !std::filesystem::exists(to.file, ec)) {
            return fail("the take switches to '{}', which is not there", to.file.stem().string());
        }
        timed.project = player->switches_.size();
        player->switches_.push_back(std::move(to));
    }
    if (player->take_.header.hasAudio()) {
        player->wav_ = std::make_unique<take::WavReader>();
        if (auto r = player->wav_->open(takeDir / take::kAudioFile); !r) {
            return std::unexpected(r.error());
        }
    }
    player->opened_ = true;
    player->liveBefore_ = engine.liveSonic_.running();
    player->liveFromEditBefore_ = engine.liveSonicFromEdit_;
    player->audioBefore_ = engine.audioPlace(); // before the take's input or another project takes its place
    engine.setTakeReplaying(true); // until the player goes, however it goes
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
    // Nothing of the clock this Mac was following; the take's count carries on from where it stood.
    hub.clock_.resumeAt({.running = setup.value("clockRunning", false),
                         .haveTick = setup.value("clockHaveTick", false),
                         .ticks = setup.value("clockTicks", std::uint64_t{0})});
    tempoBefore_ = engine_.tempoOverride_;
    anchorBefore_ = engine_.beatAnchor_;
    smoothingBefore_ = engine_.liveSonicSmoothing();
    renderTime_ = 0.0;
    away_ = false;
    applySetup(setup);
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
    // Where the running beat stood. Last: adopting the take's input above starts the beat over.
    engine_.clock_.live = {};
    if (const double beat = setup.value("beat", 0.0); beat > 0.0) {
        engine_.clock_.live.started = true;
        engine_.clock_.live.position = beat;
        engine_.clock_.live.lastPulsed = static_cast<std::int64_t>(beat);
    }
    engine_.clock_.live.markedBar = setup.value("markedBar", 0.0);
    return {};
}

void TakePlayer::applySetup(const nlohmann::json& setup) {
    if (options_.useTakeMappings && setup.contains("control")) {
        auto map = control::ControlMap::fromJson(setup.at("control"));
        if (map) {
            engine_.controlHub_.setPlayingMap(std::move(*map));
        } else {
            log::warn("take: its mappings cannot be read: {}", map.error().message);
        }
    }
    engine_.controlHub_.latchToggles(engine_, setup.value("toggles", std::vector<std::string>{}));
    if (setup.contains("tempo")) {
        useTempo(setup.value("tempo", 0.0));
    }

    // Where the knobs and toggles were. Recorded as the run's writes, so a save keeps the author's (ADR-3339).
    for (const auto& [path, values] : setup.value("values", nlohmann::json::object()).items()) {
        if (params::IParameter* p = engine_.params_.find(path); p != nullptr && values.is_array()) {
            const auto write = engine_.runWrites_.before(*p);
            params::setBaseOf(*p, values.get<std::vector<float>>());
            write->last = params::baseOf(*p);
            written_.insert(path);
        }
    }

    if (setup.contains("smoothing")) {
        engine_.setLiveSonicSmoothing(setup.value("smoothing", 1.0f));
    }

    // ADR-3392: the looks the take was played with, when it kept them; the pickers choose nothing. An older take's pickers
    // choose for themselves, the same way every time it plays.
    looks_.clear();
    const auto looks = setup.find("looks");
    engine_.lookPickers_.setRecorded(looks != setup.end() && looks->is_object());
    if (looks != setup.end() && looks->is_object()) {
        for (const auto& [name, look] : looks->items()) {
            if (const params::LookPickerSpec* spec = engine_.lookPickers_.spec(name); spec != nullptr && look.is_object()) {
                engine_.lookPickers_.showRecorded(name, spec->lookFromJson(look), 0.0f);
                if (const auto fades = setup.find("fades"); fades != setup.end() && fades->is_object() && fades->contains(name)) {
                    engine_.lookPickers_.resumeRecorded(name, fades->at(name));
                }
            }
        }
    }

    // Knobs that move a control channel and no parameter.
    for (const auto& [channel, value] : setup.value("controls", nlohmann::json::object()).items()) {
        if (value.is_number()) {
            engine_.controlSource().set(channel, value.get<float>());
        }
    }
}

// ADR-3392: one slot of a recorded look; the last one of it shows the whole.
void TakePlayer::showLook(const take::TakeEvent& e) {
    const std::string_view text = e.textView();
    const std::size_t a = text.find('\x1f');
    const std::size_t b = a == std::string_view::npos ? a : text.find('\x1f', a + 1);
    if (b == std::string_view::npos || e.argCount < 2) {
        return;
    }
    const std::string picker(text.substr(0, a));
    const std::string slot(text.substr(a + 1, b - a - 1));
    nlohmann::json& look = looks_[picker];
    if (e.argCount > 2) {
        look[slot] = e.args[2];
    } else {
        look[slot] = std::string(text.substr(b + 1));
    }
    if (e.args[1] < 0.5f) {
        if (const params::LookPickerSpec* spec = engine_.lookPickers_.spec(picker); spec != nullptr) {
            engine_.lookPickers_.showRecorded(picker, spec->lookFromJson(look), e.args[0]);
        }
        looks_.erase(picker);
    }
}

Result<void> TakePlayer::switchTo(const Switch& to) {
    engine_.controlHub_.releaseGates(engine_);
    if (!place_) {
        place_ = std::make_unique<Engine::ProjectPlace>(engine_.projectPlace());
    }
    if (!away_) {
        // Leaving the first project: what a person has done to it goes with the copy it comes back from.
        restoreTempo(); // the copy carries the person's tempo, not the take's
        if (auto r = engine_.writeProjectCopy(projectCopy_); !r) {
            return std::unexpected(r.error());
        }
        *place_ = engine_.projectPlace();
    }
    const bool wasSounding = engine_.liveSonic_.running();
    if (auto r = to.first ? engine_.returnTo(*place_, projectCopy_) : engine_.loadProject(to.file); !r) {
        return fail("the take switches to '{}', which did not open: {}", to.file.stem().string(), r.error().message);
    }
    away_ = !to.first;
    written_.clear();
    // The notes carry on across a switch, as they did: only a project that turns live input on or off changes it.
    const bool wanted = to.setup.value("liveSonic", engine_.projectIsLive());
    if (!wanted || !wasSounding) {
        if (engine_.liveSonic_.running()) {
            engine_.liveSonic_.end();
        }
        if (wanted) {
            engine_.liveSonic_.beginAt(take::kReplayOriginNs);
        }
        if (engine_.liveTimbre_) {
            engine_.liveTimbre_->setEnabled(wanted && engine_.input_ != nullptr);
        }
    }
    applySetup(to.setup);
    if (engine_.input_ != nullptr && engine_.inputGain_ != nullptr) {
        engine_.input_->setGain(engine_.inputGain_->value());
    }
    return {};
}

Result<void> TakePlayer::step() {
    const std::uint64_t frame = next_++;
    const std::int64_t now = take::frameNanos(frame, options_.rate);
    run_.nanos = now;
    run_.midi.clear();
    run_.osc.clear();
    // A switch of project due this frame is made first; what was moved in the old one before it goes with it.
    std::size_t lastSwitch = 0;
    for (std::size_t i = nextEvent_; i < events_.size() && events_[i].nanos <= now; ++i) {
        if (events_[i].event.kind == take::TakeEventKind::Scene) {
            lastSwitch = i + 1;
        }
    }
    if (lastSwitch != 0) {
        if (auto r = switchTo(switches_[events_[lastSwitch - 1].project]); !r) {
            return r;
        }
    }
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
        } else if (e.kind == take::TakeEventKind::Scene) {
            continue;
        } else if (e.kind == take::TakeEventKind::Set && nextEvent_ + 1 < lastSwitch) {
            continue;
        } else if (e.kind == take::TakeEventKind::Set) {
            const std::vector<float> values(e.args.begin(), e.args.begin() + e.argCount);
            if (e.textView() == kSmoothingPath) {
                if (!values.empty()) {
                    engine_.setLiveSonicSmoothing(values.front());
                }
            } else if (params::IParameter* p = engine_.params_.find(std::string(e.textView())); p != nullptr) {
                const auto write = engine_.runWrites_.before(*p);
                params::setBaseOf(*p, values);
                write->last = params::baseOf(*p);
                written_.insert(p->path());
            }
        } else if (e.kind == take::TakeEventKind::Look) {
            if (nextEvent_ + 1 >= lastSwitch) {
                showLook(e);
            }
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
    // The frame's time, as the live app decides it: the song's second while the transport plays, and on from there when
    // it does not. A jump (the take's seek, or another project) resynchronises the engine as it did that night.
    FrameTime time = clock_->tick();
    const double dt = static_cast<double>(options_.rate.denominator) / options_.rate.numerator;
    const double next = frame == 0 ? 0.0 : renderTime_ + dt;
    renderTime_ = playing_ || frame == 0 ? run_.position : next;
    if (lastSwitch != 0 || std::abs(renderTime_ - next) > 0.25) {
        engine_.seekSeconds(renderTime_);
    }
    time.renderTime = renderTime_;
    time_ = time;
    engine_.update(time);
    for (const auto& [p, write] : watched) {
        write->last = params::baseOf(*p);
    }
    return {};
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
        if (auto r = step(); !r) {
            stop();
            return r;
        }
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
    if (away_) {
        written_.clear(); // the other project is left as it is: the first is loaded again below
    }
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
    engine_.setLiveSonicSmoothing(smoothingBefore_);
    if (!away_) {
        restoreTempo(); // away: the copy that is loaded below has it
    }
    engine_.controlHub_.clockSlot_.reset(); // it named one of the take's devices
    engine_.controlHub_.clock_.reset();     // and the take's count
    engine_.controlHub_.setPlayingMap(std::nullopt);
    engine_.takeRun_ = nullptr;
    engine_.lookPickers_.setRecorded(false);
    engine_.controlHub_.deviceGeneration_ = ~0ull; // this machine's devices again
    engine_.controlHub_.mappingsChanged();
    if (away_) {
        away_ = false;
        if (auto r = engine_.returnTo(*place_, projectCopy_); !r) {
            keepCopy_ = true;
            log::warn("take: the project did not open again: {} (it is in '{}')", r.error().message,
                      projectCopy_.string());
        }
    }
}

} // namespace avgen::app
