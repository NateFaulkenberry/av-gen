#include "app/rehearsal.hpp"

#include "app/engine.hpp"
#include "app/offline_engine.hpp"
#include "assets/image.hpp"
#include "control/control_map.hpp"
#include "control/midi.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "take/replay_input.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace avgen::app {

using nlohmann::json;

// ---- the made-up playing -----------------------------------------------------------------------------------------

RehearsalInput::RehearsalInput(std::vector<RehearsalEvent> events) : events_(std::move(events)) {
    std::stable_sort(events_.begin(), events_.end(),
                     [](const RehearsalEvent& a, const RehearsalEvent& b) { return a.at < b.at; });
}

void RehearsalInput::install(Engine& engine, std::shared_ptr<RehearsalInput> input) {
    // The copy has no keyboard, so a mapping learned from one takes these notes too.
    control::ControlMap& map = engine.control().map();
    for (auto* list : {&map.midi, &map.midiRig}) {
        for (control::MidiBinding& b : *list) {
            b.device.clear();
            b.source = "*";
        }
    }
    engine.control().mappingsChanged();
    engine.takeRun_ = &input->run_;
    if (engine.projectIsLive()) {
        engine.liveSonic_.beginAt(take::kReplayOriginNs);
    }
    engine.beforeFrame_ = [&engine, input](double seconds) { input->advance(engine, seconds); };
}

void RehearsalInput::advance(Engine& engine, double seconds) {
    run_.midi.clear();
    if (seconds < last_ - 1e-9) {
        next_ = 0;
        engine.controlHub_.releaseGates(engine);
        if (engine.liveSonic_.running()) {
            engine.liveSonic_.beginAt(take::kReplayOriginNs);
        }
    } else if (seconds - last_ > 0.1) {
        return; // a look ahead, not playing: the renderer asks what a later instant needs
    }
    last_ = seconds;
    run_.nanos = std::llround(seconds * 1e9);
    run_.position = seconds;
    for (; next_ < events_.size() && events_[next_].at <= seconds + 1e-9; ++next_) {
        const RehearsalEvent& e = events_[next_];
        control::MidiMessage m;
        m.kind = (e.status & 0xF0) == 0x90   ? control::MidiKind::NoteOn
                 : (e.status & 0xF0) == 0x80 ? control::MidiKind::NoteOff
                                             : control::MidiKind::ControlChange;
        m.channel = e.status & 0x0F;
        m.data1 = e.data1;
        m.data2 = e.data2;
        m.timestampNs = take::replayHostNs(std::llround(e.at * 1e9));
        run_.midi.push_back(m);
    }
}

// ---- memory and pictures -----------------------------------------------------------------------------------------

namespace {
std::atomic<std::uint64_t> gAvailableForTest{0};
}

void setRehearsalAvailableMemoryForTest(std::uint64_t bytes) { gAvailableForTest = bytes; }

std::uint64_t availableMemoryBytes() {
    if (const std::uint64_t forced = gAvailableForTest.load(); forced != 0) {
        return forced;
    }
#if defined(__APPLE__)
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count) ==
        KERN_SUCCESS) {
        const std::uint64_t pages = static_cast<std::uint64_t>(stats.free_count) + stats.inactive_count +
                                    stats.purgeable_count;
        return pages * static_cast<std::uint64_t>(vm_kernel_page_size);
    }
#endif
    return ~0ull; // not known: do not refuse
}

Result<double> pictureDifference(const std::filesystem::path& a, const std::filesystem::path& b) {
    auto first = assets::loadImage(a, false);
    if (!first) {
        return std::unexpected(first.error());
    }
    auto second = assets::loadImage(b, false);
    if (!second) {
        return std::unexpected(second.error());
    }
    if (first->width != second->width || first->height != second->height || first->data.size() != second->data.size() ||
        first->bytesPerPixel() != 4 || first->data.empty()) {
        return fail("the two pictures cannot be compared");
    }
    std::size_t differing = 0;
    for (std::size_t i = 0; i + 3 < first->data.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            if (std::abs(static_cast<int>(first->data[i + c]) - static_cast<int>(second->data[i + c])) > 8) {
                ++differing;
                break;
            }
        }
    }
    return static_cast<double>(differing) / static_cast<double>(first->data.size() / 4);
}

