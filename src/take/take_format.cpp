#include "take/take_format.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace avgen::take {

namespace {

constexpr char kDeviceSeparator = '\x1f';

const char* actionName(TransportAction action) {
    switch (action) {
    case TransportAction::Play: return "play";
    case TransportAction::Pause: return "pause";
    case TransportAction::Stop: return "stop";
    case TransportAction::Seek: return "seek";
    case TransportAction::LoopOn: return "loopOn";
    case TransportAction::LoopOff: return "loopOff";
    }
    return "play";
}

std::optional<TransportAction> actionFromName(std::string_view name) {
    for (int i = 0; i <= static_cast<int>(TransportAction::LoopOff); ++i) {
        const auto action = static_cast<TransportAction>(i);
        if (name == actionName(action)) {
            return action;
        }
    }
    return std::nullopt;
}

std::optional<control::MidiKind> midiKindFromName(std::string_view name) {
    for (int i = 0; i <= static_cast<int>(control::MidiKind::Other); ++i) {
        const auto kind = static_cast<control::MidiKind>(i);
        if (name == control::midiKindName(kind)) {
            return kind;
        }
    }
    return std::nullopt;
}

} // namespace

bool TakeEvent::setText(std::string_view value) {
    const std::size_t n = std::min(value.size(), kTextCapacity - 1);
    text.fill('\0');
    std::memcpy(text.data(), value.data(), n);
    truncated = n != value.size();
    return !truncated;
}

std::string_view TakeEvent::textView() const {
    const auto end = std::find(text.begin(), text.end(), '\0');
    return {text.data(), static_cast<std::size_t>(end - text.begin())};
}

double TakeHeader::seconds() const {
    if (hasAudio()) {
        return static_cast<double>(frames) / static_cast<double>(sampleRate);
    }
    return endHostNs > startHostNs ? static_cast<double>(endHostNs - startHostNs) * 1e-9 : 0.0;
}

nlohmann::json headerToJson(const TakeHeader& h) {
    nlohmann::json j{{"format", kTakeFormat},
                     {"version", kTakeVersion},
                     {"name", h.name},
                     {"state", h.state},
                     {"startHostNs", h.startHostNs},
                     {"endHostNs", h.endHostNs},
                     {"frames", h.frames},
                     {"events", h.events},
                     {"droppedFrames", h.droppedFrames},
                     {"droppedEvents", h.droppedEvents},
                     {"refusedAddresses", h.refusedAddresses},
                     {"clippedSamples", h.clippedSamples},
                     {"setup", h.setup}};
    if (h.hasAudio()) {
        j["audio"] = {{"file", kAudioFile}, {"sampleRate", h.sampleRate}, {"channels", h.channels}, {"bits", 24}};
    }
    if (!h.problem.empty()) {
        j["problem"] = h.problem;
    }
    return j;
}

Result<TakeHeader> headerFromJson(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("format") || j["format"] != kTakeFormat) {
        return fail("this is not a take");
    }
    try {
        if (j.at("version").get<int>() != kTakeVersion) {
            return fail("this take was made by a different version of the app");
        }
        TakeHeader h;
        h.name = j.at("name").get<std::string>();
        h.state = j.at("state").get<std::string>();
        h.startHostNs = j.at("startHostNs").get<std::uint64_t>();
        h.endHostNs = j.value("endHostNs", std::uint64_t{0});
        h.frames = j.value("frames", std::uint64_t{0});
        h.events = j.value("events", std::uint64_t{0});
        h.droppedFrames = j.value("droppedFrames", std::uint64_t{0});
        h.droppedEvents = j.value("droppedEvents", std::uint64_t{0});
        h.refusedAddresses = j.value("refusedAddresses", std::uint64_t{0});
        h.clippedSamples = j.value("clippedSamples", std::uint64_t{0});
        h.problem = j.value("problem", std::string{});
        h.setup = j.value("setup", nlohmann::json::object());
        if (j.contains("audio")) {
            h.sampleRate = j["audio"].at("sampleRate").get<std::uint32_t>();
            h.channels = j["audio"].at("channels").get<std::uint32_t>();
        }
        return h;
    } catch (const nlohmann::json::exception&) {
        return fail("the take's description is damaged");
    }
}

