// ADR-3204: the answers a project keeps about its song. See song_answers.hpp.

#include "music/song_answers.hpp"

#include "music/calibration.hpp"

#include "analysis/meter.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>

namespace avgen::music {

using nlohmann::json;
namespace bt = providers::beat_this;
namespace ap = providers::apple;

double round4(double value) { return std::round(value * 10000.0) / 10000.0; }

namespace {

constexpr double kTimeSlack = 1e-3; // a time may sit this far past the song's end (rounding, a last frame)
constexpr double kMinBpm = 20.0;
constexpr double kMaxBpm = 400.0;
constexpr double kMaxDuration = 100000.0; // seconds: far past any song, well inside what a double holds exactly

constexpr std::array<const char*, 12> kTonics{"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

std::string clip(std::string text, std::size_t max) {
    if (text.size() > max) {
        text.resize(max);
    }
    return text;
}

bool finiteNumber(const json& j) { return j.is_number() && std::isfinite(j.get<double>()); }

// ---- checks on values (used when reading and when choosing) -----------------------------------------------------------

using Problem = std::optional<std::string>;

Problem checkFrom(const AnswerFrom& f) {
    if (f.source.empty() || f.source.size() > kMaxStoredName) {
        return "the source is empty or too long";
    }
    if (f.version.size() > kMaxStoredName) {
        return "the version is too long";
    }
    if (f.basis.size() > kMaxStoredText) {
        return "the basis is too long";
    }
    if (!std::isfinite(f.confidence) || f.confidence < 0.0 || f.confidence > 1.0) {
        return "the confidence is not between 0 and 1";
    }
    return std::nullopt;
}

Problem checkTimes(const std::vector<double>& t, double duration, const char* what) {
    if (t.size() > kMaxStoredBeats) {
        return fmt::format("{}: more than {} entries", what, kMaxStoredBeats);
    }
    double previous = -1.0;
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (!std::isfinite(t[i]) || t[i] < 0.0 || t[i] > duration + kTimeSlack) {
            return fmt::format("{}[{}] is not a time inside the song", what, i);
        }
        if (!(t[i] > previous)) {
            return fmt::format("{}[{}] is not later than the one before it", what, i);
        }
        previous = t[i];
    }
    return std::nullopt;
}

Problem checkBeats(const StoredBeats& b, double duration) {
    if (auto p = checkFrom(b.from)) {
        return p;
    }
    if (auto p = checkTimes(b.times, duration, "times")) {
        return p;
    }
    if (auto p = checkTimes(b.downbeats, duration, "downbeats")) {
        return p;
    }
    if (b.times.size() < 2) {
        return "fewer than two beats";
    }
    if (!std::isfinite(b.bpm) || b.bpm < kMinBpm || b.bpm > kMaxBpm) {
        return "the tempo is not between 20 and 400 beats a minute";
    }
    if (b.beatsPerBar && (*b.beatsPerBar < 2 || *b.beatsPerBar > 32)) {
        return "beats per bar is not between 2 and 32";
    }
    if (b.beatsPerBarNote.size() > kMaxStoredText) {
        return "the beats per bar note is too long";
    }
    return std::nullopt;
}

Problem checkSpans(const std::vector<std::pair<double, double>>& spans, double duration, const char* what) {
    double previousEnd = 0.0;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const auto [start, end] = spans[i];
        if (!std::isfinite(start) || !std::isfinite(end) || start < 0.0 || end > duration + kTimeSlack ||
            !(end > start)) {
            return fmt::format("{}[{}] is not a span inside the song", what, i);
        }
        if (start < previousEnd - 1e-6) {
            return fmt::format("{}[{}] starts before the one before it ends", what, i);
        }
        previousEnd = end;
    }
    return std::nullopt;
}

Problem checkSections(const StoredSections& s, double duration) {
    if (auto p = checkFrom(s.from)) {
        return p;
    }
    if (s.list.empty() || s.list.size() > kMaxStoredSections) {
        return "there are no sections, or too many";
    }
    std::vector<std::pair<double, double>> spans;
    for (const StoredSection& x : s.list) {
        spans.emplace_back(x.start, x.end);
        if (!analysis::sectionFunctionFromName(x.function) || x.label.size() > kMaxStoredName) {
            return "a section has a function or label that is not valid";
        }
        for (const double v : {x.labelConfidence, x.startConfidence, x.energy, x.density}) {
            if (!std::isfinite(v) || v < 0.0 || v > 1.0) {
                return "a section has a value that is not between 0 and 1";
            }
        }
        if (x.group < -1 || x.group > 100000 || x.occurrence < 0 || x.occurrence > 100000) {
            return "a section has a group or occurrence out of range";
        }
    }
    return checkSpans(spans, duration, "list");
}

Problem checkKey(const StoredKey& k, double duration) {
    if (auto p = checkFrom(k.from)) {
        return p;
    }
    if (k.ranges.empty() || k.ranges.size() > kMaxStoredKeyRanges || k.alternatives.size() > kMaxStoredAlternatives) {
        return "there are no key ranges, or too many";
    }
    std::vector<std::pair<double, double>> spans;
    for (const StoredKeyRange& r : k.ranges) {
        spans.emplace_back(r.start, r.end);
        if (r.tonic < 0 || r.tonic > 11) {
            return "a key range has a tonic that is not one of the twelve";
        }
    }
    for (const StoredKeyAlternative& a : k.alternatives) {
        if (a.tonic < 0 || a.tonic > 11 || a.relation.size() > kMaxStoredName) {
            return "an alternative key is not valid";
        }
    }
    return checkSpans(spans, duration, "ranges");
}

// ---- JSON out ---------------------------------------------------------------------------------------------------------

json fromJsonOf(const AnswerFrom& f) {
    return json{{"source", f.source}, {"version", f.version}, {"confidence", f.confidence}, {"basis", f.basis}};
}

json beatsJson(const StoredBeats& b) {
    json j = fromJsonOf(b.from);
    j["times"] = b.times;
    j["downbeats"] = b.downbeats;
    j["bpm"] = b.bpm;
    if (b.beatsPerBar) {
        j["beatsPerBar"] = *b.beatsPerBar;
    }
    if (!b.beatsPerBarNote.empty()) {
        j["beatsPerBarNote"] = b.beatsPerBarNote;
    }
    return j;
}

json sectionsJson(const StoredSections& s) {
    json j = fromJsonOf(s.from);
    json list = json::array();
    for (const StoredSection& x : s.list) {
        list.push_back(json{{"function", x.function},
                            {"label", x.label},
                            {"start", x.start},
                            {"end", x.end},
                            {"labelConfidence", x.labelConfidence},
                            {"startConfidence", x.startConfidence},
                            {"group", x.group},
                            {"occurrence", x.occurrence},
                            {"energy", x.energy},
                            {"density", x.density}});
    }
    j["list"] = std::move(list);
    return j;
}

json keyJson(const StoredKey& k) {
    json j = fromJsonOf(k.from);
    json ranges = json::array();
    for (const StoredKeyRange& r : k.ranges) {
        ranges.push_back(json{{"start", r.start}, {"end", r.end}, {"tonic", tonicName(r.tonic)},
                              {"mode", r.minor ? "minor" : "major"}});
    }
    j["ranges"] = std::move(ranges);
    json alts = json::array();
    for (const StoredKeyAlternative& a : k.alternatives) {
        alts.push_back(json{{"tonic", tonicName(a.tonic)}, {"mode", a.minor ? "minor" : "major"}, {"relation", a.relation}});
    }
    j["alternatives"] = std::move(alts);
    return j;
}

template <typename T, typename F>
json answerJson(const Answer<T>& a, F&& toJson) {
    return a.value ? toJson(*a.value) : json{{"reason", a.reason}};
}

// ---- JSON in ----------------------------------------------------------------------------------------------------------

// A reader over one object: each accessor returns a value or an error naming the place.
struct Obj {
    const json& j;
    std::string where;

