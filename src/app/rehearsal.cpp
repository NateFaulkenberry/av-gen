#include "app/rehearsal.hpp"

#include "app/rehearsal_reach.hpp"

#include "app/engine.hpp"
#include "analysis/analysis_runner.hpp"
#include "analysis/channel_analysis.hpp"
#include "app/offline_engine.hpp"
#include "audio/audio_input.hpp"
#include "assets/image.hpp"
#include "control/control_map.hpp"
#include "control/midi.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "take/replay_input.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace avgen::app {

using nlohmann::json;

// ---- the made-up playing -----------------------------------------------------------------------------------------

RehearsalInput::RehearsalInput(std::vector<RehearsalEvent> events, std::shared_ptr<const RehearsalSound> sound,
                               double soundStart)
    : events_(std::move(events)), sound_(std::move(sound)), soundStart_(soundStart) {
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
    if (engine.performsLive()) { // ADR-3444
        engine.liveSonic_.beginAt(take::kReplayOriginNs);
        if (input->sound_ != nullptr) {
            // The sound arrives where a replayed take's does: a capture backend that opens no device, stepped by the
            // frame rather than by a thread.
            auto backend = std::make_unique<take::TakeCapture>(input->sound_->sampleRate, input->sound_->channels);
            take::TakeCapture* capture = backend.get();
            auto live = std::make_unique<audio::AudioInput>();
            live->setSources(engine.inputSources_);
            live->setMainChannels(engine.inputMain_);
            if (!live->openBackend(std::move(backend))) {
                log::warn("rehearsal: the sound could not be opened");
            } else {
                if (engine.inputGain_ != nullptr) {
                    live->setGain(engine.inputGain_->value());
                }
                if (engine.adoptAudioInput(std::move(live))) {
                    input->capture_ = capture;
                }
            }
        }
    }
    engine.beforeFrame_ = [&engine, input](double seconds) { input->advance(engine, seconds); };
}

void RehearsalInput::advance(Engine& engine, double seconds) {
    run_.midi.clear();
    if (seconds < last_ - 1e-9) {
        next_ = 0;
        fed_ = 0;
        engine.controlHub_.releaseGates(engine);
        if (engine.liveSonic_.running()) {
            engine.liveSonic_.beginAt(take::kReplayOriginNs);
        }
        engine.clock_.chord = {}; // ADR-3421: nothing has been played yet
    } else if (seconds - last_ > 0.15) {
        return; // a look ahead, not playing: the renderer asks what a later instant needs
    }
    last_ = seconds;
    run_.nanos = std::llround(seconds * 1e9);
    run_.position = seconds;
    for (; next_ < events_.size() && events_[next_].at <= seconds + 1e-9; ++next_) {
        const RehearsalEvent& e = events_[next_];
        control::MidiMessage m;
        const int status = e.status & 0xF0;
        m.kind = status == 0x90   ? control::MidiKind::NoteOn
                 : status == 0x80 ? control::MidiKind::NoteOff
                 : status == 0xE0 ? control::MidiKind::PitchBend
                 : status == 0xD0 ? control::MidiKind::ChannelPressure
                                  : control::MidiKind::ControlChange;
        m.channel = e.status & 0x0F;
        m.data1 = e.data1;
        m.data2 = e.data2;
        if (status == 0xE0) {
            m.value14 = static_cast<std::uint16_t>(e.data1 | (e.data2 << 7));
        }
        m.timestampNs = take::replayHostNs(std::llround(e.at * 1e9));
        run_.midi.push_back(m);
    }
    hear(engine);
}

void RehearsalInput::hear(Engine& engine) {
    if (capture_ == nullptr) {
        return;
    }
    const std::uint64_t length = sound_->frames();
    const auto start = static_cast<std::uint64_t>(std::llround(std::max(soundStart_, 0.0) * sound_->sampleRate));
    const std::uint64_t target = take::samplesAt(run_.nanos, sound_->sampleRate);
    while (fed_ < target && length > 0) {
        const std::uint64_t at = (start + fed_) % length;
        const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            {take::TakeCapture::kBlockFrames, target - fed_, length - at}));
        capture_->deliver(sound_->samples.data() + at * sound_->channels, n);
        fed_ += n;
        if (engine.channels_) {
            engine.channels_->pump();
        }
        engine.runner_->pump();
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

namespace {

constexpr int kNearWhite = 240;   // of 255, in every channel
constexpr double kUnseen = 0.0005; // a change in fewer pixels than this is one nobody sees
constexpr double kFlash = 20.0;    // of 255: how much the whole picture's mean brightness jumps between two frames
constexpr int kSheetColumns = 6, kSheetTiles = 48;

Result<scene::TextureData> takeFrame(const std::filesystem::path& staging, const std::string& take, int index) {
    auto image = assets::loadImage(rehearsalTakeDir(staging, take) / fmt::format("frame_{:06}.png", index), false);
    if (!image || image->bytesPerPixel() != 4 || image->data.empty()) {
        return fail("the pictures of the {} take were not drawn", take);
    }
    return image;
}

double nearWhite(const scene::TextureData& image) {
    std::size_t white = 0;
    for (std::size_t i = 0; i + 3 < image.data.size(); i += 4) {
        white += image.data[i] >= kNearWhite && image.data[i + 1] >= kNearWhite && image.data[i + 2] >= kNearWhite ? 1 : 0;
    }
    return static_cast<double>(white) / static_cast<double>(image.data.size() / 4);
}

double differs(const scene::TextureData& a, const scene::TextureData& b) {
    std::size_t differing = 0;
    for (std::size_t i = 0; i + 3 < a.data.size() && i + 3 < b.data.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            if (std::abs(static_cast<int>(a.data[i + c]) - static_cast<int>(b.data[i + c])) > 8) {
                ++differing;
                break;
            }
        }
    }
    return static_cast<double>(differing) / static_cast<double>(a.data.size() / 4);
}

double brightness(const scene::TextureData& image) {
    double sum = 0.0;
    for (std::size_t i = 0; i + 3 < image.data.size(); i += 4) {
        sum += 0.2126 * image.data[i] + 0.7152 * image.data[i + 1] + 0.0722 * image.data[i + 2];
    }
    return sum / static_cast<double>(image.data.size() / 4);
}

double round3(double x) { return std::round(x * 1000.0) / 1000.0; }