std::string eventToLine(const TakeEvent& e) {
    nlohmann::json j;
    switch (e.kind) {
    case TakeEventKind::Midi:
        j = {{"k", "midi"},
             {"t", e.hostNs},
             {"type", control::midiKindName(e.midi.kind)},
             {"ch", e.midi.channel},
             {"d1", e.midi.data1},
             {"d2", e.midi.data2},
             {"v14", e.midi.value14},
             {"p", e.midi.param},
             {"dev", e.midi.device},
             {"f", e.midi.flags}};
        break;
    case TakeEventKind::Set:
    case TakeEventKind::Look:
    case TakeEventKind::Osc: {
        nlohmann::json args = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min<std::size_t>(e.argCount, TakeEvent::kMaxArgs); ++i) {
            args.push_back(e.args[i]);
        }
        const char* kind = e.kind == TakeEventKind::Set ? "set" : e.kind == TakeEventKind::Look ? "look" : "osc";
        const char* text = e.kind == TakeEventKind::Set ? "path" : e.kind == TakeEventKind::Look ? "what" : "addr";
        j = {{"k", kind}, {"t", e.hostNs}, {text, e.textView()}, {"args", args}};
        break;
    }
    case TakeEventKind::Transport:
        j = {{"k", "transport"}, {"t", e.hostNs}, {"action", actionName(e.action)}, {"pos", e.position}};
        break;
    case TakeEventKind::Tempo:
        j = {{"k", "tempo"}, {"t", e.hostNs}, {"bpm", e.position}};
        break;
    case TakeEventKind::BeatMark:
        j = {{"k", "beat"}, {"t", e.hostNs}, {"after", e.position}};
        break;
    case TakeEventKind::Scene:
        j = {{"k", "scene"}, {"t", e.hostNs}, {"name", e.textView()}};
        break;
    case TakeEventKind::Device: {
        const std::string_view text = e.textView();
        const std::size_t at = text.find(kDeviceSeparator);
        j = {{"k", "device"},
             {"t", e.hostNs},
             {"slot", e.slot},
             {"id", text.substr(0, at)},
             {"name", at == std::string_view::npos ? std::string_view{} : text.substr(at + 1)}};
        break;
    }
    case TakeEventKind::Clock:
        j = {{"k", "clock"}, {"t", e.hostNs}, {"sample", e.sample}};
        break;
    case TakeEventKind::Gap:
        j = {{"k", "gap"}, {"sample", e.sample}, {"frames", e.frames}};
        break;
    }
    // A device or scene name that is not valid UTF-8 is replaced, never a reason to stop recording.
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::optional<TakeEvent> eventFromLine(std::string_view line) {
    const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
    if (!j.is_object()) {
        return std::nullopt;
    }
    try {
        const std::string k = j.at("k").get<std::string>();
        TakeEvent e;
        if (k == "gap") {
            e.kind = TakeEventKind::Gap;
            e.sample = j.at("sample").get<std::uint64_t>();
            e.frames = j.at("frames").get<std::uint64_t>();
            return e;
        }
        e.hostNs = j.at("t").get<std::uint64_t>();
        if (k == "midi") {
            const auto kind = midiKindFromName(j.at("type").get<std::string>());
            if (!kind) {
                return std::nullopt;
            }
            e.kind = TakeEventKind::Midi;
            e.midi.kind = *kind;
            e.midi.channel = j.at("ch").get<std::uint8_t>();
            e.midi.data1 = j.at("d1").get<std::uint8_t>();
            e.midi.data2 = j.at("d2").get<std::uint8_t>();
            e.midi.value14 = j.at("v14").get<std::uint16_t>();
            e.midi.param = j.at("p").get<std::uint16_t>();
            e.midi.device = j.at("dev").get<std::uint16_t>();
            e.midi.flags = j.at("f").get<std::uint8_t>();
        } else if (k == "osc" || k == "set" || k == "look") {
            e.kind = k == "set" ? TakeEventKind::Set : k == "look" ? TakeEventKind::Look : TakeEventKind::Osc;
            if (!e.setText(j.at(k == "set" ? "path" : k == "look" ? "what" : "addr").get<std::string>())) {
                return std::nullopt; // a cut address could name something else
            }
            const nlohmann::json& args = j.at("args");
            e.argCount = static_cast<std::uint8_t>(std::min(args.size(), TakeEvent::kMaxArgs));
            for (std::size_t i = 0; i < e.argCount; ++i) {
                e.args[i] = args[i].get<float>();
            }
        } else if (k == "transport") {
            const auto action = actionFromName(j.at("action").get<std::string>());
            if (!action) {
                return std::nullopt;
            }
            e.kind = TakeEventKind::Transport;
            e.action = *action;
            e.position = j.at("pos").get<double>();
        } else if (k == "tempo") {
            e.kind = TakeEventKind::Tempo;
            e.position = j.at("bpm").get<double>();
        } else if (k == "beat") {
            e.kind = TakeEventKind::BeatMark;
            e.position = j.at("after").get<double>();
        } else if (k == "scene") {
            e.kind = TakeEventKind::Scene;
            e.setText(j.at("name").get<std::string>());
        } else if (k == "device") {
            e.kind = TakeEventKind::Device;
            e.slot = j.at("slot").get<std::uint16_t>();
            e.setText(j.at("id").get<std::string>() + kDeviceSeparator + j.at("name").get<std::string>());
        } else if (k == "clock") {
            e.kind = TakeEventKind::Clock;
            e.sample = j.at("sample").get<std::uint64_t>();
        } else {
            return std::nullopt;
        }
        return e;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

Result<void> writeHeader(const std::filesystem::path& takeDir, const TakeHeader& header) {
    const std::filesystem::path target = takeDir / kHeaderFile;
    std::filesystem::path partial = target;
    partial += ".tmp";
    const std::string text = headerToJson(header).dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    std::FILE* f = std::fopen(partial.string().c_str(), "wb");
    if (f == nullptr) {
        return fail("cannot write the take's description");
    }
    bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0;
#if defined(__unix__) || defined(__APPLE__)
    ok = ok && ::fsync(::fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(partial, target, ec);
    }
    if (!ok || ec) {
        std::filesystem::remove(partial, ec);
        return fail("cannot write the take's description");
    }
    return {};
}

bool validTakeName(std::string_view name) {
    if (name.empty() || name.size() > 64 || name.front() == ' ' || name.back() == ' ') {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' ||
               c == '-';
    });
}

TakeClock::TakeClock(const TakeHeader& header, const std::vector<TakeEvent>& events)
    : startHostNs_(header.startHostNs), sampleRate_(header.hasAudio() ? header.sampleRate : 0) {
    if (sampleRate_ == 0) {
        return;
    }
    for (const TakeEvent& e : events) {
        if (e.kind != TakeEventKind::Clock) {
            continue;
        }
        if (points_.empty() || (e.hostNs > points_.back().hostNs && e.sample > points_.back().sample)) {
            points_.push_back({e.hostNs, e.sample});
        }
    }
}

std::int64_t TakeClock::nanos(std::uint64_t hostNs) const {
    const auto signedDifference = [](std::uint64_t a, std::uint64_t b) {
        return a >= b ? static_cast<double>(a - b) : -static_cast<double>(b - a);
    };
    double ns = 0.0;
    if (points_.empty()) {
        ns = signedDifference(hostNs, startHostNs_);
    } else {
        const double rate = static_cast<double>(sampleRate_);
        const auto after = std::upper_bound(points_.begin(), points_.end(), hostNs,
                                            [](std::uint64_t t, const Point& p) { return t < p.hostNs; });
        double sample = 0.0;
        if (after == points_.begin() || after == points_.end()) {
            const Point& p = after == points_.begin() ? points_.front() : points_.back();
            sample = static_cast<double>(p.sample) + signedDifference(hostNs, p.hostNs) * rate * 1e-9;
        } else {
            const Point& a = *(after - 1);
            const Point& b = *after;
            sample = static_cast<double>(a.sample) + signedDifference(hostNs, a.hostNs) *
                                                         static_cast<double>(b.sample - a.sample) /
                                                         static_cast<double>(b.hostNs - a.hostNs);
        }
        ns = sample / rate * 1e9;
    }
    return std::max<std::int64_t>(0, std::llround(ns));
}

} // namespace avgen::take