std::future<ComparedPictures> comparePictures(std::filesystem::path with, std::filesystem::path without,
                                              std::filesystem::path beside) {
    return std::async(std::launch::async, [with = std::move(with), without = std::move(without),
                                           beside = std::move(beside)] {
        ComparedPictures out;
        out.ranOn = std::this_thread::get_id();
        std::error_code ec;
        std::filesystem::create_directories(beside.parent_path(), ec);
        std::filesystem::copy_file(without, beside, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            out.error = "the picture without the notes could not be written";
            return out;
        }
        if (const auto share = pictureDifference(with, without)) {
            out.differing = *share;
        }
        return out;
    });
}

// ---- the analysis ------------------------------------------------------------------------------------------------

namespace {

constexpr double kFps = kRehearsalFps;
constexpr double kLeadSeconds = 0.5;
constexpr double kMoved = 0.05; // of an output's full value
constexpr double kWeak = 0.40;
constexpr std::size_t kListed = 16;

struct Played {
    int note = 0;
    int velocity = 64;
    double at = 0.0;
    double length = 0.15;
    int sweepKey = -1;  // index in the sweep
    int retrigger = -1; // the second note of a held pair
};

struct Phrase {
    std::vector<Played> notes;
    std::vector<RehearsalEvent> events;
    std::vector<std::pair<int, int>> pairs; // held pairs, and when the second goes down
    std::vector<double> pairAt;
    std::vector<int> keys; // the sweep's, ascending
    double seconds = 0.0;
    void note(Played p) {
        events.push_back({p.at, 0x90, static_cast<std::uint8_t>(p.note), static_cast<std::uint8_t>(p.velocity)});
        events.push_back({p.at + p.length, 0x80, static_cast<std::uint8_t>(p.note), 0});
        seconds = std::max(seconds, p.at + p.length + 1.0);
        notes.push_back(p);
    }
};

// One thing whose value shows a reaction: a route's output, or a parameter a key writes itself.
struct Output {
    int route = -1; // else `target`'s parameter
    int target = -1;
    double full = 0.0; // 0: not comparable
    std::string source, path;
};

struct Target {
    std::string path;
    int component = -1;
};

struct Watch {
    std::vector<Output> outputs;
    std::vector<Target> targets;
    [[nodiscard]] int target(const std::string& path, int component) {
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (targets[i].path == path && targets[i].component == component) {
                return static_cast<int>(i);
            }
        }
        targets.push_back({path, component});
        return static_cast<int>(targets.size() - 1);
    }
};

struct Trace {
    std::vector<std::vector<float>> outputs; // by output, by frame
    std::vector<std::vector<float>> targets; // by target component, by frame
    std::vector<int> componentOf;            // the target of each row of `targets`
};

bool played(const std::string& source) {
    return source.starts_with("macro.") || source.starts_with("control.") || source.starts_with("notes.");
}

bool isNote(const control::MidiBinding& b) {
    return b.kind == control::MidiBindKind::Note || b.kind == control::MidiBindKind::NoteEvent;
}

std::vector<const control::MidiBinding*> activeBindings(Engine& engine) {
    std::vector<const control::MidiBinding*> out;
    for (const auto& r : control::resolveMidiMappings(engine.control().activeMap(), engine.midiSceneKey())) {
        if (r.state == control::MidiMappingState::Active) {
            out.push_back(r.binding);
        }
    }
    return out;
}

double fullOf(const params::ModRoute& route) {
    if (route.chain.integrate) {
        return 0.0; // it accumulates: there is no full value
    }
    params::ProcessorChain::State state;
    double best = 0.0;
    for (int i = 0; i < 1800; ++i) {
        best = std::max(best, std::abs(static_cast<double>(route.chain.process(1.0f, false, 1.0 / kFps, state)) *
                                       route.amount));
    }
    return best;
}