Result<void> conclude(ConcludedPictures& out, const RehearsalPictures& pictures, const std::filesystem::path& staging,
                      const std::filesystem::path& picture) {
    const auto beside = [&](const char* suffix) {
        std::filesystem::path p = picture;
        p.replace_filename(picture.stem().string() + suffix + picture.extension().string());
        return p;
    };
    std::error_code ec;
    std::filesystem::create_directories(picture.parent_path(), ec);
    const auto keep = [&](const std::string& take, const std::filesystem::path& as) -> Result<void> {
        std::filesystem::copy_file(rehearsalTakeDir(staging, take) / "frame_000000.png", as,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            return fail("the picture of the {} take could not be written", take);
        }
        out.files.push_back(as);
        return {};
    };
    const auto take = [&](const std::string& name) -> const RehearsalTake* {
        for (const RehearsalTake& t : pictures.takes) {
            if (t.name == name) {
                return &t;
            }
        }
        return nullptr;
    };
    nlohmann::json bright;
    const auto pair = [&](const std::string& name, const char* with, const char* without) -> Result<double> {
        auto a = takeFrame(staging, name, 0);
        auto b = takeFrame(staging, name + "-without", 0);
        if (!a || !b) {
            return std::unexpected(!a ? a.error() : b.error());
        }
        bright[with] = round3(nearWhite(*a));
        bright[without] = round3(nearWhite(*b));
        return differs(*a, *b);
    };
    if (take("strongest") != nullptr) {
        auto share = pair("strongest", "loudest", "loudestWithoutKeys");
        if (!share) {
            return std::unexpected(share.error());
        }
        const std::filesystem::path without = beside("-without");
        if (auto kept = keep("strongest-without", without); !kept) {
            return kept;
        }
        out.report["pictures"] = nlohmann::json{{"with", picture.string()},
                                                {"without", without.string()},
                                                {"differingPixels", round3(*share)}};
    }
    if (take("all-keys") != nullptr) {
        if (auto share = pair("all-keys", "everyKeyHeld", "everyKeyHeldWithoutKeys"); !share) {
            return std::unexpected(share.error());
        }
        const std::filesystem::path held = beside("-all-keys");
        if (auto kept = keep("all-keys", held); !kept) {
            return kept;
        }
        bright["everyKeyHeldPicture"] = held.string();
    }
    if (!bright.is_null()) {
        out.report["bright"] = std::move(bright);
    }
    if (take("hidden") != nullptr) {
        std::vector<int> unseen;
        std::size_t judged = 0;
        std::vector<int> notJudged = pictures.notJudged;
        for (const RehearsalProbe& probe : pictures.probes) {
            auto a = takeFrame(staging, "hidden", probe.frame);
            auto b = takeFrame(staging, "hidden-without", probe.frame);
            if (!a || !b) {
                return std::unexpected(!a ? a.error() : b.error());
            }
            const bool seen = differs(*a, *b) >= kUnseen;
            if (!seen && probe.indirect) {
                notJudged.insert(notJudged.end(), probe.keys.begin(), probe.keys.end());
                continue;
            }
            judged += probe.keys.size();
            if (!seen) {
                unseen.insert(unseen.end(), probe.keys.begin(), probe.keys.end());
            }
        }
        std::sort(unseen.begin(), unseen.end());
        std::sort(notJudged.begin(), notJudged.end());
        // "keys": they move something and the picture hardly differs: covered, off screen, or lost in a glow.
        out.report["hidden"] = nlohmann::json{{"keys", unseen}, {"judged", judged}, {"notJudged", notJudged}};
    }
    if (const RehearsalTake* clip = take("clip"); clip != nullptr) {
        std::vector<double> level;
        std::vector<std::uint8_t> sheet;
        std::uint32_t tileW = 0, tileH = 0;
        const int tiles = std::min(clip->frames, kSheetTiles);
        const int rows = (tiles + kSheetColumns - 1) / kSheetColumns;
        int next = 0;
        for (int f = 0; f < clip->frames; ++f) {
            auto image = takeFrame(staging, "clip", f);
            if (!image) {
                return std::unexpected(image.error());
            }
            level.push_back(brightness(*image));
            if (sheet.empty()) {
                tileW = image->width;
                tileH = image->height;
                sheet.assign(static_cast<std::size_t>(tileW) * kSheetColumns * tileH * static_cast<std::size_t>(rows) * 4, 0);
            }
            for (; next < tiles && next * clip->frames / tiles == f; ++next) {
                const std::size_t x = static_cast<std::size_t>(next % kSheetColumns) * tileW;
                const std::size_t y = static_cast<std::size_t>(next / kSheetColumns) * tileH;
                for (std::uint32_t row = 0; row < tileH; ++row) {
                    std::copy_n(image->data.begin() + static_cast<std::ptrdiff_t>(row) * tileW * 4, tileW * 4,
                                sheet.begin() + static_cast<std::ptrdiff_t>(((y + row) * tileW * kSheetColumns + x) * 4));
                }
            }
        }
        const std::filesystem::path sheetPath = beside("-sheet");
        if (auto written = assets::writePng(sheetPath, tileW * kSheetColumns, tileH * static_cast<std::uint32_t>(rows), sheet);
            !written) {
            return std::unexpected(written.error());
        }
        out.files.push_back(sheetPath);
        double largest = 0.0, at = 0.0;
        int steps = 0;
        for (std::size_t f = 1; f < level.size(); ++f) {
            const double step = std::abs(level[f] - level[f - 1]);
            steps += step > kFlash ? 1 : 0;
            if (step > largest) {
                largest = step;
                at = static_cast<double>(f) / clip->fps;
            }
        }
        out.report["clip"] = nlohmann::json{{"contactSheet", sheetPath.string()},
                                            {"seconds", round3(static_cast<double>(clip->frames) / clip->fps)},
                                            {"tiles", tiles}};
        out.report["flashing"] = nlohmann::json{{"largestStep", std::round(largest)},
                                                {"at", round3(at)},
                                                {"steps", steps},
                                                {"measuredAtFps", clip->fps}};
    }
    return {};
}

} // namespace

std::vector<std::string> leaveOut(RehearsalPictures& pictures, std::size_t from) {
    std::vector<std::string> left;
    for (std::size_t i = from; i < pictures.takes.size(); ++i) {
        const std::string& name = pictures.takes[i].name;
        if (!name.ends_with("-without")) {
            left.push_back(name);
        }
        if (name == "hidden") {
            pictures.probes.clear();
        }
    }
    pictures.takes.resize(std::min(from, pictures.takes.size()));
    return left;
}

std::filesystem::path rehearsalTakeDir(const std::filesystem::path& staging, const std::string& take) {
    return take == "strongest" ? staging : staging / take;
}

std::future<ConcludedPictures> concludePictures(nlohmann::json report, RehearsalPictures pictures,
                                                std::filesystem::path staging, std::filesystem::path picture) {
    return std::async(std::launch::async, [report = std::move(report), pictures = std::move(pictures),
                                           staging = std::move(staging), picture = std::move(picture)] {
        ConcludedPictures out;
        out.ranOn = std::this_thread::get_id();
        out.report = report;
        if (auto r = conclude(out, pictures, staging, picture); !r) {
            out.error = r.error().message;
        }
        return out;
    });
}

std::vector<std::size_t> hardStops(const std::vector<float>& values) {
    constexpr std::size_t kBefore = 30, kAfter = 15; // half a second of motion, a quarter of stillness
    std::vector<std::size_t> out;
    if (values.size() < kBefore + kAfter + 2) {
        return out;
    }
    const auto [lo, hi] = std::minmax_element(values.begin(), values.end());
    const double range = static_cast<double>(*hi) - *lo;
    if (range <= 1e-5) {
        return out;
    }
    const auto speed = [&](std::size_t f) { return std::abs(static_cast<double>(values[f]) - values[f - 1]); };
    for (std::size_t f = kBefore + 1; f + kAfter < values.size(); ++f) {
        double mean = 0.0, fastest = 0.0;
        for (std::size_t i = f - kBefore; i < f; ++i) {
            mean += speed(i) / kBefore;
            fastest = std::max(fastest, speed(i));
        }
        // Moving, and by enough to be seen: half a second of it covers 3% of everything the value does.
        if (mean * kBefore < 0.03 * range || fastest > 3.0 * mean) {
            continue; // still, or jumping about
        }
        std::size_t atPace = 0;
        for (std::size_t i = f - kBefore; i < f; ++i) {
            atPace += speed(i) >= 0.5 * mean ? 1 : 0;
        }
        if (atPace < kBefore * 4 / 5 || speed(f - 1) < 0.5 * mean || speed(f) > 3.0 * mean) {
            continue; // not steady, already slowing, or a jump: a cut
        }
        double after = 0.0;
        for (std::size_t i = f + 1; i <= f + kAfter; ++i) {
            after = std::max(after, speed(i));
        }
        if (after < 0.2 * mean) {
            out.push_back(f);
            f += kBefore;
        }
    }
    return out;
}

// ---- the analysis ------------------------------------------------------------------------------------------------