    Result<void> only(std::initializer_list<const char*> keys, bool strict) const {
        if (!strict) {
            return {};
        }
        for (const auto& [k, v] : j.items()) {
            if (std::find_if(keys.begin(), keys.end(), [&](const char* x) { return k == x; }) == keys.end()) {
                return fail("{}: '{}' is not a key it takes", where, k);
            }
        }
        return {};
    }
    Result<double> number(const char* key) const {
        const auto it = j.find(key);
        if (it == j.end() || !finiteNumber(*it)) {
            return fail("{}.{} must be a number", where, key);
        }
        return it->get<double>();
    }
    Result<int> integer(const char* key, int lo, int hi) const {
        const auto it = j.find(key);
        if (it == j.end() || !it->is_number_integer()) {
            return fail("{}.{} must be a whole number", where, key);
        }
        const auto v = it->get<std::int64_t>();
        if (v < lo || v > hi) {
            return fail("{}.{} is out of range", where, key);
        }
        return static_cast<int>(v);
    }
    Result<std::string> text(const char* key, std::size_t max, bool required = true) const {
        const auto it = j.find(key);
        if (it == j.end()) {
            return required ? Result<std::string>(fail("{}.{} is missing", where, key)) : Result<std::string>(std::string{});
        }
        if (!it->is_string()) {
            return fail("{}.{} must be text", where, key);
        }
        const std::string& s = it->get_ref<const std::string&>();
        if (s.size() > max) {
            return fail("{}.{} is too long", where, key);
        }
        return s;
    }
    Result<const json*> list(const char* key, std::size_t max, bool required = true) const {
        const auto it = j.find(key);
        if (it == j.end()) {
            if (required) {
                return fail("{}.{} is missing", where, key);
            }
            static const json empty = json::array();
            return &empty;
        }
        if (!it->is_array() || it->size() > max) {
            return fail("{}.{} must be a list of at most {}", where, key, max);
        }
        return &*it;
    }
};

Result<std::vector<double>> readTimes(const Obj& o, const char* key, bool required) {
    auto list = o.list(key, kMaxStoredBeats, required);
    if (!list) {
        return std::unexpected(list.error());
    }
    std::vector<double> out;
    out.reserve((*list)->size());
    for (const json& v : **list) {
        if (!finiteNumber(v)) {
            return fail("{}.{} holds something that is not a number", o.where, key);
        }
        out.push_back(v.get<double>());
    }
    return out;
}

Result<AnswerFrom> readFrom(const Obj& o) {
    AnswerFrom f;
    auto source = o.text("source", kMaxStoredName);
    auto version = o.text("version", kMaxStoredName);
    auto confidence = o.number("confidence");
    auto basis = o.text("basis", kMaxStoredText);
    if (!source) return std::unexpected(source.error());
    if (!version) return std::unexpected(version.error());
    if (!confidence) return std::unexpected(confidence.error());
    if (!basis) return std::unexpected(basis.error());
    f.source = std::move(*source);
    f.version = std::move(*version);
    f.confidence = *confidence;
    f.basis = std::move(*basis);
    return f;
}

Result<StoredBeats> readBeats(const json& j, double duration, bool strict) {
    const Obj o{j, "songAnalysis.beats"};
    if (!j.is_object()) {
        return fail("songAnalysis.beats must be an object");
    }
    if (auto r = o.only({"source", "version", "confidence", "basis", "times", "downbeats", "bpm", "beatsPerBar",
                         "beatsPerBarNote"}, strict); !r) {
        return std::unexpected(r.error());
    }
    StoredBeats b;
    auto from = readFrom(o);
    auto times = readTimes(o, "times", true);
    auto downbeats = readTimes(o, "downbeats", false);
    auto bpm = o.number("bpm");
    auto note = o.text("beatsPerBarNote", kMaxStoredText, false);
    if (!from) return std::unexpected(from.error());
    if (!times) return std::unexpected(times.error());
    if (!downbeats) return std::unexpected(downbeats.error());
    if (!bpm) return std::unexpected(bpm.error());
    if (!note) return std::unexpected(note.error());
    b.from = std::move(*from);
    b.times = std::move(*times);
    b.downbeats = std::move(*downbeats);
    b.bpm = *bpm;
    b.beatsPerBarNote = std::move(*note);
    if (j.contains("beatsPerBar")) {
        auto per = o.integer("beatsPerBar", 2, 32);
        if (!per) return std::unexpected(per.error());
        b.beatsPerBar = *per;
    }
    if (auto p = checkBeats(b, duration)) {
        return fail("songAnalysis.beats: {}", *p);
    }
    return b;
}

Result<StoredSections> readSections(const json& j, double duration, bool strict) {
    const Obj o{j, "songAnalysis.sections"};
    if (!j.is_object()) {
        return fail("songAnalysis.sections must be an object");
    }
    if (auto r = o.only({"source", "version", "confidence", "basis", "list"}, strict); !r) {
        return std::unexpected(r.error());
    }
    auto from = readFrom(o);
    auto list = o.list("list", kMaxStoredSections);
    if (!from) return std::unexpected(from.error());
    if (!list) return std::unexpected(list.error());
    StoredSections s;
    s.from = std::move(*from);
    std::size_t index = 0;
    for (const json& e : **list) {
        const Obj eo{e, fmt::format("songAnalysis.sections.list[{}]", index++)};
        if (!e.is_object()) {
            return fail("{} must be an object", eo.where);
        }
        if (auto r = eo.only({"function", "label", "start", "end", "labelConfidence", "startConfidence", "group",
                              "occurrence", "energy", "density"}, strict); !r) {
            return std::unexpected(r.error());
        }
        StoredSection x;
        auto function = eo.text("function", kMaxStoredName);
        auto label = eo.text("label", kMaxStoredName, false);
        auto start = eo.number("start");
        auto end = eo.number("end");
        auto lc = eo.number("labelConfidence");
        auto sc = eo.number("startConfidence");
        auto group = eo.integer("group", -1, 100000);
        auto occurrence = eo.integer("occurrence", 0, 100000);
        auto energy = eo.number("energy");
        auto density = eo.number("density");
        if (!function) return std::unexpected(function.error());
        if (!label) return std::unexpected(label.error());
        if (!start) return std::unexpected(start.error());
        if (!end) return std::unexpected(end.error());
        if (!lc) return std::unexpected(lc.error());
        if (!sc) return std::unexpected(sc.error());
        if (!group) return std::unexpected(group.error());
        if (!occurrence) return std::unexpected(occurrence.error());
        if (!energy) return std::unexpected(energy.error());
        if (!density) return std::unexpected(density.error());
        x = {std::move(*function), std::move(*label), *start, *end, *lc, *sc, *group, *occurrence, *energy, *density};
        s.list.push_back(std::move(x));
    }
    if (auto p = checkSections(s, duration)) {
        return fail("songAnalysis.sections: {}", *p);
    }
    return s;
}

Result<StoredKey> readKey(const json& j, double duration, bool strict) {
    const Obj o{j, "songAnalysis.key"};
    if (!j.is_object()) {
        return fail("songAnalysis.key must be an object");
    }
    if (auto r = o.only({"source", "version", "confidence", "basis", "ranges", "alternatives"}, strict); !r) {
        return std::unexpected(r.error());
    }
    auto from = readFrom(o);
    auto ranges = o.list("ranges", kMaxStoredKeyRanges);
    auto alts = o.list("alternatives", kMaxStoredAlternatives, false);
    if (!from) return std::unexpected(from.error());
    if (!ranges) return std::unexpected(ranges.error());
    if (!alts) return std::unexpected(alts.error());
    StoredKey k;
    k.from = std::move(*from);
    const auto tonicOf = [](const Obj& eo, const std::string& tonic, const std::string& mode, int& t, bool& minor) -> Result<void> {
        const auto named = tonicFromName(tonic);
        if (!named || (mode != "major" && mode != "minor")) {
            return fail("{}: not a key (tonic C to B, mode major or minor)", eo.where);
        }
        t = *named;
        minor = mode == "minor";
        return {};
    };
    std::size_t index = 0;
    for (const json& e : **ranges) {
        const Obj eo{e, fmt::format("songAnalysis.key.ranges[{}]", index++)};
        if (!e.is_object()) {
            return fail("{} must be an object", eo.where);
        }
        if (auto r = eo.only({"start", "end", "tonic", "mode"}, strict); !r) {
            return std::unexpected(r.error());
        }
        auto start = eo.number("start");
        auto end = eo.number("end");
        auto tonic = eo.text("tonic", kMaxStoredName);
        auto mode = eo.text("mode", kMaxStoredName);
        if (!start) return std::unexpected(start.error());
        if (!end) return std::unexpected(end.error());
        if (!tonic) return std::unexpected(tonic.error());
        if (!mode) return std::unexpected(mode.error());
        StoredKeyRange r;
        r.start = *start;
        r.end = *end;
        if (auto ok = tonicOf(eo, *tonic, *mode, r.tonic, r.minor); !ok) {
            return std::unexpected(ok.error());
        }
        k.ranges.push_back(r);
    }
    index = 0;
    for (const json& e : **alts) {
        const Obj eo{e, fmt::format("songAnalysis.key.alternatives[{}]", index++)};
        if (!e.is_object()) {
            return fail("{} must be an object", eo.where);
        }
        if (auto r = eo.only({"tonic", "mode", "relation"}, strict); !r) {
            return std::unexpected(r.error());
        }
        auto tonic = eo.text("tonic", kMaxStoredName);
        auto mode = eo.text("mode", kMaxStoredName);
        auto relation = eo.text("relation", kMaxStoredName, false);
        if (!tonic) return std::unexpected(tonic.error());
        if (!mode) return std::unexpected(mode.error());
        if (!relation) return std::unexpected(relation.error());
        StoredKeyAlternative a;
        a.relation = std::move(*relation);
        if (auto ok = tonicOf(eo, *tonic, *mode, a.tonic, a.minor); !ok) {
            return std::unexpected(ok.error());
        }
        k.alternatives.push_back(std::move(a));
    }
    if (auto p = checkKey(k, duration)) {
        return fail("songAnalysis.key: {}", *p);
    }
    return k;
}

// One answer: a value, or {"reason": ...}. `problem` receives why a value could not be read, in lenient mode.
template <typename T, typename Reader>
Result<Answer<T>> readAnswer(const json& block, const char* key, double duration, bool strict, Reader&& read) {
    const auto it = block.find(key);
    if (it == block.end() || !it->is_object()) {
        return fail("songAnalysis.{} must be an object holding an answer or a reason", key);
    }
    Answer<T> a;
    if (!it->contains("source") && it->contains("reason")) {
        if (strict) {
            for (const auto& [k, v] : it->items()) {
                if (k != "reason") {
                    return fail("songAnalysis.{}: '{}' is not a key a reason takes", key, k);
                }
            }
        }
        if (!(*it)["reason"].is_string() || (*it)["reason"].get_ref<const std::string&>().size() > kMaxStoredText) {
            return fail("songAnalysis.{}.reason must be text", key);
        }
        a.reason = (*it)["reason"].get<std::string>();
        return a;
    }
    auto value = read(*it, duration, strict);
    if (!value) {
        return std::unexpected(value.error());
    }
    a.value = std::move(*value);
    return a;
}

template <typename T, typename Reader>
Result<void> takeAnswer(const json& block, const char* key, double duration, bool strict, Reader read, Answer<T>& dst,
                        std::vector<std::string>* problems) {
    auto a = readAnswer<T>(block, key, duration, strict, read);
    if (!a) {
        if (strict) {
            return std::unexpected(a.error());
        }
        // A part that cannot be read is no answer, and the others stand.
        if (problems != nullptr) {
            problems->push_back(a.error().message + "; it was left out");
        }
        dst = {};
        dst.reason = fmt::format("the stored {} could not be read: {}", key, a.error().message);
        return {};
    }
    dst = std::move(*a);
    return {};
}

Result<SongAnswers> readBlock(const json& block, bool strict, std::vector<std::string>* problems) {
    if (!block.is_object()) {
        return fail("songAnalysis must be an object");
    }
    const Obj o{block, "songAnalysis"};
    if (auto r = o.only({"song", "durationSeconds", "beats", "sections", "key"}, strict); !r) {
        return std::unexpected(r.error());
    }
    auto song = o.text("song", 32);
    auto duration = o.number("durationSeconds");
    if (!song) return std::unexpected(song.error());
    if (!duration) return std::unexpected(duration.error());
    const bool hex = song->size() == 32 && std::all_of(song->begin(), song->end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
    if (!hex) {
        return fail("songAnalysis.song must be 32 lower-case hex characters");
    }
    if (!(*duration > 0.0) || *duration > kMaxDuration) {
        return fail("songAnalysis.durationSeconds must be a song length in seconds");
    }
    SongAnswers out;
    out.song = std::move(*song);
    out.durationSeconds = *duration;
    if (auto r = takeAnswer<StoredBeats>(block, "beats", out.durationSeconds, strict, readBeats, out.beats, problems); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = takeAnswer<StoredSections>(block, "sections", out.durationSeconds, strict, readSections, out.sections,
                                            problems); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = takeAnswer<StoredKey>(block, "key", out.durationSeconds, strict, readKey, out.key, problems); !r) {
        return std::unexpected(r.error());
    }
    return out;
}

} // namespace

json SongAnswers::toJson() const {
    return json{{"song", song},
                {"durationSeconds", durationSeconds},
                {"beats", answerJson(beats, beatsJson)},
                {"sections", answerJson(sections, sectionsJson)},
                {"key", answerJson(key, keyJson)}};
}

Result<SongAnswers> SongAnswers::fromJson(const json& block) {
    try {
        return readBlock(block, true, nullptr);
    } catch (const json::exception& e) {
        return fail("songAnalysis: {}", e.what());
    }
}

std::optional<SongAnswers> SongAnswers::fromJsonLenient(const json& block, std::vector<std::string>& problems) {
    if (block.is_null()) {
        return std::nullopt;
    }
    try {
        auto r = readBlock(block, false, &problems);
        if (!r) {
            problems.push_back(r.error().message + "; the stored analysis was ignored");
            return std::nullopt;
        }
        return std::move(*r);
    } catch (const json::exception& e) {
        problems.push_back(std::string("songAnalysis could not be read (") + e.what() + "); it was ignored");
        return std::nullopt;
    }
}

// ---- names ------------------------------------------------------------------------------------------------------------

const char* tonicName(int tonic) { return kTonics[static_cast<std::size_t>(std::clamp(tonic, 0, 11))]; }

std::optional<int> tonicFromName(std::string_view name) {
    for (std::size_t i = 0; i < kTonics.size(); ++i) {
        if (name == kTonics[i]) {
            return static_cast<int>(i);
        }
    }
    // The flats Apple might write.
    static const std::array<std::pair<const char*, int>, 5> flats{{{"Db", 1}, {"Eb", 3}, {"Gb", 6}, {"Ab", 8}, {"Bb", 10}}};
    for (const auto& [n, i] : flats) {
        if (name == n) {
            return i;
        }
    }
    return std::nullopt;
}

std::string keyName(int tonic, bool minor) { return std::string(tonicName(tonic)) + (minor ? " minor" : " major"); }

// ---- the beat clock from stored beats -----------------------------------------------------------------------------------

StoredGrid gridFromStoredBeats(const StoredBeats& b, std::span<const analysis::AnalysisFrame> frames, float binHz) {
    StoredGrid out;
    out.beats.tempoBpm = static_cast<float>(b.bpm);
    out.beats.confidence = static_cast<float>(b.from.confidence);
    out.beats.beatTimes = b.times;
    out.beatsPerBar = b.beatsPerBar.value_or(0);
    const int per = out.beatsPerBar > 0 ? out.beatsPerBar : 4;
    out.meter = analysis::estimateMeter(frames, out.beats.beatTimes, binHz, per);
    if (out.beatsPerBar > 0 && !b.downbeats.empty() && !out.beats.beatTimes.empty()) {
        // Each bar line to its nearest beat; the phase most of them share is the downbeat.
        const std::vector<double>& t = out.beats.beatTimes;
        std::vector<int> votes(static_cast<std::size_t>(per), 0);
        int counted = 0;
        for (const double d : b.downbeats) {
            const auto it = std::lower_bound(t.begin(), t.end(), d);
            std::size_t i = static_cast<std::size_t>(it - t.begin());
            if (i >= t.size() || (i > 0 && d - t[i - 1] < t[i] - d)) {
                i = i > 0 ? i - 1 : 0;
            }
            // A bar line far from every beat (more than half a beat) is not on this grid: it does not vote.
            const double interval = t.size() > 1 ? (i + 1 < t.size() ? t[i + 1] - t[i] : t[i] - t[i - 1]) : 0.0;
            if (std::fabs(t[i] - d) > 0.5 * interval) {
                continue;
            }
            ++votes[i % static_cast<std::size_t>(per)];
            ++counted;
        }
        if (counted > 0) {
            const auto best = static_cast<std::size_t>(std::max_element(votes.begin(), votes.end()) - votes.begin());
            out.meter.valid = true;
            out.meter.downbeat = static_cast<int>(best);
            out.meter.downbeatConfidence = static_cast<float>(votes[best]) / static_cast<float>(counted);
        }
    }
    return out;
}

analysis::SongStructure structureFromStored(const StoredSections& s, double durationSeconds, double bpm) {
    analysis::SongStructure out;
    out.durationSeconds = durationSeconds;
    out.tempoBpm = static_cast<float>(bpm);
    for (const StoredSection& x : s.list) {
        analysis::SongSection section;
        section.function = analysis::sectionFunctionFromName(x.function).value_or(analysis::SectionFunction::Other);
        section.label = x.label;
        section.startSeconds = x.start;
        section.endSeconds = x.end;
        section.labelConfidence = static_cast<float>(x.labelConfidence);
        section.startConfidence = static_cast<float>(x.startConfidence);
        section.endConfidence = static_cast<float>(x.startConfidence);
        section.repetitionGroup = x.group;
        section.occurrence = x.occurrence;
        section.energy = static_cast<float>(x.energy);
        section.density = static_cast<float>(x.density);
        out.sections.push_back(std::move(section));
    }
    return out;
}

// ---- choosing ---------------------------------------------------------------------------------------------------------

namespace {

std::vector<double> roundedAscending(const std::vector<double>& in, double duration) {
    std::vector<double> out;
    out.reserve(in.size());
    for (const double v : in) {
        const double r = round4(v);
        if (std::isfinite(v) && r >= 0.0 && r <= duration && (out.empty() || r > out.back())) {
            out.push_back(r);
        }
    }
    return out;
}

double bpmOf(const std::vector<double>& times) {
    if (times.size() < 2) {
        return 0.0;
    }
    std::vector<double> d;
    d.reserve(times.size() - 1);
    for (std::size_t i = 1; i < times.size(); ++i) {
        d.push_back(times[i] - times[i - 1]);
    }
    std::nth_element(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(d.size() / 2), d.end());
    const double median = d[d.size() / 2];
    if (!(median > 0.0)) {
        return 0.0;
    }
    // The model places beats on 20 ms frames, so the middle gap alone reads 125 for a song at 124. The mean of the
    // regular gaps (within a fifth of the middle one) does not; a missed or extra beat is left out of it.
    double sum = 0.0;
    int count = 0;
    for (const double gap : d) {
        if (std::fabs(gap - median) <= 0.2 * median) {
            sum += gap;
            ++count;
        }
    }
    return round4(60.0 * count / sum);
}

constexpr std::size_t kLeastBeats = 8; // two bars: fewer is no grid to build on

std::optional<StoredBeats> beatsFromBeatThis(const bt::BeatThisResult& r, const std::string& version, double duration,
                                             std::string& why) {
    StoredBeats b;
    b.times = roundedAscending(r.beats, duration);
    b.downbeats = roundedAscending(r.downbeats, duration);
    if (b.times.size() < kLeastBeats) {
        why = fmt::format("it found only {} beat(s)", b.times.size());
        return std::nullopt;
    }
    b.bpm = bpmOf(b.times);
    b.from = {kSourceBeatThis, clip(version, kMaxStoredName), round4(std::clamp<double>(r.confidence, 0.0, 1.0)),
              fmt::format("the model's own probability at its {} beats, halved when its bar lines disagree ({} bar lines)",
                          b.times.size(), b.downbeats.size())};
    const auto& per = r.beatsPerBar;
    if (per.value && *per.value >= 3) {
        b.beatsPerBar = *per.value;
        b.beatsPerBarNote = clip(per.note, kMaxStoredText);
    } else if (per.value) {
        // Two beats a bar is usually half of four.
        b.beatsPerBarNote = fmt::format("the model counted {} beats between bar lines, which is usually half a bar; "
                                        "the engine's 4 is assumed", *per.value);
    } else {
        b.beatsPerBarNote = clip((per.note.empty() ? std::string("the bars were not clear enough to count") : per.note) +
                                     "; the engine's 4 is assumed", kMaxStoredText);
    }
    if (auto p = checkBeats(b, duration)) {
        why = *p;
        return std::nullopt;
    }
    return b;
}

std::optional<StoredBeats> beatsFromEngine(const EngineAnswers& e, double duration, std::string& why) {
    StoredBeats b;
    b.times = roundedAscending(e.beats.beatTimes, duration);
    if (b.times.size() < 2) {
        why = "the engine's beat tracker found no beats";
        return std::nullopt;
    }
    b.bpm = bpmOf(b.times);
    b.from = {kSourceEngine, clip(e.version, kMaxStoredName), round4(std::clamp<double>(e.beats.confidence, 0.0, 1.0)),
              fmt::format("the beat tracker's own confidence over the mix, {} beats", b.times.size())};
    b.beatsPerBarNote = "the engine does not detect beats per bar; 4 is assumed";
    if (auto p = checkBeats(b, duration)) {
        why = *p;
        return std::nullopt;
    }
    return b;
}

std::optional<StoredSections> sectionsFromStructure(const analysis::SongStructure& s, AnswerFrom from, double duration,
                                                    std::string& why) {
    StoredSections out;
    out.from = std::move(from);
    double startSum = 0.0;
    int starts = 0;
    for (std::size_t i = 0; i < s.sections.size(); ++i) {
        const analysis::SongSection& x = s.sections[i];
        StoredSection y;
        y.function = analysis::sectionFunctionName(x.function);
        y.label = clip(x.label, kMaxStoredName);
        y.start = round4(x.startSeconds);
        y.end = round4(std::min<double>(x.endSeconds, duration));
        y.labelConfidence = round4(std::clamp<double>(x.labelConfidence, 0.0, 1.0));
        y.startConfidence = round4(std::clamp<double>(x.startConfidence, 0.0, 1.0));
        y.group = x.repetitionGroup;
        y.occurrence = x.occurrence;
        y.energy = round4(std::clamp<double>(x.energy, 0.0, 1.0));
        y.density = round4(std::clamp<double>(x.density, 0.0, 1.0));
        if (i > 0) {
            startSum += y.startConfidence;
            ++starts;
        }
        out.list.push_back(std::move(y));
    }
    if (out.from.source == kSourceEngine) {
        out.from.confidence = starts > 0 ? round4(startSum / starts) : 0.0;
        out.from.basis = fmt::format("each start's strength in the engine's own change curve (mean over {} starts)", starts);
    } else {
        out.from.confidence = starts > 0 ? round4(startSum / starts) : 0.0;
        out.from.basis = fmt::format("each start's strength in the engine's own change curve (mean over {} starts); "
                                     "Apple states none of its own", starts);
    }
    if (auto p = checkSections(out, duration)) {
        why = *p;
        return std::nullopt;
    }
    return out;
}

std::pair<int, bool> dominantKey(const std::vector<StoredKeyRange>& ranges) {
    std::map<std::pair<int, bool>, double> total;
    for (const StoredKeyRange& r : ranges) {
        total[{r.tonic, r.minor}] += r.end - r.start;
    }
    return std::max_element(total.begin(), total.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
}

std::optional<StoredKey> keyFromApple(const ap::AppleAnalysis& a, const std::string& version,
                                      const std::optional<StoredKey>& engine, double duration, std::string& why) {
    StoredKey k;
    std::vector<ap::KeyRange> in = a.keys;
    std::stable_sort(in.begin(), in.end(), [](const auto& x, const auto& y) { return x.start < y.start; });
    double edge = 0.0;
    for (const ap::KeyRange& r : in) {
        const auto tonic = tonicFromName(r.tonic);
        if (!tonic || (r.mode != "major" && r.mode != "minor")) {
            why = "it named a key this program does not know (" + clip(r.tonic + " " + r.mode, 40) + ")";
            return std::nullopt;
        }
        StoredKeyRange x;
        x.start = round4(std::max(r.start, edge));
        x.end = round4(std::min(r.end, duration));
        x.tonic = *tonic;
        x.minor = r.mode == "minor";
        if (!(x.end > x.start)) {
            continue; // outside the song, or swallowed by the range before it
        }
        edge = x.end;
        if (!k.ranges.empty() && k.ranges.back().tonic == x.tonic && k.ranges.back().minor == x.minor &&
            x.start - k.ranges.back().end < 1e-6) {
            k.ranges.back().end = x.end; // the same key carried on: one range
        } else {
            k.ranges.push_back(x);
        }
    }
    if (k.ranges.empty()) {
        why = "it gave no key range inside the song";
        return std::nullopt;
    }
    // Apple gives no confidence. It is about how often Apple's key was exactly right on annotated songs where the engine's
    // own reading agreed with it and where it did not (ADR-3204, ADR-3211).
    const auto mine = dominantKey(k.ranges);
    bool agrees = false;
    std::string basis;
    if (engine) {
        const auto theirs = dominantKey(engine->ranges);
        agrees = mine == theirs;
        basis = agrees ? "the engine's own reading of the pitches names the same key (exactly right 85% of the time on "
                         "499 test songs where the two agreed, 73% on the hardest set)"
                       : "the engine's own reading names another key (Apple was exactly right 63% of the time on 429 "
                         "test songs where the two disagreed)";
        if (!agrees) {
            k.alternatives.push_back({theirs.first, theirs.second, "the engine's reading"});
        }
    } else {
        basis = "there was no reading of the engine's to compare with, so the lower of the two measured rates is used";
    }
    k.from = {kSourceApple, clip(version, kMaxStoredName), agrees ? kAppleKeyAgreed : kAppleKeyAlone, std::move(basis)};
    if (auto p = checkKey(k, duration)) {
        why = *p;
        return std::nullopt;
    }
    return k;
}

} // namespace

std::vector<double> appleSectionStarts(const ap::AppleAnalysis& apple, double durationSeconds) {
    std::vector<double> out;
    for (const ap::Section& s : apple.sections) {
        const double t = round4(s.start);
        if (std::isfinite(s.start) && t >= 1.0 && t < durationSeconds) {
            out.push_back(t);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Chosen chooseAnswers(const ChooseInputs& in) {
    Chosen out;
    SongAnswers& a = out.answers;
    a.song = in.song;
    a.durationSeconds = round4(in.durationSeconds);
    const double duration = a.durationSeconds;
    const auto passed = [&](const char* part, const char* source, std::string why) {
        out.passedOver.push_back({part, source, std::move(why)});
    };
    const auto whyNot = [](const providers::Unavailable& u) {
        return u.cancelled ? std::string("it was cancelled") : u.reason;
    };

    // ---- beats ----
    {
        std::string why = "it was not asked";
        if (in.beatThis) {
            if (*in.beatThis) {
                if (auto b = beatsFromBeatThis(**in.beatThis, in.beatThisVersion, duration, why)) {
                    a.beats.value = std::move(*b);
                }
            } else {
                why = whyNot(in.beatThis->error());
            }
        }
        if (!a.beats.value) {
            passed("beats", kSourceBeatThis, why);
            std::string engineWhy;
            if (auto b = beatsFromEngine(in.engine, duration, engineWhy)) {
                a.beats.value = std::move(*b);
            } else {
                a.beats.reason = engineWhy;
            }
        }
        passed("beats", kSourceApple,
               "Apple's beats are never used: they were no better than the engine's in testing and are invented for music with none");
    }

    // ---- sections ----
    {
        std::string why = "it was not asked";
        const std::vector<double> starts =
            in.apple && *in.apple ? appleSectionStarts(**in.apple, duration) : std::vector<double>{};
        if (in.apple) {
            if (!*in.apple) {
                why = whyNot(in.apple->error());
            } else if (starts.empty()) {
                why = "it found no section boundary inside the song";
            } else if (!in.sectionsOverApple) {
                why = in.sectionsOverAppleReason.empty() ? "its starts could not be given features and labels"
                                                          : in.sectionsOverAppleReason;
            } else if (auto s = sectionsFromStructure(*in.sectionsOverApple, {kSourceApple, clip(in.appleVersion, kMaxStoredName), 0, {}},
                                                      duration, why)) {
                a.sections.value = std::move(*s);
            }
        }
        if (!a.sections.value) {
            if (in.apple) {
                passed("sections", kSourceApple, why);
            }
            if (in.engine.sections) {
                std::string engineWhy;
                if (auto s = sectionsFromStructure(*in.engine.sections, {kSourceEngine, clip(in.engine.version, kMaxStoredName), 0, {}},
                                                   duration, engineWhy)) {
                    a.sections.value = std::move(*s);
                } else {
                    a.sections.reason = engineWhy;
                }
            } else {
                a.sections.reason = in.engine.sectionsReason.empty() ? "the engine found no sections in this song"
                                                                     : in.engine.sectionsReason;
            }
        }
    }

    // ---- key ----
    {
        std::string why = "it was not asked";
        if (in.apple) {
            if (*in.apple) {
                if ((*in.apple)->keys.empty()) {
                    why = "it gave no key";
                } else if (auto k = keyFromApple(**in.apple, in.appleVersion, in.engine.key, duration, why)) {
                    a.key.value = std::move(*k);
                }
            } else {
                why = whyNot(in.apple->error());
            }
        }
        if (!a.key.value) {
            if (in.apple) {
                passed("key", kSourceApple, why);
            }
            if (in.engine.key && !checkKey(*in.engine.key, duration)) {
                a.key.value = *in.engine.key;
            } else {
                a.key.reason = in.engine.keyReason.empty() ? "the engine found no clear key" : in.engine.keyReason;
            }
        }
    }
    return out;
}

// ---- the raw answers --------------------------------------------------------------------------------------------------

std::string serialiseBeatThis(const bt::BeatThisResult& r) {
    json j{{"beats", r.beats},
           {"downbeats", r.downbeats},
           {"perBar", r.beatsPerBar.value ? json(*r.beatsPerBar.value) : json(nullptr)},
           {"perBarNote", r.beatsPerBar.note},
           {"confidence", r.confidence},
           {"variant", r.model.variant},
           {"precision", r.model.precision},
           {"version", r.model.version},
           {"checksum", r.model.checksum},
           {"seconds", r.seconds}};
    return j.dump();
}

std::optional<bt::BeatThisResult> deserialiseBeatThis(std::string_view bytes) {
    try {
        const json j = json::parse(bytes, nullptr, false);
        if (!j.is_object()) {
            return std::nullopt;
        }
        bt::BeatThisResult r;
        r.beats = j.at("beats").get<std::vector<double>>();
        r.downbeats = j.at("downbeats").get<std::vector<double>>();
        if (r.beats.size() > kMaxStoredBeats * 4 || r.downbeats.size() > kMaxStoredBeats * 4) {
            return std::nullopt;
        }
        if (j.at("perBar").is_number_integer()) {
            r.beatsPerBar.value = j.at("perBar").get<int>();
        }
        r.beatsPerBar.note = j.at("perBarNote").get<std::string>();
        r.confidence = j.at("confidence").get<double>();
        r.model.variant = j.at("variant").get<std::string>();
        r.model.precision = j.at("precision").get<std::string>();
        r.model.version = j.at("version").get<std::string>();
        r.model.checksum = j.at("checksum").get<std::string>();
        r.seconds = j.at("seconds").get<double>();
        return r;
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

std::string serialiseApple(const ap::AppleAnalysis& a) {
    json sections = json::array();
    for (const ap::Section& s : a.sections) {
        sections.push_back(json{{"start", s.start}, {"end", s.end}});
    }
    json keys = json::array();
    for (const ap::KeyRange& k : a.keys) {
        keys.push_back(json{{"start", k.start}, {"end", k.end}, {"tonic", k.tonic}, {"mode", k.mode}});
    }
    json j{{"sections", sections},
           {"keys", keys},
           {"beats", a.beats},
           {"bars", a.bars},
           {"bpm", a.bpm ? json(*a.bpm) : json(nullptr)},
           {"beatsConfidence", a.beatsConfidence},
           {"beatsNote", a.beatsNote},
           {"unavailable", a.unavailable},
           {"os", a.osVersion},
           {"seconds", a.seconds},
           {"peakMemoryMb", a.peakMemoryMb}};
    return j.dump();
}

std::optional<ap::AppleAnalysis> deserialiseApple(std::string_view bytes) {
    try {
        const json j = json::parse(bytes, nullptr, false);
        if (!j.is_object()) {
            return std::nullopt;
        }
        ap::AppleAnalysis a;
        for (const json& s : j.at("sections")) {
            a.sections.push_back({s.at("start").get<double>(), s.at("end").get<double>()});
        }
        for (const json& k : j.at("keys")) {
            a.keys.push_back({k.at("start").get<double>(), k.at("end").get<double>(), k.at("tonic").get<std::string>(),
                              k.at("mode").get<std::string>()});
        }
        a.beats = j.at("beats").get<std::vector<double>>();
        a.bars = j.at("bars").get<std::vector<double>>();
        if (j.at("bpm").is_number()) {
            a.bpm = j.at("bpm").get<double>();
        }
        a.beatsConfidence = j.at("beatsConfidence").get<std::string>();
        a.beatsNote = j.at("beatsNote").get<std::string>();
        a.unavailable = j.at("unavailable").get<std::vector<std::string>>();
        a.osVersion = j.at("os").get<std::string>();
        a.seconds = j.at("seconds").get<double>();
        a.peakMemoryMb = j.at("peakMemoryMb").get<double>();
        if (a.sections.size() > kMaxStoredSections * 8 || a.keys.size() > kMaxStoredKeyRanges * 8) {
            return std::nullopt;
        }
        return a;
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

} // namespace avgen::music