Watch watchOf(Engine& engine) {
    Watch watch;
    const auto& routes = engine.modulator().routes();
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (!r.enabled || !played(r.source) || engine.params().find(r.target) == nullptr) {
            continue;
        }
        watch.outputs.push_back({static_cast<int>(i), watch.target(r.target, r.component), fullOf(r), r.source, r.target});
    }
    for (const control::MidiBinding* b : activeBindings(engine)) {
        const std::string& path = b->target.parameter;
        if (path.empty() || path.starts_with("macros/") || engine.params().find(path) == nullptr) {
            continue; // a knob that routes read is judged by the routes
        }
        const bool seen = std::any_of(watch.outputs.begin(), watch.outputs.end(),
                                      [&](const Output& o) { return o.route < 0 && o.path == path; });
        if (!seen) {
            watch.outputs.push_back({-1, watch.target(path, b->target.component),
                                     std::abs(static_cast<double>(b->target.max - b->target.min)), "midi", path});
        }
    }
    return watch;
}

Result<Trace> run(const std::filesystem::path& project, const Phrase& phrase, const std::vector<RehearsalEvent>& events,
                  Watch& watch, bool fillWatch, std::unique_ptr<Engine>& engine, const std::atomic<bool>* stop) {
    const auto stopped = [&] { return stop != nullptr && stop->load(); };
    engine.reset(); // the other copy goes first
    if (stopped()) {
        return fail("the rehearsal was stopped");
    }
    auto made = makeOfflineRenderEngine(project);
    if (!made) {
        return std::unexpected(made.error());
    }
    engine = std::move(*made);
    RehearsalInput::install(*engine, std::make_shared<RehearsalInput>(events));
    if (fillWatch) {
        watch = watchOf(*engine);
    }
    std::vector<params::IParameter*> targets;
    Trace trace;
    for (std::size_t t = 0; t < watch.targets.size(); ++t) {
        params::IParameter* p = engine->params().find(watch.targets[t].path);
        if (p == nullptr) {
            return fail("the two copies of the project differ");
        }
        targets.push_back(p);
    }
    const auto frames = static_cast<std::size_t>(std::ceil(phrase.seconds * kFps)) + 1;
    trace.outputs.assign(watch.outputs.size(), std::vector<float>(frames, 0.0f));
    for (std::size_t t = 0; t < targets.size(); ++t) {
        const int only = watch.targets[t].component;
        for (std::size_t c = 0; c < targets[t]->componentCount(); ++c) {
            if (only < 0 || static_cast<std::size_t>(only) == c) {
                trace.targets.emplace_back(frames, 0.0f);
                trace.componentOf.push_back(static_cast<int>(t));
            }
        }
    }
    FixedStepClock clock(kFps);
    for (std::size_t f = 0; f < frames; ++f) {
        if (stopped()) {
            return fail("the rehearsal was stopped");
        }
        engine->update(engine->tick(clock));
        const auto& routes = engine->modulator().routes();
        for (std::size_t o = 0; o < watch.outputs.size(); ++o) {
            const Output& out = watch.outputs[o];
            if (out.route >= 0) {
                trace.outputs[o][f] = static_cast<std::size_t>(out.route) < routes.size()
                                          ? routes[static_cast<std::size_t>(out.route)].lastOutput
                                          : 0.0f;
            } else {
                const Target& t = watch.targets[static_cast<std::size_t>(out.target)];
                trace.outputs[o][f] = targets[static_cast<std::size_t>(out.target)]->finalComponent(
                    static_cast<std::size_t>(std::max(t.component, 0)));
            }
        }
        std::size_t row = 0;
        for (std::size_t t = 0; t < targets.size(); ++t) {
            const int only = watch.targets[t].component;
            for (std::size_t c = 0; c < targets[t]->componentCount(); ++c) {
                if (only < 0 || static_cast<std::size_t>(only) == c) {
                    trace.targets[row++][f] = targets[t]->finalComponent(c);
                }
            }
        }
    }
    return trace;
}

