#include "ui/edit/audio_logic.hpp"

#include "ui/kit/meter_logic.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fmt/format.h>
#include <filesystem>

namespace avgen::ui::edit {

using nlohmann::json;

namespace {

double number(const json& j, const char* key, double fallback = 0.0) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}
std::string text(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
json op(const char* o, std::string path, json value = nullptr) {
    json j{{"op", o}, {"path", std::move(path)}};
    if (!value.is_null()) {
        j["value"] = std::move(value);
    }
    return j;
}

} // namespace

std::string fileName(const std::string& path) {
    const std::size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

std::vector<StemRow> parseStems(const json& result) {
    std::vector<StemRow> out;
    const auto it = result.find("stems");
    if (it == result.end() || !it->is_array()) {
        return out;
    }
    for (const json& s : *it) {
        if (!s.is_object()) {
            continue;
        }
        StemRow r;
        r.index = out.size();
        r.key = text(s, "key");
        r.label = text(s, "label");
        r.role = text(s, "role").empty() ? "other" : text(s, "role");
        r.offsetSeconds = number(s, "offsetSeconds");
        r.gainDb = number(s, "gainDb");
        r.file = fileName(text(s, "path"));
        r.signalCount = static_cast<int>(number(s, "signalCount"));
        if (const auto a = s.find("analysis"); a != s.end() && a->is_object()) {
            r.analysed = a->value("analysed", false);
            r.silent = a->value("silent", false);
            r.durationSeconds = number(*a, "durationSeconds");
            if (const auto d = a->find("diagnostics"); d != a->end() && d->is_array()) {
                for (const json& one : *d) {
                    const std::string sev = text(one, "severity");
                    if (sev == "warning" || sev == "error") {
                        r.diagnostic = text(one, "message");
                        break;
                    }
                }
            }
        }
        out.push_back(std::move(r));
    }
    return out;
}

std::string stemKeyFromFile(const std::string& path, const std::vector<StemRow>& taken) {
    std::string base = std::filesystem::path(path).stem().string();
    std::string key;
    for (const char c : base) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0) {
            key.push_back(static_cast<char>(std::tolower(u)));
        } else if (!key.empty() && key.back() != '_') {
            key.push_back('_');
        }
    }
    while (!key.empty() && key.back() == '_') {
        key.pop_back();
    }
    if (key.empty()) {
        key = "stem";
    }
    const auto used = [&](const std::string& k) {
        return std::any_of(taken.begin(), taken.end(), [&](const StemRow& r) { return r.key == k; });
    };
    if (!used(key)) {
        return key;
    }
    for (int n = 2;; ++n) {
        std::string candidate = key + "_" + std::to_string(n);
        if (!used(candidate)) {
            return candidate;
        }
    }
}

double clampGainDb(double db) {
    if (!std::isfinite(db)) {
        return 0.0;
    }
    return std::clamp(std::round(db * 10.0) / 10.0, kMinGainDb, kMaxGainDb);
}

Meters parseMeters(const json& r) {
    Meters m;
    m.hasAudio = r.value("hasAudio", false);
    m.hasFrame = r.value("hasFrame", false);
    if (const auto b = r.find("bands"); b != r.end() && b->is_array()) {
        for (std::size_t i = 0; i < m.bands.size() && i < b->size(); ++i) {
            if ((*b)[i].is_number()) {
                m.bands[i] = std::clamp((*b)[i].get<float>(), 0.0f, 1.0f);
            }
        }
    }
    m.rms = std::clamp(static_cast<float>(number(r, "rms")), 0.0f, 1.0f);
    m.peak = std::clamp(static_cast<float>(number(r, "peak")), 0.0f, 1.0f);
    m.tempoBpm = number(r, "tempoBpm");
    m.beatPhase = number(r, "beatPhase");
    m.timeSeconds = number(r, "timeSeconds");
    if (const auto mu = r.find("musical"); mu != r.end() && mu->is_object()) {
        m.beatsPerBar = static_cast<int>(number(*mu, "beatsPerBar"));
        m.phraseBars = static_cast<int>(number(*mu, "phraseBars"));
        m.downbeatBeat = static_cast<int>(number(*mu, "downbeatBeat"));
        m.downbeatDetected = mu->value("downbeatDetected", false);
        m.phraseDetected = mu->value("phraseDetected", false);
    }
    return m;
}

std::string meterText(const Meters& m) {
    if (m.beatsPerBar <= 0) {
        return {};
    }
    return fmt::format("meter {} beats a bar, {}-bar phrases ({}), downbeat on beat {} ({})", m.beatsPerBar, m.phraseBars,
                       m.phraseDetected ? "detected" : "not detected", m.downbeatBeat,
                       m.downbeatDetected ? "detected" : "not detected");
}

float meterStep(float shown, float target, double dtSeconds) {
    return static_cast<float>(kit::meterFollow(shown, target, dtSeconds, kit::kMeterFallPerSecond));
}