namespace {

constexpr double kFps = kRehearsalFps;
constexpr double kLeadSeconds = 0.5;
constexpr double kMoved = 0.05; // of an output's full value
constexpr double kWeak = 0.40;
constexpr std::size_t kListed = 16;

// How ordinary playing struck a key.
enum class Way : std::uint8_t { Asked, Soft, Hard, Held, Chord, Pedal };

// A knob, wheel or pressure that ordinary playing sweeps.
struct Swept {
    std::string name;
    double from = 0.0, to = 0.0; // seconds
};

struct Played {
    int note = 0;
    int velocity = 64;
    double at = 0.0;
    double length = 0.15;
    int sweepKey = -1;  // index in the sweep
    int retrigger = -1; // the second note of a held pair
    int channel = 0;
    Way way = Way::Asked;
};

struct Phrase {
    std::vector<Played> notes;
    std::vector<RehearsalEvent> events;
    std::vector<std::pair<int, int>> pairs; // held pairs, and when the second goes down
    std::vector<double> pairAt;
    std::vector<int> keys; // the sweep's, ascending
    double seconds = 0.0;
    // Ordinary playing only.
    bool ordinary = false;
    std::vector<int> keysNotTried;
    std::vector<std::string> knobsNotTried;
    std::vector<Swept> swept;
    double pedalUpAt = 0.0; // 0: the pedal was not used
    double pedalNoteOffAt = 0.0;
    double plainNoteOffAt = 0.0; // the same note again without the pedal, to compare with
    void note(Played p) {
        events.push_back({p.at, static_cast<std::uint8_t>(0x90 | p.channel), static_cast<std::uint8_t>(p.note),
                          static_cast<std::uint8_t>(p.velocity)});
        events.push_back({p.at + p.length, static_cast<std::uint8_t>(0x80 | p.channel), static_cast<std::uint8_t>(p.note), 0});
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
    bool indirect = false; // ADR-3456: a control reaches the route through other signals, or through its depth
};

struct Target {
    std::string path;
    int component = -1;
    bool indirect = false; // only `indirect` outputs drive it
};

struct Watch {
    std::map<int, ControlReach::Reached> keys;          // ADR-3456: what a key reaches through other signals
    std::map<std::string, ControlReach::Reached> knobs; // and a knob, by its name in the report
    std::set<std::string> keyParameters, knobParameters; // what they write themselves
    std::vector<Output> outputs;
    std::vector<Target> targets;
    [[nodiscard]] int target(const std::string& path, int component, bool indirect = false) {
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (targets[i].path == path && targets[i].component == component) {
                return static_cast<int>(i);
            }
        }
        targets.push_back({path, component, indirect});
        return static_cast<int>(targets.size() - 1);
    }
};

struct Trace {
    std::vector<std::vector<float>> outputs; // by output, by frame
    std::vector<std::vector<float>> targets; // by target component, by frame
    std::vector<int> componentOf;            // the target of each row of `targets`
    // Routes nothing is played into (sound, LFOs, the beat): how far each output ranged over the run.
    std::vector<std::pair<float, float>> other;
    // Every value a route or a key drives, by frame: what the motion check reads.
    std::vector<std::pair<std::string, std::vector<float>>> driven;
    json chords = json::array(); // ADR-3421: each chord as chord.* took it up
    double cut = 0.0; // the run stopped here for lack of time; 0: it played it all
};

bool beatRoute(const std::string& source) {
    return source.starts_with("beat.") || source.starts_with("tempo.") || source.starts_with("bar.");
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

json chordJson(const sonic::Chord& chord, double at) {
    const auto two = [](double x) { return std::round(x * 100.0) / 100.0; };
    return json{{"at", two(at)},
                {"chord", fmt::format("{} {}", sonic::pitchClassName(chord.root), chord.minor() ? "minor" : "major")},
                {"confidence", two(chord.confidence)}};
}

// What the report calls a binding that is not a key; empty for a kind ordinary playing does not move.
std::string knobName(const control::MidiBinding& b) {
    return b.kind == control::MidiBindKind::ControlChange && b.number >= 0 && b.number < 128 ? fmt::format("cc {}", b.number)
           : b.kind == control::MidiBindKind::PitchBend                                       ? std::string("pitch bend")
           : b.kind == control::MidiBindKind::ChannelPressure                                 ? std::string("pressure")
                                                                                              : std::string();
}

// The project and its scene as saved; what cannot be read is left out.
std::vector<json> documentsOf(const Engine& engine, const std::filesystem::path& project) {
    std::vector<json> out;
    for (const std::filesystem::path& p : {project, std::filesystem::path(engine.compositionPath())}) {
        std::ifstream in(p);
        if (json j = in ? json::parse(in, nullptr, false) : json(); j.is_object()) {
            out.push_back(std::move(j));
        }
    }
    return out;
}

// ADR-3456: what each key and knob reaches through other signals, and those routes among what is watched.
void followControls(Engine& engine, const std::filesystem::path& project, const Phrase& phrase, Watch& watch) {
    const auto& routes = engine.modulator().routes();
    const ControlReach reach(routes, engine.sources(), documentsOf(engine, project));
    struct Into {
        std::vector<std::string> signals, parameters;
    };
    std::map<int, Into> keys;
    std::map<std::string, Into> knobs;
    for (const Played& n : phrase.notes) {
        keys[n.note]; // a key nothing is mapped to still plays the note signals
    }
    const auto add = [](Into& into, const control::BindingTarget& target) {
        if (!target.signal.empty()) {
            into.signals.push_back("control." + target.signal);
        }
        if (!target.parameter.empty()) {
            into.parameters.push_back(target.parameter);
        }
    };
    for (const control::MidiBinding* b : activeBindings(engine)) {
        if (isNote(*b) && b->number >= 0) {
            for (int n = b->number; n <= std::min(std::max(b->number, b->numberHigh), 127); ++n) {
                add(keys[n], b->target);
            }
            watch.keyParameters.insert(b->target.parameter);
        } else if (const std::string name = knobName(*b); !name.empty()) {
            add(knobs[name], b->target);
            watch.knobParameters.insert(b->target.parameter);
        }
    }
    std::map<std::pair<std::vector<std::string>, std::vector<std::string>>, ControlReach::Reached> known;
    std::set<std::size_t> reached;
    for (const auto& [note, into] : keys) {
        const auto [it, fresh] = known.try_emplace({into.signals, into.parameters});
        if (fresh) {
            it->second = reach.from(into.signals, into.parameters, true);
        }
        watch.keys[note] = it->second;
        reached.insert(it->second.routes.begin(), it->second.routes.end());
    }
    for (const auto& [name, into] : knobs) {
        const bool notes = name == "pitch bend" || name == "pressure"; // the note signals follow these too
        const ControlReach::Reached& r = watch.knobs[name] = reach.from(into.signals, into.parameters, notes);
        reached.insert(r.routes.begin(), r.routes.end());
    }
    for (const std::size_t i : reached) {
        const params::ModRoute& r = routes[i];
        if (engine.params().find(r.target) == nullptr || (playedSignal(r.source) && r.depthSource.empty())) {
            continue; // watched already, by what it reads
        }
        watch.outputs.push_back({static_cast<int>(i), watch.target(r.target, r.component, true), 0.0, r.source, r.target, true});
    }
}

Watch watchOf(Engine& engine) {
    Watch watch;
    const auto& routes = engine.modulator().routes();
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (!r.enabled || !playedSignal(r.source) || engine.params().find(r.target) == nullptr) {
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

using Clock = std::chrono::steady_clock;

struct Pace {
    bool loaded = false;                   // `engine` already holds a fresh copy that has played nothing
    std::optional<Clock::time_point> until; // stop at the next break in the playing after this
    std::function<void(double)> tell;      // how far through the phrase, 0..1
};

// The first note after `now` with nothing still sounding when it starts; 0 when there is none, or nothing has been
// played yet: the first thing asked for is always tried.
double cleanBreak(const Phrase& phrase, double now) {
    std::vector<std::pair<double, double>> notes; // start, end
    for (const Played& n : phrase.notes) {
        notes.emplace_back(n.at, n.at + n.length);
    }
    std::sort(notes.begin(), notes.end());
    double sounding = 0.0;
    for (std::size_t i = 0; i < notes.size(); ++i) {
        if (i > 0 && notes[i].first > now && notes[i].first > sounding) {
            return notes[i].first - 0.02;
        }
        sounding = std::max(sounding, notes[i].second);
    }
    return 0.0;
}

// Takes out what starts at or after `cut`, and says which keys were then never pressed.
std::vector<int> cutPhrase(Phrase& phrase, double cut) {
    std::set<int> gone, kept;
    for (const Played& n : phrase.notes) {
        (n.at < cut ? kept : gone).insert(n.note);
    }
    std::erase_if(phrase.notes, [&](const Played& n) { return n.at >= cut; });
    std::erase_if(phrase.events, [&](const RehearsalEvent& e) { return e.at >= cut; });
    for (const Swept& k : phrase.swept) {
        if (k.to > cut) {
            phrase.knobsNotTried.push_back(k.name);
        }
    }
    std::erase_if(phrase.swept, [&](const Swept& k) { return k.to > cut; });
    if (phrase.plainNoteOffAt + 0.7 > cut) {
        phrase.pedalUpAt = 0.0;
    }
    std::size_t pairs = 0;
    while (pairs < phrase.pairAt.size() && phrase.pairAt[pairs] < cut) {
        ++pairs;
    }
    phrase.pairs.resize(pairs);
    phrase.pairAt.resize(pairs);
    phrase.seconds = cut;
    std::vector<int> never;
    for (const int k : gone) {
        if (kept.count(k) == 0) {
            never.push_back(k);
        }
    }
    if (phrase.ordinary) {
        phrase.keysNotTried.insert(phrase.keysNotTried.end(), never.begin(), never.end());
    }
    return never;
}

Result<Trace> run(const std::filesystem::path& project, const Phrase& phrase, const std::vector<RehearsalEvent>& events,
                  const std::shared_ptr<const RehearsalSound>& sound, Watch& watch, bool fillWatch,
                  std::unique_ptr<Engine>& engine, const std::atomic<bool>* stop, const Pace& pace) {
    const auto stopped = [&] { return stop != nullptr && stop->load(); };
    if (!pace.loaded) {
        engine.reset(); // the other copy goes first
    }
    if (stopped()) {
        return fail("the rehearsal was stopped");
    }
    if (!pace.loaded) {
        auto made = makeOfflineRenderEngine(project);
        if (!made) {
            return std::unexpected(made.error());
        }
        engine = std::move(*made);
    }
    RehearsalInput::install(*engine, std::make_shared<RehearsalInput>(events, sound));
    if (fillWatch) {
        watch = watchOf(*engine);
        followControls(*engine, project, phrase, watch);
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
    auto frames = static_cast<std::size_t>(std::ceil(phrase.seconds * kFps)) + 1;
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
    // What routes and keys drive, one row per component.
    std::vector<std::pair<params::IParameter*, std::size_t>> drivenBy;
    const auto drive = [&](const std::string& path, int only) {
        params::IParameter* p = engine->params().find(path);
        for (std::size_t c = 0; p != nullptr && c < p->componentCount(); ++c) {
            const std::pair<params::IParameter*, std::size_t> row{p, c};
            if ((only < 0 || static_cast<std::size_t>(only) == c) &&
                std::find(drivenBy.begin(), drivenBy.end(), row) == drivenBy.end()) {
                drivenBy.push_back(row);
                trace.driven.emplace_back(path, std::vector<float>(frames, 0.0f));
            }
        }
    };
    for (const params::ModRoute& r : engine->modulator().routes()) {
        if (r.enabled) {
            drive(r.target, r.component);
        }
    }
    for (const Target& t : watch.targets) {
        drive(t.path, t.component);
    }
    FixedStepClock clock(kFps);
    for (std::size_t f = 0; f < frames; ++f) {
        if (stopped()) {
            return fail("the rehearsal was stopped");
        }
        if (f % 30 == 0 && pace.tell) {
            pace.tell(static_cast<double>(f) / static_cast<double>(frames));
        }
        // Out of time: the playing already under way is finished, and nothing after it is started.
        if (pace.until && trace.cut == 0.0 && Clock::now() > *pace.until) {
            trace.cut = cleanBreak(phrase, static_cast<double>(f) / kFps);
            if (trace.cut > 0.0) {
                frames = std::min(frames, static_cast<std::size_t>(std::ceil(trace.cut * kFps)) + 1);
            }
        }
        if (f >= frames) {
            break;
        }
        engine->update(engine->tick(clock));
        if (const sonic::ChordListener& heard = engine->chord(); heard.changed() && !events.empty()) {
            trace.chords.push_back(chordJson(heard.chord(), static_cast<double>(f) / kFps - kLeadSeconds));
        }
        const auto& routes = engine->modulator().routes();
        trace.other.resize(routes.size(), {1e30f, -1e30f});
        for (std::size_t r = 0; r < routes.size(); ++r) {
            if (routes[r].enabled && !playedSignal(routes[r].source)) {
                trace.other[r] = {std::min(trace.other[r].first, routes[r].lastOutput),
                                  std::max(trace.other[r].second, routes[r].lastOutput)};
            }
        }
        for (std::size_t o = 0; o < watch.outputs.size(); ++o) {
            const Output& out = watch.outputs[o];
            if (out.route >= 0) {
                const params::ModRoute* r = static_cast<std::size_t>(out.route) < routes.size()
                                                ? &routes[static_cast<std::size_t>(out.route)]
                                                : nullptr;
                float value = r != nullptr ? r->lastOutput : 0.0f;
                if (out.indirect && r != nullptr && !r->depthSource.empty()) { // what the gate lets through
                    const signals::SignalBus& bus = engine->signals();
                    const float depth = r->depthMissing ? r->depthDefault.value_or(1.0f)
                                        : r->depthId < bus.size() ? bus.value(r->depthId)
                                                                  : 1.0f;
                    value *= r->depthMin + (r->depthMax - r->depthMin) * depth;
                }
                trace.outputs[o][f] = value;
            } else {
                const Target& t = watch.targets[static_cast<std::size_t>(out.target)];
                trace.outputs[o][f] = targets[static_cast<std::size_t>(out.target)]->finalComponent(
                    static_cast<std::size_t>(std::max(t.component, 0)));
            }
        }
        for (std::size_t i = 0; i < drivenBy.size(); ++i) {
            trace.driven[i].second[f] = drivenBy[i].first->finalComponent(drivenBy[i].second);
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
    const auto shorten = [frames](std::vector<float>& row) { row.resize(std::min(row.size(), frames)); };
    std::for_each(trace.outputs.begin(), trace.outputs.end(), shorten);
    std::for_each(trace.targets.begin(), trace.targets.end(), shorten);
    for (auto& [path, row] : trace.driven) {
        shorten(row);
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

constexpr std::size_t kOrdinaryKeys = 12;
constexpr std::size_t kOrdinaryKnobs = 8;

// Ordinary playing from the project's own mappings: each key soft, hard and held, a rolled chord or two, a note under
// the sustain pedal, and every knob, wheel and pressure moved up and down.
void ordinaryOf(Engine& engine, Phrase& phrase) {
    phrase.ordinary = true;
    std::map<int, int> keys; // note -> channel
    std::vector<int> first;  // one key of each mapping: these are tried before the rest of a range
    struct Knob {
        std::string name;
        std::uint8_t status;
        int number;
    };
    std::vector<Knob> knobs;
    for (const control::MidiBinding* b : activeBindings(engine)) {
        const int channel = std::max(b->channel, 0);
        if (isNote(*b) && b->number >= 0) {
            const int top = std::min(std::max(b->number, b->numberHigh), 127);
            for (int n = b->number; n <= top; ++n) {
                keys.emplace(n, channel);
            }
            first.push_back(b->number);
            continue;
        }
        const auto status = [&](int high) { return static_cast<std::uint8_t>(high | channel); };
        Knob k{};
        if (b->kind == control::MidiBindKind::ControlChange && b->number >= 0 && b->number < 128) {
            k = {knobName(*b), status(0xB0), b->number};
        } else if (b->kind == control::MidiBindKind::PitchBend) {
            k = {knobName(*b), status(0xE0), 0};
        } else if (b->kind == control::MidiBindKind::ChannelPressure) {
            k = {knobName(*b), status(0xD0), 0};
        } else {
            continue;
        }
        if (std::none_of(knobs.begin(), knobs.end(), [&](const Knob& o) { return o.name == k.name; })) {
            knobs.push_back(std::move(k));
        }
    }
    std::vector<int> chosen;
    const auto choose = [&](int n) {
        if (chosen.size() < kOrdinaryKeys && std::find(chosen.begin(), chosen.end(), n) == chosen.end()) {
            chosen.push_back(n);
        }
    };
    std::for_each(first.begin(), first.end(), choose);
    for (const auto& [n, channel] : keys) {
        choose(n);
    }
    std::sort(chosen.begin(), chosen.end());
    for (const auto& [n, channel] : keys) {
        if (!std::binary_search(chosen.begin(), chosen.end(), n)) {
            phrase.keysNotTried.push_back(n);
        }
    }
    phrase.keys = chosen;
    const auto played = [&](int n, int velocity, double at, double length, Way way) {
        Played p;
        p.note = n;
        p.velocity = velocity;
        p.at = at;
        p.length = length;
        p.channel = keys.at(n);
        p.way = way;
        return p;
    };
    double at = kLeadSeconds;
    for (const int n : chosen) {
        phrase.note(played(n, 40, at, 0.15, Way::Soft));
        phrase.note(played(n, 110, at + 1.0, 0.15, Way::Hard));
        phrase.note(played(n, 80, at + 2.0, 2.0, Way::Held));
        at += 5.0;
    }
    // Rolled chords: three neighbouring keys, one after another, all held.
    for (std::size_t c = 0; c < 2 && c * 3 + 1 < chosen.size(); ++c, at += 2.5) {
        const std::size_t end = std::min(chosen.size(), c * 3 + 3);
        for (std::size_t i = c * 3; i < end; ++i) {
            const double down = at + 0.25 * static_cast<double>(i - c * 3);
            Played p = played(chosen[i], 80, down, at + 1.5 - down, Way::Chord);
            if (i > c * 3) {
                p.retrigger = static_cast<int>(phrase.pairs.size());
                phrase.pairs.emplace_back(chosen[i - 1], chosen[i]);
                phrase.pairAt.push_back(down);
            }
            phrase.note(p);
        }
    }
    if (!chosen.empty()) {
        const std::uint8_t pedal = static_cast<std::uint8_t>(0xB0 | keys.at(chosen.front()));
        phrase.events.push_back({at, pedal, 64, 127});
        phrase.note(played(chosen.front(), 80, at + 0.05, 0.15, Way::Pedal));
        phrase.pedalNoteOffAt = at + 0.2;
        phrase.pedalUpAt = at + 1.7;
        phrase.events.push_back({phrase.pedalUpAt, pedal, 64, 0});
        at += 3.0;
        phrase.note(played(chosen.front(), 80, at + 0.05, 0.15, Way::Pedal));
        phrase.plainNoteOffAt = at + 0.2;
        at += 2.0;
        phrase.seconds = std::max(phrase.seconds, at);
    }
    for (std::size_t k = 0; k < knobs.size(); ++k) {
        if (k >= kOrdinaryKnobs || at + 3.0 > kRehearsalMaxSeconds) {
            phrase.knobsNotTried.push_back(knobs[k].name);
            continue;
        }
        const Knob& knob = knobs[k];
        const auto send = [&](double when, double x) { // x 0..1; the wheel goes about its centre
            if ((knob.status & 0xF0) == 0xE0) {
                const int v = std::clamp(static_cast<int>(std::llround(x * 16383.0)), 0, 16383);
                phrase.events.push_back({when, knob.status, static_cast<std::uint8_t>(v & 0x7F),
                                         static_cast<std::uint8_t>(v >> 7)});
                return;
            }
            const auto v = static_cast<std::uint8_t>(std::llround(x * 127.0));
            if ((knob.status & 0xF0) == 0xD0) {
                phrase.events.push_back({when, knob.status, v, v});
            } else {
                phrase.events.push_back({when, knob.status, static_cast<std::uint8_t>(knob.number), v});
            }
        };
        const bool wheel = (knob.status & 0xF0) == 0xE0;
        const double home = wheel ? 8192.0 / 16383.0 : 0.0;
        send(at - 0.05, home);
        constexpr int kSteps = 16;
        for (int i = 1; i <= kSteps; ++i) { // up
            send(at + 0.05 * i, home + (1.0 - home) * i / kSteps);
        }
        for (int i = 1; i <= kSteps; ++i) { // and back, a wheel on through to the bottom and home
            send(at + 0.8 + 0.05 * i, 1.0 - (1.0 - (wheel ? 0.0 : home)) * i / kSteps);
        }
        send(at + 1.9, home);
        phrase.swept.push_back({knob.name, at - 0.05, at + 2.5});
        at += 2.7;
        phrase.seconds = std::max(phrase.seconds, at);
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

struct NoteResult {
    std::size_t index = 0;
    double peak = 0.0;
    int firstMs = -1;
    std::set<int> moved;
    bool indirect = false;  // something moved that it reaches through other signals
    bool notJudged = false; // nothing moved, and it does reach something that way
};

// ADR-3456: whether output `o` may be counted for a control that reaches `reached`.
bool mayMove(const Output& o, const ControlReach::Reached* reached) {
    return !o.indirect || (reached != nullptr && reached->routes.contains(static_cast<std::size_t>(o.route)));
}

template <class Name>
const ControlReach::Reached* reachedBy(const std::map<Name, ControlReach::Reached>& all, const Name& name) {
    const auto it = all.find(name);
    return it == all.end() ? nullptr : &it->second;
}

// The held pairs whose second key nothing answered at once.
struct Unanswered {
    std::vector<json> silent, notJudged; // notJudged: the second key works through other signals, in its own time
};
Unanswered unanswered(const Phrase& phrase, const Trace& with, const Trace& rest, const Watch& watch) {
    Unanswered out;
    const std::size_t frames = with.targets.empty() ? 0 : with.targets.front().size();
    for (std::size_t p = 0; p < phrase.pairs.size(); ++p) {
        const auto fb = static_cast<std::size_t>(std::ceil(phrase.pairAt[p] * kFps - 1e-6));
        if (fb < 4 || fb + 2 >= frames) {
            continue;
        }
        bool answered = false;
        for (std::size_t t = 0; t < with.targets.size() && !answered; ++t) {
            const auto delta = [&](std::size_t f) { return with.targets[t][f] - rest.targets[t][f]; };
            double range = 0.0;
            for (std::size_t f = 0; f < frames; ++f) {
                range = std::max(range, static_cast<double>(std::abs(delta(f))));
            }
            const double after = std::abs(delta(fb + 2) - delta(fb - 1));
            const double before = std::abs(delta(fb - 1) - delta(fb - 4));
            answered = range > 1e-6 && after - before > kMoved * range;
        }
        if (!answered) {
            const ControlReach::Reached* second = reachedBy(watch.keys, phrase.pairs[p].second);
            (second != nullptr && second->any() ? out.notJudged : out.silent)
                .push_back(json::array({phrase.pairs[p].first, phrase.pairs[p].second}));
        }
    }
    return out;
}

template <class T>
json listed(const std::vector<T>& all, std::size_t most = kListed) {
    json out = json::array();
    for (std::size_t i = 0; i < std::min(all.size(), most); ++i) {
        out.push_back(all[i]);
    }
    return out;
}

// What ordinary playing showed: which keys answer only a hard or a held touch, what a chord's later keys add, whether
// anything listens to the pedal, and which knobs move nothing. What was not tried is named.
json ordinaryReport(const Phrase& phrase, const std::vector<NoteResult>& results, const Trace& with, const Trace& rest,
                    const std::vector<std::vector<float>>& d, const std::vector<double>& threshold, const Watch& watch) {
    struct Key {
        double soft = 0.0, hard = 0.0, held = 0.0;
        bool moved = false, indirect = false, notJudged = false;
    };
    std::map<int, Key> keys;
    for (const NoteResult& r : results) {
        const Played& note = phrase.notes[r.index];
        if (note.way != Way::Soft && note.way != Way::Hard && note.way != Way::Held) {
            continue;
        }
        Key& k = keys[note.note];
        (note.way == Way::Soft ? k.soft : note.way == Way::Hard ? k.hard : k.held) = r.peak;
        k.moved = k.moved || !r.moved.empty();
        k.indirect = k.indirect || r.indirect;
        k.notJudged = k.notJudged || r.notJudged;
    }
    std::vector<int> nothing, faint, onlyHard, onlyHeld, notJudged;
    for (const auto& [n, k] : keys) {
        if (!k.moved) {
            (k.notJudged ? notJudged : nothing).push_back(n);
        } else if (k.indirect) {
            continue; // it does something; how strongly depends on what else its signals hear
        } else if (k.soft < kWeak && k.hard >= kWeak) {
            onlyHard.push_back(n);
        } else if (k.hard < kWeak && k.held >= kWeak) {
            onlyHeld.push_back(n);
        } else if (k.hard < kWeak && k.held < kWeak) {
            faint.push_back(n);
        }
    }
    json out{{"keys", json{{"tried", keys.size()},
                           {"nothing", nothing},
                           {"weakHoweverPlayed", faint},
                           {"onlyHard", onlyHard},
                           {"onlyHeld", onlyHeld},
                           {"notJudged", notJudged},
                           {"notTried", json{{"count", phrase.keysNotTried.size()},
                                             {"notes", listed(phrase.keysNotTried, 88)}}}}}};
    const Unanswered pairs = unanswered(phrase, with, rest, watch);
    out["chords"] = json{{"tried", phrase.pairs.size()},
                         {"addsNothing", listed(pairs.silent, 8)},
                         {"notJudged", listed(pairs.notJudged, 8)}};

    // The pedal: 0.6 s after the key is let go, is anything higher than after the same note without the pedal? A long
    // release is in both.
    bool listens = false;
    if (phrase.pedalUpAt > 0.0) {
        const auto held = static_cast<std::size_t>(std::ceil((phrase.pedalNoteOffAt + 0.6) * kFps));
        const auto plain = static_cast<std::size_t>(std::ceil((phrase.plainNoteOffAt + 0.6) * kFps));
        for (std::size_t o = 0; o < d.size() && !listens; ++o) {
            listens = !watch.outputs[o].indirect && plain < d[o].size() && d[o][held] - d[o][plain] > threshold[o];
        }
    }
    out["pedal"] = json{{"tried", phrase.pedalUpAt > 0.0}, {"listens", listens}};

    std::vector<std::string> dead, unjudged;
    for (const Swept& k : phrase.swept) {
        const ControlReach::Reached* reached = reachedBy(watch.knobs, k.name);
        const auto f0 = static_cast<std::size_t>(std::ceil(k.from * kFps));
        const auto f1 = static_cast<std::size_t>(k.to * kFps);
        bool moved = false;
        for (std::size_t o = 0; o < d.size(); ++o) {
            if (!mayMove(watch.outputs[o], reached)) {
                continue;
            }
            for (std::size_t f = f0; f <= f1 && f < d[o].size(); ++f) {
                moved = moved || d[o][f] - d[o][f0 > 0 ? f0 - 1 : 0] > threshold[o];
            }
        }
        if (!moved) {
            (reached != nullptr && reached->any() ? unjudged : dead).push_back(k.name);
        }
    }
    out["knobs"] = json{{"tried", phrase.swept.size()},
                        {"dead", json{{"count", dead.size()}, {"names", dead}}},
                        {"notJudged", unjudged},
                        {"notTried", phrase.knobsNotTried}};
    return out;
}

} // namespace

// The playing between two instants of a phrase, moved so that `from` falls after the lead (or left alone near the
// start), with the sound at the same place: what is drawn hears and does what was judged.
void window(const Phrase& phrase, const RehearsalSound& sound, double from, double to, RehearsalTake& take,
            double& shift) {
    shift = from > 0.0 ? kLeadSeconds - from : 0.0;
    for (const Played& note : phrase.notes) {
        if (note.at <= to && note.at + note.length >= from) {
            take.events.push_back({std::max(note.at, from) + shift, static_cast<std::uint8_t>(0x90 | note.channel),
                                   static_cast<std::uint8_t>(note.note), static_cast<std::uint8_t>(note.velocity)});
            take.events.push_back({note.at + note.length + shift, static_cast<std::uint8_t>(0x80 | note.channel),
                                   static_cast<std::uint8_t>(note.note), 0});
        }
    }
    for (const RehearsalEvent& e : phrase.events) {
        if ((e.status & 0xF0) >= 0xB0 && e.at <= to) { // knobs, pressure, the wheel, the pedal
            take.events.push_back({std::max(0.0, e.at + shift), e.status, e.data1, e.data2});
        }
    }
    const double loop = static_cast<double>(sound.frames()) / sound.sampleRate;
    take.soundStart = std::fmod(std::fmod(-shift, loop) + loop, loop);
}

constexpr std::size_t kProbes = 16;

// A take and the same instants with nothing played.
void both(RehearsalPictures& pictures, RehearsalTake take) {
    RehearsalTake without = take;
    without.name += "-without";
    without.events.clear();
    pictures.takes.push_back(std::move(take));
    pictures.takes.push_back(std::move(without));
}

// One key for each set of targets the keys move, the most different sets first.
void probe(RehearsalPictures& pictures, const Phrase& phrase, const std::vector<NoteResult>& results) {
    std::map<std::set<int>, std::vector<int>> sets; // what moved -> the keys that move it
    std::map<int, int> channelOf;
    std::set<int> every(phrase.keys.begin(), phrase.keys.end());
    every.insert(phrase.keysNotTried.begin(), phrase.keysNotTried.end());
    std::set<int> seen, indirect;
    for (const NoteResult& r : results) {
        const Played& note = phrase.notes[r.index];
        if (r.indirect) {
            indirect.insert(note.note);
        }
        every.insert(note.note);
        channelOf[note.note] = note.channel;
        const bool alone = note.sweepKey >= 0 || note.way == Way::Hard || (note.way == Way::Asked && note.retrigger < 0);
        if (alone && !r.moved.empty() && seen.insert(note.note).second) {
            sets[r.moved].push_back(note.note);
        }
    }
    std::vector<const std::pair<const std::set<int>, std::vector<int>>*> left, chosen;
    for (const auto& entry : sets) {
        left.push_back(&entry);
    }
    const auto likeness = [](const std::set<int>& a, const std::set<int>& b) {
        std::size_t shared = 0;
        for (const int t : a) {
            shared += b.count(t);
        }
        return static_cast<double>(shared) / static_cast<double>(a.size() + b.size() - shared);
    };
    while (!left.empty() && chosen.size() < kProbes) {
        std::size_t best = 0;
        double bestScore = -1e9;
        for (std::size_t i = 0; i < left.size(); ++i) {
            double closest = 0.0;
            for (const auto* c : chosen) {
                closest = std::max(closest, likeness(left[i]->first, c->first));
            }
            const double score = chosen.empty() ? static_cast<double>(left[i]->first.size()) : 1.0 - closest;
            if (score > bestScore) {
                best = i;
                bestScore = score;
            }
        }
        chosen.push_back(left[best]);
        left.erase(left.begin() + static_cast<std::ptrdiff_t>(best));
    }
    RehearsalTake take;
    take.name = "hidden";
    take.fps = 10.0; // a second a key; the playing still arrives frame by frame
    take.width = 320;
    take.start = kLeadSeconds;
    std::set<int> judged;
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        const int key = chosen[i]->second.front();
        const double down = kLeadSeconds + static_cast<double>(i);
        const int channel = channelOf.count(key) != 0 ? channelOf.at(key) : 0;
        take.events.push_back({down, static_cast<std::uint8_t>(0x90 | channel), static_cast<std::uint8_t>(key), 100});
        take.events.push_back({down + 0.6, static_cast<std::uint8_t>(0x80 | channel), static_cast<std::uint8_t>(key), 0});
        pictures.probes.push_back({chosen[i]->second, static_cast<int>(i) * 10 + 3, indirect.contains(key)});
        judged.insert(chosen[i]->second.begin(), chosen[i]->second.end());
    }
    for (const int key : every) {
        if (judged.count(key) == 0) {
            pictures.notJudged.push_back(key);
        }
    }
    if (!chosen.empty()) {
        take.frames = static_cast<int>(chosen.size() - 1) * 10 + 4;
        both(pictures, std::move(take));
    }
}

void plan(RehearsalPictures& pictures, const Phrase& phrase, const RehearsalSound& sound, double moment,
          const std::vector<std::pair<int, int>>& everyKey, const std::vector<RehearsalEvent>& everyKnob,
          const std::vector<NoteResult>& results) {
    // The busiest moment, with and without the playing: a few seconds' drawing wherever it is.
    RehearsalTake strongest;
    strongest.name = "strongest";
    double shift = 0.0;
    window(phrase, sound, std::max(0.0, moment - 2.0), moment, strongest, shift);
    strongest.start = moment + shift;
    both(pictures, std::move(strongest));

    // Every mapped key down at once, hard, and every knob up: the brightest the hands can make it.
    if (!everyKey.empty() || !everyKnob.empty()) {
        RehearsalTake all;
        all.name = "all-keys";
        all.events = everyKnob;
        for (const auto& [key, channel] : everyKey) {
            all.events.push_back({kLeadSeconds, static_cast<std::uint8_t>(0x90 | channel),
                                  static_cast<std::uint8_t>(key), 127});
        }
        all.start = kLeadSeconds + 0.75;
        both(pictures, std::move(all));
    }

    // Four seconds round the busiest moment at a show's own rate, small.
    RehearsalTake clip;
    clip.name = "clip";
    const double from = std::max(0.0, moment - 2.0);
    window(phrase, sound, from, from + 4.0, clip, shift);
    clip.start = from + shift;
    clip.fps = 30.0;
    clip.frames = 120;
    clip.width = 240;
    pictures.takes.push_back(std::move(clip));
    probe(pictures, phrase, results); // the longest to draw for what it says, so the last
}

Result<RehearsalReport> analyseRehearsal(const std::filesystem::path& project, const json& request,
                                         const std::atomic<bool>* stop, const RehearsalSaid& said) {
    const Clock::time_point began = Clock::now();
    const double budget = request.value("maxSeconds", kRehearsalBudgetSeconds);
    const auto after = [&](double share) {
        return began + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(budget * share));
    };
    const auto say = [&](double at, const std::string& what) {
        if (said) {
            said(at, what);
        }
    };
    const bool sweep = request.contains("sweep") && request.at("sweep") != json(false);
    const bool ordinary = !sweep && request.value("phrase", std::string{}) == "ordinary";
    if (!sweep && request.contains("phrase") && !ordinary) {
        return fail("the only built-in `phrase` is \"ordinary\"");
    }
    auto phrase = phraseOf(sweep || ordinary ? json::object() : request);
    if (!phrase) {
        return std::unexpected(phrase.error());
    }
    if (availableMemoryBytes() < kRehearsalMemoryBytes) {
        return fail("not enough free memory to rehearse: a second copy of the project needs about {} GB and {} GB is free. "
                    "Close other large programs, or rehearse later",
                    kRehearsalMemoryBytes >> 30, availableMemoryBytes() >> 30);
    }
    auto sound = rehearsalSound(request.value("sound", json(nullptr)));
    if (!sound) {
        return std::unexpected(sound.error());
    }
    std::unique_ptr<Engine> engine;
    Watch watch;
    say(0.01, "loading a copy of the project");
    if (ordinary) {
        auto made = makeOfflineRenderEngine(project);
        if (!made) {
            return std::unexpected(made.error());
        }
        engine = std::move(*made);
        ordinaryOf(*engine, *phrase);
        if (phrase->events.empty()) {
            return fail("no key, pad, knob or wheel is mapped to anything, so there is nothing to play");
        }
    }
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
        engine = std::move(*made);
        sweepOf(*engine, velocity, length, *phrase);
        if (phrase->keys.empty()) {
            return fail("no key is mapped to anything, so there is nothing to sweep");
        }
    }
    if (!sweep && !phrase->events.empty()) {
        phrase->seconds += 3.0; // long enough after the playing to see whether anything still moves
    }
    if (phrase->events.empty()) {
        return fail("give `notes` or `knobs` to play, `phrase: \"ordinary\"`, or `sweep: true`");
    }
    const auto playing = [&](double from, double span, const char* what) {
        return [&, from, span, what](double x) {
            const auto begun = std::count_if(phrase->notes.begin(), phrase->notes.end(),
                                             [&](const Played& n) { return n.at < x * phrase->seconds; });
            say(from + span * x, fmt::format("{}: {} of {} notes", what, begun, phrase->notes.size()));
        };
    };
    // Playing takes two runs of one length, so the first stops early enough to leave room for the second and the
    // pictures.
    auto with = run(project, *phrase, phrase->events, *sound, watch, true, engine, stop,
                    Pace{engine != nullptr, after(0.35), playing(0.05, 0.22, "playing the keys")});
    if (!with) {
        return std::unexpected(with.error());
    }
    const bool cut = with->cut > 0.0;
    std::vector<int> neverPressed;
    std::size_t pairsDropped = 0;
    if (cut) {
        const std::size_t pairs = phrase->pairs.size();
        neverPressed = cutPhrase(*phrase, with->cut);
        pairsDropped = pairs - phrase->pairs.size();
    }
    say(0.28, "loading a second copy, to compare without the keys");
    auto rest = run(project, *phrase, {}, *sound, watch, false, engine, stop,
                    Pace{false, std::nullopt, playing(0.3, 0.2, "playing it again without the keys")});
    if (!rest) {
        return std::unexpected(rest.error());
    }
    say(0.5, "comparing");
    std::vector<std::pair<int, int>> everyKey; // note, channel
    std::vector<RehearsalEvent> everyKnob;
    {
        std::set<int> added;
        for (const control::MidiBinding* b : activeBindings(*engine)) {
            const auto channel = static_cast<std::uint8_t>(std::max(b->channel, 0));
            if (isNote(*b) && b->number >= 0) {
                const int top = std::min(std::max(b->number, b->numberHigh), 127);
                for (int n = b->number; n <= top; ++n) {
                    if (added.insert(n).second) {
                        everyKey.emplace_back(n, channel);
                    }
                }
            } else if (b->kind == control::MidiBindKind::ControlChange && b->number >= 0 && b->number < 128) {
                everyKnob.push_back({kLeadSeconds - 0.05, static_cast<std::uint8_t>(0xB0 | channel),
                                     static_cast<std::uint8_t>(b->number), 127});
            }
        }
    }
    // What moved with no key down, and what was not judged.
    std::set<int> followed; // ADR-3456: routes a key or a knob reaches through other signals
    for (const Output& o : watch.outputs) {
        if (o.indirect) {
            followed.insert(o.route);
        }
    }
    std::size_t notJudged = 0, onBeat = 0, moving = 0;
    const bool live = engine->performsLive(); // ADR-3444
    bool chords = false;
    for (std::size_t r = 0; r < engine->modulator().routes().size(); ++r) {
        const params::ModRoute& route = engine->modulator().routes()[r];
        chords = chords || (route.enabled && route.source.starts_with("chord."));
        if (!route.enabled || playedSignal(route.source)) {
            continue;
        }
        if (!followed.contains(static_cast<int>(r))) {
            (beatRoute(route.source) ? onBeat : notJudged) += 1;
        }
        moving += r < rest->other.size() && rest->other[r].second - rest->other[r].first > 1e-4f ? 1 : 0;
    }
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
        } else if (watch.outputs[o].indirect) { // no full value of its own: a share of all it did in both runs
            float lo = 1e30f, hi = -1e30f;
            for (const auto* run : {&with->outputs[o], &rest->outputs[o]}) {
                const auto [least, most] = std::minmax_element(run->begin(), run->end());
                lo = std::min(lo, *least);
                hi = std::max(hi, *most);
            }
            threshold[o] = std::max(1e-7, kMoved * (static_cast<double>(hi) - lo));
        }
    }

    RehearsalReport out;
    json& report = out.report;
    report = json{{"played", json{{"notes", phrase->notes.size()}, {"seconds", round2(phrase->seconds - kLeadSeconds)}}},
                  {"judged", outputs},
                  {"sound", json{{"kind", live ? (*sound)->kind : "the project's own track"},
                                 {"description", live ? (*sound)->description
                                                      : "not a live project: a made-up sound is not heard"},
                                 {"movingWithoutKeys", moving},
                                 {"routesFromSoundOrOtherSignals", notJudged + onBeat}}}};

    if (chords) {
        report["chords"] = json{{"changes", with->chords.size()}, {"heard", listed(with->chords.get<std::vector<json>>())}};
    }

    // Each note.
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
        const ControlReach::Reached* reached = reachedBy(watch.keys, note.note);
        for (std::size_t o = 0; o < outputs; ++o) {
            if (!mayMove(watch.outputs[o], reached)) {
                continue;
            }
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
            r.indirect = r.indirect || watch.outputs[o].indirect;
            r.peak = std::max(r.peak, watch.outputs[o].full > 0.0 ? rise / watch.outputs[o].full : 1.0);
            r.firstMs = r.firstMs < 0 ? first : std::min(r.firstMs, first);
        }
        r.notJudged = r.moved.empty() && reached != nullptr && reached->any();
        results.push_back(std::move(r));
    }
    const auto row = [&](const NoteResult& r) {
        const Played& note = phrase->notes[r.index];
        return json{{"note", note.note},
                    {"velocity", note.velocity},
                    {"at", round2(note.at - kLeadSeconds)},
                    {"firstResponseMs", r.firstMs < 0 ? json(nullptr) : json(r.firstMs)},
                    {"percent", std::llround(r.peak * 100.0)},
                    {"changed", r.notJudged       ? "not judged: it works through other signals, and nothing was seen this time"
                                : r.moved.empty() ? "nothing changed"
                                                  : fmt::format("{} target(s)", r.moved.size())}};
    };

    if (ordinary) {
        report["ordinary"] = ordinaryReport(*phrase, results, *with, *rest, d, threshold, watch);
    } else if (sweep) {
        std::vector<int> dead, unjudged;
        std::set<int> indirect;
        std::vector<NoteResult> weak;
        std::map<int, std::set<int>> moved;
        for (const NoteResult& r : results) {
            const Played& note = phrase->notes[r.index];
            if (note.sweepKey < 0) {
                continue;
            }
            moved[note.note] = r.moved;
            if (r.indirect) {
                indirect.insert(note.note);
            }
            if (r.moved.empty()) {
                (r.notJudged ? unjudged : dead).push_back(note.note);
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
                next != moved.end() && !it->second.empty() && it->second == next->second && !indirect.contains(it->first)) {
                same.push_back(json::array({it->first, next->first}));
            }
        }
        const Unanswered pairs = unanswered(*phrase, *with, *rest, watch);
        const std::size_t tested = moved.size();
        report["keys"] = json{{"mapped", phrase->keys.size()},
                              {"tested", tested},
                              {"dead", json{{"count", dead.size()}, {"notes", listed(dead)}}},
                              {"notJudged", json{{"count", unjudged.size()}, {"notes", listed(unjudged)}}},
                              {"weak", json{{"count", weak.size()}, {"worst", std::move(worst)}}},
                              {"sameAsNeighbour", json{{"count", same.size()}, {"pairs", listed(same, 8)}}},
                              {"silentSecondKey", json{{"tried", phrase->pairs.size()},
                                                       {"count", pairs.silent.size()},
                                                       {"pairs", listed(pairs.silent, 8)},
                                                       {"notJudged", pairs.notJudged.size()}}}};
    } else {
        std::size_t nothing = 0, unjudged = 0, weakCount = 0;
        int slowest = 0;
        for (const NoteResult& r : results) {
            nothing += r.moved.empty() && !r.notJudged ? 1 : 0;
            unjudged += r.notJudged ? 1 : 0;
            weakCount += !r.moved.empty() && r.peak < kWeak ? 1 : 0;
            slowest = std::max(slowest, r.firstMs);
        }
        json rows = json::array();
        for (std::size_t i = 0; i < std::min(results.size(), kListed); ++i) {
            rows.push_back(row(results[i]));
        }
        report["notes"] = json{{"nothingChanged", nothing},
                               {"notJudged", unjudged},
                               {"weak", weakCount},
                               {"slowestFirstResponseMs", slowest},
                               {"rows", std::move(rows)}};
    }

    if (cut) {
        report["partial"] = json{
            {"why", "the time ran out before all of it was played; ask again with a higher `maxSeconds`, or give the "
                    "rest as `notes`"},
            {"notTried", json{{"count", neverPressed.size()}, {"notes", listed(neverPressed, 88)}}},
            {"pairsNotTried", pairsDropped}};
    }

    // Motion, from the values themselves: a stop dead at speed, and whether anything still moves once the playing is
    // over. Animation a scene does on its own, which no route or key drives, is not seen here.
    {
        struct Stop {
            std::size_t frame;
            const std::string* target;
        };
        std::vector<Stop> stops;
        std::set<std::string> named;
        bool moving = false;
        for (const auto& [target, values] : with->driven) {
            for (const std::size_t f : hardStops(values)) {
                if (named.insert(fmt::format("{}@{}", target, f)).second) {
                    stops.push_back({f, &target});
                }
            }
            const std::size_t tail = values.size() > 121 ? values.size() - 120 : 1;
            for (std::size_t f = tail; f < values.size() && !moving; ++f) {
                moving = std::abs(values[f] - values[f - 1]) > 1e-5f;
            }
        }
        std::sort(stops.begin(), stops.end(), [](const Stop& a, const Stop& b) { return a.frame < b.frame; });
        json first = json::array();
        for (std::size_t i = 0; i < std::min<std::size_t>(stops.size(), 8); ++i) {
            first.push_back(json{{"at", round2(static_cast<double>(stops[i].frame) / kFps - kLeadSeconds)},
                                 {"target", *stops[i].target}});
        }
        report["motion"] = json{{"judged", with->driven.size()},
                                {"hardStops", json{{"count", stops.size()}, {"first", std::move(first)}}}};
        if (!sweep && !cut && !with->driven.empty()) {
            report["motion"]["holdsStillAfter"] = !moving;
        }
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
    // ADR-3456: a sweep turns no knob, so what only a knob moves is not "never moved" by it.
    std::vector<char> tried(watch.targets.size(), 0);
    for (const Output& o : watch.outputs) {
        const auto owned = [&o](const auto& all) {
            return std::any_of(all.begin(), all.end(), [&o](const auto& entry) {
                return entry.second.own.contains(static_cast<std::size_t>(o.route));
            });
        };
        const bool knobOnly = o.route < 0 ? watch.knobParameters.contains(o.path) && !watch.keyParameters.contains(o.path)
                                          : owned(watch.knobs) && !owned(watch.keys);
        if (!o.indirect && !(sweep && knobOnly)) {
            tried[static_cast<std::size_t>(o.target)] = 1;
        }
    }
    for (std::size_t t = 0; t < watch.targets.size(); ++t) {
        if (movedTarget[t] == 0 && tried[t] != 0) {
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
        if (output.indirect) {
            routes.back()["indirect"] = true;
        }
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
    {
        std::set<std::string> names;
        for (const NoteResult& r : results) {
            if (r.notJudged) {
                names.insert(fmt::format("key {}", phrase->notes[r.index].note));
            }
        }
        for (const NoteResult& r : results) { // another touch of it did something
            if (!r.moved.empty()) {
                names.erase(fmt::format("key {}", phrase->notes[r.index].note));
            }
        }
        if (ordinary) {
            for (const json& k : report["ordinary"]["knobs"]["notJudged"]) {
                names.insert(k.get<std::string>());
            }
        }
        if (!names.empty()) {
            const std::vector<std::string> first(names.begin(), std::next(names.begin(), static_cast<std::ptrdiff_t>(
                                                                                             std::min(names.size(), kListed))));
            cannot.push_back(fmt::format("{}{}: nothing was seen to change, but {} through other signals, which may have "
                                         "had nothing to say then. Not a fault by itself: play it at another moment with "
                                         "`notes` or `knobs` and look at the picture",
                                         fmt::join(first, ", "),
                                         names.size() > first.size() ? fmt::format(" and {} more", names.size() - first.size())
                                                                     : "",
                                         names.size() == 1 ? "it works" : "each works"));
        }
    }
    if (notJudged > 0) {
        cannot.push_back(fmt::format(
            "{} route(s) from sound or other signals that no key or knob reaches: the keys are judged on top of them, they are not judged", notJudged));
    }
    if (onBeat > 0) {
        cannot.push_back(fmt::format("{} route(s) that follow the beat or tempo: a live show takes those from a MIDI "
                                     "clock or the transport's tempo; a rehearsal runs the transport's and does not "
                                     "judge them",
                                     onBeat));
    }
    cannot.push_back("a controller layout kept on this computer, and how real hardware feels");
    report["notJudged"] = std::move(cannot);

    const auto strongest = std::max_element(score.begin(), score.end());
    if (strongest == score.end() || !(*strongest > 0.0)) {
        report["pictures"] = "nothing changed, so there is nothing to draw";
        return out;
    }
    const auto at = static_cast<std::size_t>(strongest - score.begin());
    const double moment = static_cast<double>(at) / kFps;
    report["strongestAt"] = round2(moment - kLeadSeconds);
    // What the keys had set at that moment, for the performance tools: set these values and profile.
    json values = json::object();
    for (const Target& t : watch.targets) {
        if (t.indirect) {
            continue; // the sound is in it too
        }
        std::vector<double> now;
        for (const auto& [path, series] : with->driven) {
            if (path == t.path && at < series.size()) {
                now.push_back(std::round(static_cast<double>(series[at]) * 1000.0) / 1000.0);
            }
        }
        if (!now.empty()) {
            values[t.path] = now.size() == 1 ? json(now.front()) : json(now);
        }
    }
    report["loudest"] = json{{"at", round2(moment - kLeadSeconds)}, {"values", std::move(values)}};
    if (!request.value("capture", true)) {
        return out;
    }
    out.sound = *sound;
    out.drawBy = after(1.0);
    plan(out.pictures, *phrase, **sound, moment, everyKey, everyKnob, results);
    return out;
}

} // namespace avgen::app