// The keys a sweep presses and the pairs it holds, from the project's own mappings.
void sweepOf(Engine& engine, int velocity, double length, Phrase& phrase) {
    std::set<int> keys;
    std::vector<std::pair<int, int>> pairs;
    std::map<std::string, int> keyOfKnob; // "macro.x" -> a key that sets it
    for (const control::MidiBinding* b : activeBindings(engine)) {
        if (!isNote(*b) || b->number < 0) {
            continue;
        }
        const int top = std::max(b->number, b->numberHigh);
        for (int n = b->number; n <= std::min(top, 127); ++n) {
            keys.insert(n);
        }
        if (top > b->number && b->kind == control::MidiBindKind::Note) {
            pairs.emplace_back(b->number, b->number + 1); // a knob several keys share
        }
        if (b->target.parameter.starts_with("macros/")) {
            keyOfKnob.emplace("macro." + b->target.parameter.substr(7), b->number);
        }
    }
    std::map<std::string, std::vector<int>> into; // the keys whose routes take the higher of them on one target
    for (const params::ModRoute& r : engine.modulator().routes()) {
        if (const auto k = keyOfKnob.find(r.source); r.enabled && r.op == params::ModOp::Max && k != keyOfKnob.end()) {
            into[r.target].push_back(k->second);
        }
    }
    for (const auto& [target, list] : into) {
        if (list.size() > 1 && list[0] != list[1]) {
            pairs.emplace_back(list[0], list[1]);
        }
    }
    std::sort(pairs.begin(), pairs.end());
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    pairs.resize(std::min<std::size_t>(pairs.size(), 12));
    phrase.keys.assign(keys.begin(), keys.end());
    double at = kLeadSeconds;
    for (std::size_t i = 0; i < phrase.keys.size() && at + 1.0 <= kRehearsalMaxSeconds; ++i, at += 1.0) {
        phrase.note({phrase.keys[i], velocity, at, length, static_cast<int>(i), -1});
    }
    for (std::size_t i = 0; i < pairs.size() && at + 2.0 <= kRehearsalMaxSeconds; ++i, at += 2.0) {
        phrase.note({pairs[i].first, velocity, at, 1.0, -1, -1});
        phrase.note({pairs[i].second, velocity, at + 0.5, 0.5, -1, static_cast<int>(phrase.pairs.size())});
        phrase.pairs.push_back(pairs[i]);
        phrase.pairAt.push_back(at + 0.5);
    }
}

Result<Phrase> phraseOf(const json& request) {
    Phrase phrase;
    double at = kLeadSeconds;
    for (const json& n : request.value("notes", json::array())) {
        Played p;
        p.note = n.value("note", 60);
        p.velocity = n.value("velocity", 64);
        p.length = n.value("length", 0.15);
        p.at = n.contains("at") ? kLeadSeconds + n.at("at").get<double>() : at;
        if (p.note < 0 || p.note > 127 || p.velocity < 1 || p.velocity > 127 || !(p.length > 0.0) || p.at < kLeadSeconds ||
            p.at + p.length > kRehearsalMaxSeconds) {
            return fail("a note is 0 to 127 at velocity 1 to 127, starting and ending within {} s", kRehearsalMaxSeconds);
        }
        at = p.at + 1.0;
        phrase.note(p);
    }
    for (const json& k : request.value("knobs", json::array())) {
        const double when = kLeadSeconds + k.value("at", 0.0);
        const int number = k.value("number", -1);
        const int value = k.value("value", -1);
        if (number < 0 || number > 127 || value < 0 || value > 127 || when < kLeadSeconds || when > kRehearsalMaxSeconds) {
            return fail("a knob is a controller number and a value, 0 to 127, within {} s", kRehearsalMaxSeconds);
        }
        phrase.events.push_back(
            {when - 0.05, 0xB0, static_cast<std::uint8_t>(number), static_cast<std::uint8_t>(value)});
        phrase.seconds = std::max(phrase.seconds, when + 1.0);
    }
    return phrase;
}

double round2(double x) { return std::round(x * 100.0) / 100.0; }

template <class T>
json listed(const std::vector<T>& all, std::size_t most = kListed) {
    json out = json::array();
    for (std::size_t i = 0; i < std::min(all.size(), most); ++i) {
        out.push_back(all[i]);
    }
    return out;
}

} // namespace