Meters meterStep(const Meters& shown, const Meters& target, double dtSeconds) {
    Meters out = target;
    for (std::size_t i = 0; i < out.bands.size(); ++i) {
        out.bands[i] = meterStep(shown.bands[i], target.bands[i], dtSeconds);
    }
    out.rms = meterStep(shown.rms, target.rms, dtSeconds);
    out.peakHold = shown.peakHold;
    out.peak = static_cast<float>(
        kit::meterPeak(shown.peak, target.peak, dtSeconds, kit::kMeterFallPerSecond, out.peakHold));
    return out;
}

MainTrack parseMainTrack(const json& r) {
    MainTrack t;
    const auto a = r.find("audio");
    if (a == r.end() || !a->is_object()) {
        return t;
    }
    t.hasAudio = a->value("hasAudio", false);
    if (const auto aside = a->find("songNotInUse"); aside != a->end() && aside->is_object()) {
        t.setAside = text(*aside, "file");
    }
    t.file = fileName(text(*a, "file"));
    t.durationSeconds = number(*a, "durationSeconds");
    t.beatCount = static_cast<int>(number(*a, "beatCount"));
    t.tempoBpm = number(*a, "tempoBpm");
    t.tempoSource = text(*a, "tempoSource");
    return t;
}

AudioDocument parseAudioFeeds(const json& r) {
    AudioDocument d;
    if (const auto f = r.find("feeds"); f != r.end() && f->is_object()) {
        for (const auto& [name, value] : f->items()) {
            if (value.is_string()) {
                d.feeds[name] = value.get<std::string>();
            }
        }
    }
    if (const auto t = r.find("tempoOverride"); t != r.end() && t->is_object()) {
        d.hasTempo = true;
        d.tempoBpm = number(*t, "bpm");
    }
    if (const auto a = r.find("beatAnchor"); a != r.end() && a->is_number()) {
        d.anchor = a->get<double>();
    }
    return d;
}

std::vector<FeedChoice> feedChoices(const std::vector<StemRow>& stems) {
    std::vector<FeedChoice> out;
    out.push_back({"audio", "Mix"});
    for (const StemRow& s : stems) {
        out.push_back({"stem." + s.key, (s.label.empty() ? s.key : s.label) + " (stem)"});
    }
    for (const char* role : kStemRoles) {
        out.push_back({std::string("role.") + role, std::string("Any ") + role});
    }
    return out;
}

std::string feedLabel(const std::string& value, const std::vector<StemRow>& stems) {
    if (value.empty() || value == "audio") {
        return "Mix";
    }
    for (const FeedChoice& c : feedChoices(stems)) {
        if (c.value == value) {
            return c.label;
        }
    }
    // A value that names nothing known: "stem.gone" reads "gone (stem)", "role.bass" "Any bass", never the dotted name.
    if (value.rfind("stem.", 0) == 0) {
        return value.substr(5) + " (stem)";
    }
    if (value.rfind("role.", 0) == 0) {
        return "Any " + value.substr(5);
    }
    if (value.rfind("contact.", 0) == 0) {
        return "Contacts: " + value.substr(8);
    }
    return value;
}

std::string feedsOfStem(const AudioDocument& doc, const std::string& key) {
    std::string out;
    for (const FeedInfo& f : kFeeds) {
        const auto it = doc.feeds.find(f.name);
        if (it != doc.feeds.end() && it->second == "stem." + key) {
            out += out.empty() ? "" : ", ";
            out += f.name;
        }
    }
    return out;
}

json stemFieldPatch(std::size_t index, const std::string& key, const std::string& field, const json& value) {
    const std::string base = "/assets/stems/" + std::to_string(index);
    return json::array({op("test", base + "/key", key), op("add", base + "/" + field, value)});
}

json feedPatch(const AudioDocument& doc, const std::string& feed, const std::string& value) {
    const bool present = doc.feeds.contains(feed);
    if (value.empty() || value == "audio") {
        return present ? json::array({op("remove", "/feeds/" + feed)}) : json::array();
    }
    return json::array({op("add", "/feeds/" + feed, value)});
}

json tempoPatch(const AudioDocument& doc, double bpm) {
    json tempo{{"bpm", bpm}, {"source", "user"}};
    if (doc.anchor) {
        tempo["anchor"] = *doc.anchor;
    }
    return json::array({op("add", "/transport/tempo", std::move(tempo))});
}

json clearTempoPatch(const AudioDocument& doc) {
    return doc.hasTempo ? json::array({op("remove", "/transport/tempo")}) : json::array();
}

json anchorPatch(const AudioDocument& doc, double seconds) {
    json tempo{{"bpm", doc.tempoBpm}, {"source", "user"}, {"anchor", std::max(0.0, seconds)}};
    return json::array({op("add", "/transport/tempo", std::move(tempo))});
}

} // namespace avgen::ui::edit