Result<RehearsalReport> analyseRehearsal(const std::filesystem::path& project, const json& request,
                                         const std::atomic<bool>* stop) {
    const bool sweep = request.contains("sweep") && request.at("sweep") != json(false);
    auto phrase = phraseOf(sweep ? json::object() : request);
    if (!phrase) {
        return std::unexpected(phrase.error());
    }
    if (availableMemoryBytes() < kRehearsalMemoryBytes) {
        return fail("not enough free memory to rehearse: a second copy of the project needs about {} GB and {} GB is free. "
                    "Close other large programs, or rehearse later",
                    kRehearsalMemoryBytes >> 30, availableMemoryBytes() >> 30);
    }
    std::unique_ptr<Engine> engine;
    Watch watch;
    if (sweep) {
        // The keys come from the copy itself, so it is loaded once to read them.
        auto made = makeOfflineRenderEngine(project);
        if (!made) {
            return std::unexpected(made.error());
        }
        const json& options = request.at("sweep");
        const int velocity = options.is_object() ? options.value("velocity", 64) : 64;
        const double length = options.is_object() ? options.value("length", 0.15) : 0.15;
        if (velocity < 1 || velocity > 127 || !(length > 0.0) || length > 0.8) {
            return fail("a sweep's velocity is 1 to 127 and its length at most 0.8 s");
        }
        sweepOf(**made, velocity, length, *phrase);
        if (phrase->keys.empty()) {
            return fail("no key is mapped to anything, so there is nothing to sweep");
        }
    }
    if (phrase->events.empty()) {
        return fail("give `notes` or `knobs` to play, or `sweep: true`");
    }
    auto with = run(project, *phrase, phrase->events, watch, true, engine, stop);
    if (!with) {
        return std::unexpected(with.error());
    }
    auto rest = run(project, *phrase, {}, watch, false, engine, stop);
    if (!rest) {
        return std::unexpected(rest.error());
    }
    const std::size_t notJudged = static_cast<std::size_t>(
        std::count_if(engine->modulator().routes().begin(), engine->modulator().routes().end(),
                      [](const params::ModRoute& r) { return r.enabled && !played(r.source); }));
    engine.reset();

    const std::size_t outputs = watch.outputs.size();
    const std::size_t frames = with->outputs.empty()
                                   ? static_cast<std::size_t>(std::ceil(phrase->seconds * kFps)) + 1
                                   : with->outputs.front().size();
    // How far each output is from rest, and what counts as having moved.
    std::vector<std::vector<float>> d(outputs, std::vector<float>(frames, 0.0f));
    std::vector<double> threshold(outputs, 1e-4);
    for (std::size_t o = 0; o < outputs; ++o) {
        for (std::size_t f = 0; f < frames; ++f) {
            d[o][f] = std::abs(with->outputs[o][f] - rest->outputs[o][f]);
        }
        if (watch.outputs[o].full > 0.0) {
            threshold[o] = kMoved * watch.outputs[o].full;
        }
    }

    RehearsalReport out;
    json& report = out.report;
    report = json{{"played", json{{"notes", phrase->notes.size()}, {"seconds", round2(phrase->seconds - kLeadSeconds)}}},
                  {"judged", outputs}};

    // Each note.
    struct NoteResult {
        std::size_t index = 0;
        double peak = 0.0;
        int firstMs = -1;
        std::set<int> moved;
    };
    std::vector<NoteResult> results;
    for (std::size_t i = 0; i < phrase->notes.size(); ++i) {
        const Played& note = phrase->notes[i];
        NoteResult r;
        r.index = i;
        const auto f0 = static_cast<std::size_t>(std::ceil(note.at * kFps - 1e-6));
        auto end = f0 + static_cast<std::size_t>((note.length + 0.85) * kFps);
        for (const Played& other : phrase->notes) {
            if (other.at > note.at + 1e-6) {
                end = std::min(end, static_cast<std::size_t>(std::ceil(other.at * kFps - 1e-6)) - 1);
            }
        }
        end = std::min(std::max(end, f0 + 2), frames - 1);
        for (std::size_t o = 0; o < outputs; ++o) {
            const double base = f0 > 0 ? d[o][f0 - 1] : 0.0;
            double rise = 0.0;
            int first = -1;
            for (std::size_t f = f0; f <= end; ++f) {
                rise = std::max(rise, d[o][f] - base);
                if (first < 0 && d[o][f] - base > threshold[o]) {
                    first = static_cast<int>(std::llround(static_cast<double>(f - f0) * 1000.0 / kFps));
                }
            }
            if (first < 0) {
                continue;
            }
            r.moved.insert(watch.outputs[o].target);
            r.peak = std::max(r.peak, watch.outputs[o].full > 0.0 ? rise / watch.outputs[o].full : 1.0);
            r.firstMs = r.firstMs < 0 ? first : std::min(r.firstMs, first);
        }
        results.push_back(std::move(r));
    }
    const auto row = [&](const NoteResult& r) {
        const Played& note = phrase->notes[r.index];
        return json{{"note", note.note},
                    {"velocity", note.velocity},
                    {"at", round2(note.at - kLeadSeconds)},
                    {"firstResponseMs", r.firstMs < 0 ? json(nullptr) : json(r.firstMs)},
                    {"percent", std::llround(r.peak * 100.0)},
                    {"changed", r.moved.empty() ? "nothing changed" : fmt::format("{} target(s)", r.moved.size())}};
    };

    if (sweep) {
        std::vector<int> dead;
        std::vector<NoteResult> weak;
        std::map<int, std::set<int>> moved;
        for (const NoteResult& r : results) {
            const Played& note = phrase->notes[r.index];
            if (note.sweepKey < 0) {
                continue;
            }
            moved[note.note] = r.moved;
            if (r.moved.empty()) {
                dead.push_back(note.note);
            } else if (r.peak < kWeak) {
                weak.push_back(r);
            }
        }
        std::sort(weak.begin(), weak.end(), [](const NoteResult& a, const NoteResult& b) { return a.peak < b.peak; });
        json worst = json::array();
        for (std::size_t i = 0; i < std::min<std::size_t>(weak.size(), 8); ++i) {
            worst.push_back(json{{"note", phrase->notes[weak[i].index].note},
                                 {"percent", std::llround(weak[i].peak * 100.0)}});
        }
        std::vector<json> same;
        for (auto it = moved.begin(); it != moved.end(); ++it) {
            if (const auto next = std::next(it);
                next != moved.end() && !it->second.empty() && it->second == next->second) {
                same.push_back(json::array({it->first, next->first}));
            }
        }
        // A second key while the first is held: does anything answer it at once?
        std::vector<json> silent;
        for (std::size_t p = 0; p < phrase->pairs.size(); ++p) {
            const auto fb = static_cast<std::size_t>(std::ceil(phrase->pairAt[p] * kFps - 1e-6));
            if (fb < 4 || fb + 2 >= frames) {
                continue;
            }
            bool answered = false;
            for (std::size_t t = 0; t < with->targets.size() && !answered; ++t) {
                const auto delta = [&](std::size_t f) { return with->targets[t][f] - rest->targets[t][f]; };
                double range = 0.0;
                for (std::size_t f = 0; f < frames; ++f) {
                    range = std::max(range, static_cast<double>(std::abs(delta(f))));
                }
                const double after = std::abs(delta(fb + 2) - delta(fb - 1));
                const double before = std::abs(delta(fb - 1) - delta(fb - 4));
                answered = range > 1e-6 && after - before > kMoved * range;
            }
            if (!answered) {
                silent.push_back(json::array({phrase->pairs[p].first, phrase->pairs[p].second}));
            }
        }
        const std::size_t tested = moved.size();
        report["keys"] = json{{"mapped", phrase->keys.size()},
                              {"tested", tested},
                              {"dead", json{{"count", dead.size()}, {"notes", listed(dead)}}},
                              {"weak", json{{"count", weak.size()}, {"worst", std::move(worst)}}},
                              {"sameAsNeighbour", json{{"count", same.size()}, {"pairs", listed(same, 8)}}},
                              {"silentSecondKey", json{{"tried", phrase->pairs.size()},
                                                       {"count", silent.size()},
                                                       {"pairs", listed(silent, 8)}}}};
    } else {
        std::size_t nothing = 0, weakCount = 0;
        int slowest = 0;
        for (const NoteResult& r : results) {
            nothing += r.moved.empty() ? 1 : 0;
            weakCount += !r.moved.empty() && r.peak < kWeak ? 1 : 0;
            slowest = std::max(slowest, r.firstMs);
        }
        json rows = json::array();
        for (std::size_t i = 0; i < std::min(results.size(), kListed); ++i) {
            rows.push_back(row(results[i]));
        }
        report["notes"] = json{{"nothingChanged", nothing},
                               {"weak", weakCount},
                               {"slowestFirstResponseMs", slowest},
                               {"rows", std::move(rows)}};
    }

    // Targets nothing moved.
    std::vector<std::string> never;
    std::vector<char> movedTarget(watch.targets.size(), 0);
    for (std::size_t t = 0; t < with->targets.size(); ++t) {
        for (std::size_t f = 0; f < frames; ++f) {
            if (std::abs(with->targets[t][f] - rest->targets[t][f]) > 1e-6f) {
                movedTarget[static_cast<std::size_t>(with->componentOf[t])] = 1;
                break;
            }
        }
    }
    for (std::size_t t = 0; t < watch.targets.size(); ++t) {
        if (movedTarget[t] == 0) {
            never.push_back(watch.targets[t].path);
        }
    }
    report["neverMoved"] = json{{"count", never.size()}, {"targets", listed(never, 12)}};

    // The routes and the strongest moment.
    json routes = json::array();
    std::vector<double> score(frames, 0.0);
    for (std::size_t o = 0; o < outputs; ++o) {
        const Output& output = watch.outputs[o];
        const auto peak = std::max_element(d[o].begin(), d[o].end());
        routes.push_back(json{
            {"source", output.source},
            {"target", output.path},
            {"peak", static_cast<double>(*peak)},
            {"full", output.full > 0.0 ? json(output.full) : json(nullptr)},
            {"percent", output.full > 0.0 ? json(std::llround(*peak / output.full * 100.0)) : json(nullptr)},
            {"at", round2(static_cast<double>(peak - d[o].begin()) / kFps - kLeadSeconds)}});
        for (std::size_t f = 0; f < frames; ++f) {
            if (d[o][f] > threshold[o]) {
                score[f] += 1.0 + 0.001 * std::min(1.0, output.full > 0.0 ? d[o][f] / output.full : 1.0);
            }
        }
    }
    if (request.value("details", false)) {
        json rows = json::array();
        for (const NoteResult& r : results) {
            rows.push_back(row(r));
        }
        report["details"] = json{{"routes", std::move(routes)}, {"notes", std::move(rows)}};
    } else if (!sweep) {
        report["routes"] = listed(std::vector<json>(routes.begin(), routes.end()), 24);
    }
    json cannot = json::array();
    if (notJudged > 0) {
        cannot.push_back(fmt::format("{} route(s) from sound or other signals: a rehearsal plays no sound", notJudged));
    }
    cannot.push_back("a controller layout kept on this computer, and how real hardware feels");
    report["notJudged"] = std::move(cannot);

    const auto strongest = std::max_element(score.begin(), score.end());
    if (strongest != score.end() && *strongest > 0.0) {
        const double moment = static_cast<double>(strongest - score.begin()) / kFps;
        report["strongestAt"] = round2(moment - kLeadSeconds);
        // Only the playing round it, so the picture is a few seconds' drawing wherever the moment is.
        const double from = std::max(0.0, moment - 2.0);
        const double shift = from > 0.0 ? kLeadSeconds - from : 0.0;
        for (const Played& note : phrase->notes) {
            if (note.at <= moment && note.at + note.length >= from) {
                const double on = std::max(note.at, from) + shift;
                out.captureEvents.push_back(
                    {on, 0x90, static_cast<std::uint8_t>(note.note), static_cast<std::uint8_t>(note.velocity)});
                out.captureEvents.push_back({note.at + note.length + shift, 0x80, static_cast<std::uint8_t>(note.note), 0});
            }
        }
        for (const RehearsalEvent& e : phrase->events) {
            if ((e.status & 0xF0) == 0xB0 && e.at <= moment) {
                out.captureEvents.push_back({std::max(0.0, e.at + shift), e.status, e.data1, e.data2});
            }
        }
        out.captureSeconds = moment + shift;
    }
    return out;
}

} // namespace avgen::app
