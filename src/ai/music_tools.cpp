// ADR-3200 package F: the tools that let an agent see a whole song. See music_tools.hpp.
//
// Every read here is a thin layer over a pure function in src/music: it builds a `SongInput` from the engine's finished
// analysis on the host thread, calls the function, and shapes the answer. Nothing here runs on the audio or render
// thread, publishes a signal or starts a job except audio.analyze_song, which hands a worker shared pointers by value.

#include "ai/music_tools.hpp"

#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "audio/feeds.hpp"
#include "audio/source_role.hpp"
#include "core/log.hpp"
#include "music/calibration.hpp"
#include "music/compare.hpp"
#include "music/events.hpp"
#include "music/harmony.hpp"
#include "music/loudness.hpp"
#include "music/overview.hpp"
#include "music/sections_compare.hpp"
#include "music/song_answers.hpp"
#include "music/song_job.hpp"
#include "music/timeline.hpp"
#include "scene/composition.hpp"
#include "seq/apply_structure.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

namespace avgen::ai {

namespace {

using nlohmann::json;
namespace providers = music::providers;
namespace schema = ai::schema;

// ---- registration helpers -------------------------------------------------------------------------------------------

void add(ToolRegistry& r, std::string name, std::string title, std::string description, json input, ToolAnnotations a,
         json output, ToolFn fn) {
    Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(a);
    tool.definition.since = api::kApiLevel; // additive: a new tool is not a breaking change
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

// A read of finished analysis: no document change, no job, no signal. Safe in a show because it touches no render state
// and runs on the host thread between frames, like audio.get_feeds.
ToolAnnotations readAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.deterministic = true;
    a.requiresMainThread = true;
    return withLive(std::move(a), LiveShow::Safe);
}

// Reads like the others, but the work is more than a few milliseconds on a long song with many stems, on the host
// thread: not in a show (ADR-3200). Measured on a five-minute song with 28 stems: events 30 to 45 ms, a section
// comparison 13 ms, a stem comparison far more.
ToolAnnotations heavyReadAnnotations(const char* why) {
    ToolAnnotations a = readAnnotations();
    return withLive(std::move(a), LiveShow::Never, why);
}
ToolAnnotations compareAnnotations() {
    return heavyReadAnnotations("comparing many stems takes long enough to hold up the live frame");
}

// A CPU job that changes no document: it fills the analysis cache. Never in a show: a worker competes with the live
// frame for the machine, and a show must not start new work.
ToolAnnotations jobAnnotations() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.expensive = true;
    a.deterministic = true;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.executionClass = ExecutionClass::Job;
    return withLive(std::move(a), LiveShow::Never, kLiveWhyJob);
}

// A project edit that is one history step: the blocks it writes are in the snapshot and the edit capture (ADR-2397).
ToolAnnotations editAnnotations(const char* why) {
    ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    a.executionClass = ExecutionClass::Rebind;
    return withLive(std::move(a), LiveShow::Never, why);
}

json anything(std::string description) { return json{{"description", std::move(description)}}; }

json objects(const char* description) { return schema::array(schema::object(json::object(), {}, true), description); }

// ---- reading the engine ---------------------------------------------------------------------------------------------

// What every read needs, built once per call on the host thread from finished analysis.
struct SongRead {
    music::SongInput input;
    std::optional<music::SectionsResult> found; // from the analysis cache, when it holds an answer
    music::SectionsForReader sections;
    bool cacheOff = false;
    Hash128 trackKey;
    music::HarmonyPlan harmony; // what the key is heard from; the cache keys the chroma on it
    const music::SongAnswers* stored = nullptr; // ADR-3204: the project's stored answers, when they are about this song
};

SongRead readSong(app::Engine& engine) {
    SongRead out;
    music::SongInput& in = out.input;
    in.mix = engine.trackShared();
    in.durationSeconds = engine.audioDurationSeconds() > 0.0 ? engine.audioDurationSeconds() : engine.durationSeconds();
    in.grid = engine.beatGrid();
    in.meter = engine.meter();
    in.beatsPerBarStated = false; // the meter's beats per bar is the engine's default; nothing lets a person set it
    for (const auto& stem : engine.stems()) {
        music::StemInput s;
        s.key = stem.source.key;
        s.label = stem.source.label;
        s.role = stem.source.role;
        s.offsetSeconds = stem.source.offsetSeconds;
        s.track = stem.track;
        in.stems.push_back(std::move(s));
    }
    const Hash128 key = engine.trackKey();
    out.trackKey = key;
    out.cacheOff = key == Hash128{};
    if (!out.cacheOff) {
        out.found = music::cachedSections(key, analysis::AnalysisCache::shared());
    }
    // ADR-3204: the stored sections come after the project's own and before the cache's.
    out.stored = engine.songAnalysisForLoadedSong();
    std::optional<analysis::SongStructure> storedStructure;
    if (out.stored != nullptr && out.stored->sections.value) {
        storedStructure = music::structureFromStored(*out.stored->sections.value, out.stored->durationSeconds,
                                                     out.stored->beats.value ? out.stored->beats.value->bpm : 0.0);
    }
    out.sections = music::sectionsFor(engine.sequence(), out.found, storedStructure);
    in.sections = out.sections.sections;
    std::vector<std::pair<std::string, std::filesystem::path>> stemFiles;
    for (const auto& stem : engine.stems()) {
        stemFiles.emplace_back(stem.source.key, stem.source.file);
    }
    out.harmony = music::planHarmony(in, stemFiles);
    return out;
}

// Under this the tracker's beat is a guess: on the test songs it is where beats were invented for music with none.
constexpr float kWeakBeat = 0.3f;

double round3(double v) { return std::round(v * 1000.0) / 1000.0; }
double round2(double v) { return std::round(v * 100.0) / 100.0; }

void putIf(json& j, const char* key, const std::optional<float>& v) {
    if (v) {
        j[key] = round3(*v);
    }
}

json provenanceJson(const music::Provenance& p) {
    json j{{"kind", music::valueKindName(p.kind)}, {"source", p.source}};
    putIf(j, "confidence", p.confidence);
    if (!p.alternatives.empty()) {
        json alts = json::array();
        for (const double a : p.alternatives) {
            alts.push_back(round3(a));
        }
        j["alternatives"] = std::move(alts);
    }
    if (!p.basis.empty()) {
        j["basis"] = p.basis;
    }
    return j;
}

// ADR-3211: the share of answers right at that margin, in place of the engine's margin.
void putTold(json& j, const char* key, music::Claim claim, const std::optional<float>& raw) {
    if (raw) {
        j[key] = round3(music::toldConfidence(claim, *raw));
    }
}

// ADR-3204's stored answers keep the source's own number; the engine's is told as what it proved to be worth.
double toldStored(music::Claim claim, const music::AnswerFrom& from) {
    if (from.source == music::kSourceEngine) {
        return music::toldConfidence(claim, from.confidence);
    }
    if (from.source == music::kSourceApple) {
        // Projects saved before ADR-3211 hold 0.85 and 0.6 for the same two cases.
        return claim == music::Claim::SectionStart ? music::toldAppleSectionStart()
               : from.confidence >= 0.7            ? music::kAppleKeyAgreed
                                                   : music::kAppleKeyAlone;
    }
    return from.confidence;
}

json unavailableJson(const std::vector<music::Unavailable>& list) {
    json out = json::array();
    for (const auto& u : list) {
        out.push_back(json{{"what", u.what}, {"reason", u.reason}});
    }
    return out;
}

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

std::string stemKeys(app::Engine& engine) {
    std::string out;
    for (const auto& s : engine.stems()) {
        out += (out.empty() ? "" : ", ") + s.source.key;
    }
    return out.empty() ? "(none)" : out;
}

// ---- audio.analyze_song ---------------------------------------------------------------------------------------------

json sectionsAnswer(const music::SectionsResult& r) {
    json j{{"found", r.structure.has_value() && !r.structure->sections.empty()},
           {"sections", r.structure ? r.structure->sections.size() : std::size_t{0}},
           {"fromCache", r.fromCache}};
    if (!r.reason.empty()) {
        j["reason"] = r.reason;
    }
    return j;
}

json partJson(const music::PartOutcome& o) {
    json j{{"state", music::partStateName(o.state)}};
    if (!o.reason.empty()) {
        j["reason"] = o.reason;
    }
    return j;
}

// A part, with which source answered it and why each other one that could have did not (ADR-3204).
json partWithSource(const music::PartOutcome& o, const music::Chosen& chosen, const char* part, const std::string& source) {
    json j = partJson(o);
    j["source"] = source.empty() ? json(nullptr) : json(source);
    json passed = json::array();
    for (const music::PassedOver& p : chosen.passedOver) {
        if (p.part == part) {
            passed.push_back(json{{"source", p.source}, {"reason", p.reason}});
        }
    }
    j["passedOver"] = std::move(passed);
    return j;
}

std::string sourceOf(const music::Answer<music::StoredBeats>& a) { return a.value ? a.value->from.source : std::string{}; }
std::string sourceOf(const music::Answer<music::StoredSections>& a) { return a.value ? a.value->from.source : std::string{}; }
std::string sourceOf(const music::Answer<music::StoredKey>& a) { return a.value ? a.value->from.source : std::string{}; }

// What of the three parts the cache already holds. A part that cannot be worked out in this project (no decoded audio) is
// not "missing": nothing the job could do would fill it.
struct PartsStored {
    bool sections = false;
    bool key = false;
    bool loudness = false;
};

PartsStored partsStored(const SongRead& read) {
    PartsStored p;
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    p.sections = read.found.has_value();
    p.key = music::cachedKeyChroma(read.harmony, read.trackKey, cache).has_value();
    p.loudness = music::cachedLoudness(read.trackKey, cache).has_value();
    return p;
}

// Which engine made an answer, for the record: its analysers' fingerprint changes when their arithmetic does.
std::string engineVersionText() { return "engine, analyzers " + analysis::analyzerFingerprint().hex().substr(0, 12); }

music::SongAnalysisContext analysisContext(app::Engine& engine, const SongRead& read) {
    music::SongAnalysisContext c;
    c.track = engine.trackShared();
    c.trackKey = read.trackKey;
    c.songHash = engine.songHash();
    c.durationSeconds = read.input.durationSeconds;
    c.harmony = read.harmony;
    c.engineVersion = engineVersionText();
    return c;
}

ToolResult analyzeSong(const json&, ToolContext& ctx) {
    api::Session* session = ctx.session();
    if (session == nullptr) {
        return refuse(ToolErrorCode::FailedPrecondition, "'audio.analyze_song' runs inside a session",
                      "call it through api::Session::call");
    }
    app::Engine& engine = ctx.engine();
    auto track = engine.trackShared();
    if (track == nullptr || track->empty()) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "the mix has no finished analysis to find sections in (no audio is loaded, or its analysis is not done)",
                      "load the project's audio and let its analysis finish, then call again");
    }
    const Hash128 key = engine.trackKey();
    if (key == Hash128{}) {
        return refuse(ToolErrorCode::Unavailable,
                      "the analysis cache is off (AVGEN_ANALYSIS_CACHE), so found sections could not be kept for the other music tools",
                      "turn the cache on and load the project again");
    }
    const SongRead read = readSong(engine);
    const PartsStored stored = partsStored(read);
    auto audio = engine.audioFile();
    // Without the decoded audio the key and loudness cannot be worked out here; the job says so rather than failing.
    const bool canHear = audio != nullptr;
    const music::Gathered gathered = music::gatherFromCache(analysisContext(engine, read), engine.songProviders(),
                                                            analysis::AnalysisCache::shared());
    // "cached" only when nothing is left to try: every part is kept, and every provider is kept or cannot answer here.
    const bool providersSettled =
        !canHear || (gathered.beatThisSettled && gathered.appleSettled && gathered.sectionsOverAppleSettled);
    if (stored.sections && (stored.key || !canHear) && (stored.loudness || !canHear) && providersSettled) {
        const music::Chosen chosen = music::chooseAnswers(gathered.inputs);
        json out = sectionsAnswer(*read.found);
        out["cached"] = true;
        out["state"] = "done";
        const bool sectionsFound = read.found->structure && !read.found->structure->sections.empty();
        const music::PartOutcome beatsPart =
            chosen.answers.beats.value ? music::PartOutcome{music::PartState::Cached, {}}
                                       : music::PartOutcome{music::PartState::Unavailable, chosen.answers.beats.reason};
        const music::PartOutcome sectionsPart =
            chosen.answers.sections.value
                ? music::PartOutcome{music::PartState::Cached, {}}
                : music::PartOutcome{music::PartState::Unavailable,
                                     sectionsFound ? chosen.answers.sections.reason : read.found->reason};
        const music::PartOutcome keyPart =
            stored.key ? music::PartOutcome{music::PartState::Cached, {}}
                       : music::PartOutcome{music::PartState::Unavailable, "the song's audio is not loaded, so its key cannot be read"};
        json parts{{"beats", partWithSource(beatsPart, chosen, "beats", sourceOf(chosen.answers.beats))},
                   {"sections", partWithSource(sectionsPart, chosen, "sections", sourceOf(chosen.answers.sections))},
                   {"key", partWithSource(keyPart, chosen, "key", sourceOf(chosen.answers.key))},
                   {"loudness", stored.loudness ? partJson({music::PartState::Cached, {}})
                                                : partJson({music::PartState::Unavailable, "the song's audio is not loaded, so its loudness cannot be measured"})}};
        out["parts"] = std::move(parts);
        out["next"] = "audio.get_song_overview reads them; audio.use_analysis stores the chosen beats, sections and key in the project";
        return ToolResult::ok(std::move(out), "beats, sections, key and loudness already found; no job started");
    }
    // The same song's job already running: hand back that one rather than start a second.
    for (const api::JobRecord& rec : session->jobs().list()) {
        if (rec.tool == "audio.analyze_song" && !api::jobFinished(rec.state) &&
            rec.request.value("trackKey", std::string{}) == key.hex()) {
            return ToolResult::ok(json{{"job", rec.id}, {"state", api::jobStateName(rec.state)}, {"kind", "song"},
                                       {"tool", "audio.analyze_song"}, {"cached", false}, {"alreadyRunning", true}},
                                  rec.id + " is already analysing this song");
        }
    }
    json request{{"trackKey", key.hex()}};
    SongJobInput input{std::move(track), key, std::move(audio), read.harmony, engine.songHash(), engine.songProviders(),
                       engineVersionText()};
    ToolResult started = api::startCpuJob(
        *session, "audio.analyze_song", "song", std::move(request),
        [input = std::move(input)](api::CpuJobContext& job) {
            api::CpuJobOutcome out;
            SectionsJobResult r = runSongJob(
                input, analysis::AnalysisCache::shared(), [&job] { return job.cancelled(); },
                [&job](double fraction, const std::string& phase) { job.progress(fraction, phase); });
            if (r.cancelled) {
                out.error = ToolError{ToolErrorCode::Cancelled, "the job was cancelled", "submit it again", nullptr};
                return out;
            }
            out.result = std::move(r.value);
            return out;
        });
    if (started.success && started.value.is_object()) {
        started.value["cached"] = false;
    }
    return started;
}

// ---- audio.get_song_overview ----------------------------------------------------------------------------------------

// ---- what the overview adds: key, loudness, steady beat, silences ----------------------------------------------------

// ADR-3201's honest limit, in words: on music that was not used to build the method the exact key was right under half
// the time. The overview never states a key as a fact.
constexpr const char* kKeyNote =
    "A guess from the pitches heard, not a fact: on electronic music it was the exact key less than half the time in "
    "testing, and the relative or parallel key is the usual mistake. Check it by ear before building on it.";
constexpr const char* kAppleKeyNote =
    "Apple's reading, not a fact: the relative or parallel key is the usual mistake. Check it by ear before building on it.";

constexpr const char* kNotWorkedOut = "Not worked out yet: run audio.analyze_song, then read this again.";

json keyEstimateJson(const music::KeyEstimate& e) {
    json j = provenanceJson(e.provenance);
    j.erase("alternatives"); // the doubles of a tempo; a key's are named below
    putTold(j, "confidence", music::Claim::Key, e.provenance.confidence);
    j["value"] = e.key ? json(e.key->name()) : json(nullptr);
    j["verdict"] = e.verdict;
    json alts = json::array();
    for (const auto& a : e.alternatives) {
        alts.push_back(json{{"key", a.key.name()}, {"relation", a.relation}});
    }
    j["alternatives"] = std::move(alts);
    return j;
}

void addKeyAndLoudness(const SongRead& read, json& out, std::vector<music::Unavailable>& unavailable) {
    if (read.input.mix == nullptr || read.input.mix->empty()) {
        return; // the overview already says the mix has no analysis
    }
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    const std::string missing = read.cacheOff ? "The analysis cache is off, so this cannot be kept; turn it on and reload." : kNotWorkedOut;
    const auto chroma = read.cacheOff ? std::nullopt : music::cachedKeyChroma(read.harmony, read.trackKey, cache);
    if (read.stored != nullptr && read.stored->key.value) {
        // ADR-3204: the key the project stored, with the source that said it. Not worked out again.
        const music::StoredKey& k = *read.stored->key.value;
        std::map<std::pair<int, bool>, double> total;
        for (const auto& r : k.ranges) {
            total[{r.tonic, r.minor}] += r.end - r.start;
        }
        const auto whole = std::max_element(total.begin(), total.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
        json key{{"value", music::keyName(whole.first, whole.second)},
                 {"verdict", music::keyName(whole.first, whole.second)},
                 {"kind", k.from.source == music::kSourceEngine ? "estimated" : "model"},
                 {"source", k.from.source},
                 {"version", k.from.version},
                 {"confidence", round3(toldStored(music::Claim::Key, k.from))},
                 {"basis", k.from.basis},
                 {"storedInProject", true},
                 {"note", k.from.source == music::kSourceApple ? kAppleKeyNote : kKeyNote}};
        json alts = json::array();
        for (const auto& a : k.alternatives) {
            alts.push_back(json{{"key", music::keyName(a.tonic, a.minor)}, {"relation", a.relation}});
        }
        key["alternatives"] = std::move(alts);
        json sections = json::array();
        for (const auto& r : k.ranges) {
            if (std::pair<int, bool>{r.tonic, r.minor} != whole) {
                sections.push_back(json{{"start", round3(r.start)}, {"end", round3(r.end)}, {"value", music::keyName(r.tonic, r.minor)}});
            }
        }
        key["changes"] = std::move(sections); // where the key is another one: spans, not sections
        out["key"] = std::move(key);
    } else if (chroma) {
        const music::SongKeys keys = music::findKeys(read.input, *chroma);
        json key = keyEstimateJson(keys.whole);
        key["heardFrom"] = chroma->source;
        key["storedInProject"] = false;
        key["note"] = kKeyNote;
        json sections = json::array();
        const json whole = key.at("value");
        for (const auto& s : keys.sections) {
            if (!s.key.key) {
                continue;
            }
            const json value = s.key.key->name();
            if (value == whole) {
                continue; // only where it differs from the song's
            }
            json j{{"id", s.sectionId}, {"value", value}, {"kind", music::valueKindName(s.key.provenance.kind)}};
            putTold(j, "confidence", music::Claim::Key, s.key.provenance.confidence);
            sections.push_back(std::move(j));
        }
        key["sections"] = std::move(sections);
        for (const auto& u : keys.unavailable) {
            unavailable.push_back({"key: " + u.what, u.reason});
        }
        out["key"] = std::move(key);
    } else {
        unavailable.push_back({"key", missing});
    }
    const auto loud = read.cacheOff ? std::nullopt : music::cachedLoudness(read.trackKey, cache);
    if (loud) {
        json j = provenanceJson(loud->provenance);
        if (loud->integratedLufs) j["integratedLufs"] = round2(*loud->integratedLufs);
        if (loud->shortTermMaxLufs) j["shortTermMaxLufs"] = round2(*loud->shortTermMaxLufs);
        if (loud->rangeLu) j["rangeLu"] = round2(*loud->rangeLu);
        if (loud->truePeakDbtp) j["truePeakDbtp"] = round2(*loud->truePeakDbtp);
        j["unavailable"] = unavailableJson(loud->unavailable);
        out["loudness"] = std::move(j);
    } else {
        unavailable.push_back({"loudness", missing});
    }
}

// The judgement was made when the sections were found and lives with them. It advises; it never takes a beat away.
void addSteadyBeat(const SongRead& read, json& out, std::vector<music::Unavailable>& unavailable) {
    if (!read.found || !read.found->structure) {
        if (read.found || read.cacheOff) {
            return; // no sections to read it from: the sections' own reason already says why
        }
        unavailable.push_back({"steadyBeat", kNotWorkedOut});
        return;
    }
    const analysis::SteadyBeat& b = read.found->structure->steadyBeat;
    if (b.windows == 0) {
        unavailable.push_back({"steadyBeat", "There was too little sound to judge whether the beat is steady."});
        return;
    }
    json j{{"looksSteady", b.steady}, {"kind", "estimated"}, {"source", "engine"}, {"confidence", round3(b.confidence)},
           {"basis", b.basis}};
    j["advice"] = b.steady
                      ? "The beat looked steady where it was measured, but that is a judgement, not a fact: check the tempo against "
                        "a stem that carries the pulse before building on it, and do not take the bar counts as certain."
                      : "The beat may not be steady, or there may be none: do not build on the tempo or the bar lines above without "
                        "checking them against a stem. The tempo is reported either way.";
    out["steadyBeat"] = std::move(j);
}

constexpr std::size_t kSilencesShown = 20;

json eventJson(const music::MusicEvent& e) {
    json j{{"type", music::eventTypeName(e.type)}};
    if (e.span.end > e.span.start) {
        j["start"] = round3(e.span.start);
        j["end"] = round3(e.span.end);
    } else {
        j["at"] = round3(e.span.start);
    }
    j["stems"] = e.stems;
    const bool structural = e.type == music::EventType::Build || e.type == music::EventType::Drop || e.type == music::EventType::Break;
    if (structural) {
        putTold(j, "confidence", music::Claim::StructuralEvent, e.provenance.confidence);
    } else {
        putIf(j, "confidence", e.provenance.confidence);
    }
    j["kind"] = music::valueKindName(e.provenance.kind);
    j["source"] = e.provenance.source;
    j["basis"] = e.provenance.basis;
    return j;
}

void addSilences(const SongRead& read, json& out) {
    if (read.input.mix == nullptr || read.input.mix->empty()) {
        return;
    }
    // Only the silences: a scan of the mix's frames, so the overview stays as cheap as it was in a show.
    json silences = json::array();
    std::size_t total = 0;
    for (const auto& e : music::findSilences(read.input)) {
        ++total;
        if (silences.size() < kSilencesShown) {
            json j = eventJson(e);
            j.erase("stems");
            silences.push_back(std::move(j));
        }
    }
    out["silences"] = std::move(silences);
    if (total > kSilencesShown) {
        out["silencesTotal"] = total;
        out["silencesNote"] = fmt::format("{} of {} silences shown; audio.find_events lists them all by range.", kSilencesShown, total);
    }
}


// ADR-3204: what the project has stored about this song, so a reader sees which source each answer is from and whether
// the project keeps it (and so will play it the same on every Mac) or it is only in this Mac's cache.
json storedAnalysisJson(const app::Engine& engine, const SongRead& read) {
    json j{{"inProject", engine.songAnalysis().has_value()}, {"forThisSong", read.stored != nullptr}};
    const auto part = [&](const char* name, music::Claim claim, const auto& answer) {
        json p{{"source", answer.value ? json(answer.value->from.source) : json(nullptr)}};
        if (answer.value) {
            p["confidence"] = round3(toldStored(claim, answer.value->from));
        } else if (!answer.reason.empty()) {
            p["reason"] = answer.reason;
        }
        j[name] = std::move(p);
    };
    if (read.stored != nullptr) {
        part("beats", music::Claim::Beats, read.stored->beats);
        part("sections", music::Claim::SectionStart, read.stored->sections);
        part("key", music::Claim::Key, read.stored->key);
    } else if (engine.songAnalysis()) {
        j["note"] = "The project holds stored answers for another song; they are ignored until this song's are stored "
                    "(audio.use_analysis).";
    } else {
        j["note"] = "Nothing is stored in the project: beats, sections and key come from the analysis cache and may differ "
                    "on another Mac. audio.analyze_song, then audio.use_analysis, stores them.";
    }
    return j;
}

ToolResult getSongOverview(const json&, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const SongRead read = readSong(engine);
    music::SongOverview o = music::songOverview(read.input);

    if (read.input.mix == nullptr || read.input.mix->empty()) {
        o.unavailable.push_back({"mix", "The mix has no finished analysis; load the project's audio."});
    }
    if (read.sections.from == "none") {
        std::string reason;
        if (!read.found) {
            reason = read.cacheOff ? "The analysis cache is off, so sections cannot be kept; turn it on and reload."
                                   : "Sections have not been found yet: run audio.analyze_song, then read this again.";
        } else {
            reason = "No sections: " + read.sections.reason + ".";
        }
        o.unavailable.push_back({"sections", std::move(reason)});
    }

    json out;
    json warnings = json::array(); // what would spoil a plan if it were missed
    out["durationSec"] = round3(o.durationSeconds);
    if (o.tempoBpm) {
        json t = provenanceJson(o.tempo);
        t["bpm"] = round3(*o.tempoBpm);
        if (o.tempo.confidence) {
            t["confidence"] = round3(music::toldBeats(read.input.grid, static_cast<double>(*o.tempo.confidence)));
        }
        if (o.tempo.confidence && *o.tempo.confidence < kWeakBeat) {
            t["note"] = "Weak evidence: this song may have no steady beat, or a different tempo. Check before building on the beat.";
        }
        out["tempo"] = std::move(t);
    } else {
        out["tempo"] = nullptr;
    }
    json bpb = provenanceJson(o.meter);
    bpb["value"] = o.beatsPerBar;
    bpb["assumed"] = o.meter.kind == music::ValueKind::Default;
    if (o.meter.kind == music::ValueKind::Default) {
        bpb["note"] = "Not detected. In 5/4, 7/8 and other metres the bar lines and bar counts here are wrong.";
        warnings.push_back(fmt::format("BARS ARE ASSUMED, NOT DETECTED: {} beats to a bar is a default. If this song is in 3/4, 5/4, 7/8 or "
                                       "any other metre, every bar line, bar number, downbeat and phrase AV Gen gives is wrong; AV Gen does not detect 5/4 or 7/8. Before "
                                       "timing anything to a bar, check it against the drums; if it does not fit, use seconds.",
                                       o.beatsPerBar));
    }
    if (o.meter.kind == music::ValueKind::Default && read.stored != nullptr && read.stored->beats.value &&
        !read.stored->beats.value->beatsPerBarNote.empty()) {
        bpb["basis"] = json::array({read.stored->beats.value->beatsPerBarNote}); // why the stored answer has no bar length
    }
    bpb.erase("alternatives");
    out["beatsPerBar"] = std::move(bpb);

    out["sectionsFrom"] = read.sections.from;
    out["storedAnalysis"] = storedAnalysisJson(engine, read);
    json sections = json::array();
    for (const auto& s : o.sections) {
        json j{{"id", s.section.id},
               {"label", s.section.label},
               {"start", round3(s.section.start)},
               {"end", round3(s.section.end)},
               {"kind", music::valueKindName(s.section.kind)},
               {"group", s.section.group},
               {"occurrence", s.section.occurrence},
               {"energy", round3(s.energy)},
               {"onsetsPerSec", round3(s.onsetsPerSecond)},
               {"brightnessHz", std::round(s.brightnessHz)},
               {"activeStems", s.activeStems},
               {"entering", s.entering},
               {"leaving", s.leaving}};
        putTold(j, "confidence", music::Claim::SectionLabel, s.section.confidence);
        if (s.section.start <= 0.0 || !s.section.startConfidence) {
            putIf(j, "startConfidence", s.section.startConfidence); // the song's own start is no guess
        } else {
            const bool apple = read.sections.from == "stored" && read.stored != nullptr && read.stored->sections.value &&
                               read.stored->sections.value->from.source == music::kSourceApple;
            j["startConfidence"] = round3(apple ? music::toldAppleSectionStart()
                                                : music::toldConfidence(music::Claim::SectionStart, *s.section.startConfidence));
        }
        if (s.bars) {
            j["bars"] = round2(*s.bars);
        }
        sections.push_back(std::move(j));
    }
    out["sections"] = std::move(sections);

    json stems = json::array();
    for (const auto& s : o.stems) {
        json j{{"key", s.key}, {"label", s.label}, {"role", audio::sourceRoleName(s.role)}, {"activeShare", round3(s.activeShare)}};
        if (s.firstEntry) {
            j["firstEntry"] = round3(*s.firstEntry);
        }
        if (s.lastExit) {
            j["lastExit"] = round3(*s.lastExit);
        }
        putIf(j, "onsetsPerSec", s.onsetsPerSecond);
        if (s.brightnessHz) {
            j["brightnessHz"] = std::round(*s.brightnessHz);
        }
        putIf(j, "meanRmsDb", s.meanRmsDb);
        putIf(j, "peakRmsDb", s.peakRmsDb);
        if (!s.note.empty()) {
            j["note"] = s.note;
        }
        stems.push_back(std::move(j));
    }
    out["stems"] = std::move(stems);
    addKeyAndLoudness(read, out, o.unavailable);
    addSteadyBeat(read, out, o.unavailable);
    addSilences(read, out);
    out["unavailable"] = unavailableJson(o.unavailable);
    const bool assumed = o.meter.kind == music::ValueKind::Default;
    out["warnings"] = std::move(warnings);
    return ToolResult::ok(std::move(out), fmt::format("{} s, {} section(s), {} stem(s){}", round3(o.durationSeconds),
                                                      o.sections.size(), o.stems.size(),
                                                      assumed ? "; bars are assumed, not detected" : ""));
}

// ---- audio.get_timeline ---------------------------------------------------------------------------------------------

std::string featureList() {
    std::string out;
    for (const auto& f : music::timelineFeatures()) {
        if (!out.empty()) {
            out += ", ";
        }
        out += std::string(f.name) + " (" + std::string(f.unit) +
               (f.mix && f.stem ? "" : f.mix ? ", mix only" : ", stem only") + ")";
    }
    return out;
}

constexpr int kTimelineDefaultPoints = 400;           // per series: four minutes at a point a second fits with room over
constexpr std::size_t kTimelineTotalPoints = 4000;    // over every series: the whole answer stays small

ToolResult getTimeline(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const SongRead read = readSong(engine);
    music::TimelineRequest req;
    for (const json& s : args.at("sources")) {
        req.sources.push_back(s.get<std::string>());
    }
    for (const json& f : args.at("features")) {
        req.features.push_back(f.get<std::string>());
    }
    const std::string resolution = args.value("resolution", std::string("seconds"));
    if (resolution == "seconds") {
        req.resolution = music::Resolution::Seconds;
    } else if (resolution == "beat") {
        req.resolution = music::Resolution::Beat;
    } else if (resolution == "bar") {
        req.resolution = music::Resolution::Bar;
    } else if (resolution == "section") {
        req.resolution = music::Resolution::Section;
    } else {
        return refuse(ToolErrorCode::InvalidArguments, "resolution is seconds, beat, bar or section", "",
                      json{{"field", "resolution"}});
    }
    if (req.resolution == music::Resolution::Section && read.input.sections.empty()) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "this song has no sections to use as windows yet: run audio.analyze_song first (or use seconds, beat or bar)");
    }
    const bool hasEnd = args.contains("end");
    req.start = args.value("start", 0.0);
    req.end = hasEnd ? args.at("end").get<double>() : read.input.durationSeconds;
    req.stepSeconds = args.value("step", 1.0);
    const std::string values = args.value("values", std::string("both"));
    if (values != "both" && values != "mean") {
        return refuse(ToolErrorCode::InvalidArguments, "values is both or mean", "", json{{"field", "values"}});
    }
    // maxPoints counts per series, so a long song read at a point a second is not joined whatever the number of sources;
    // the whole answer keeps an upper limit so it stays small.
    const std::size_t perSeries = static_cast<std::size_t>(std::max(1, args.value("maxPoints", kTimelineDefaultPoints)));
    const std::size_t seriesCount = std::max<std::size_t>(1, req.sources.size() * req.features.size());
    req.maxPoints = std::min(perSeries * seriesCount, kTimelineTotalPoints);
    if (req.start == 0.0 && !hasEnd) {
        req.end = 0.0; // the whole song, as the function reads it
    }
    auto timeline = music::songTimeline(read.input, req);
    if (!timeline) {
        const bool noAnalysis = timeline.error().message.find("no analysis") != std::string::npos;
        return refuse(noAnalysis ? ToolErrorCode::FailedPrecondition : ToolErrorCode::InvalidArguments,
                      timeline.error().message, "audio.get_song_overview lists the stems and the song's length");
    }
    const auto series = [](const std::vector<std::optional<float>>& v) {
        json a = json::array();
        for (const auto& x : v) {
            a.push_back(x ? json(round3(*x)) : json(nullptr));
        }
        return a;
    };
    json out;
    out["resolution"] = resolution;
    json starts = json::array();
    json ends = json::array();
    for (const auto& w : timeline->windows) {
        starts.push_back(round3(w.start));
        ends.push_back(round3(w.end));
    }
    if (req.resolution == music::Resolution::Bar && !read.input.beatsPerBarStated && read.input.grid.beatsPerBar == 0) {
        out["barNote"] = fmt::format("Bars assume {} beats; beats per bar is not detected.", read.input.meter.sanitized().beatsPerBar);
    }
    out["starts"] = std::move(starts);
    out["ends"] = std::move(ends);
    out["joined"] = timeline->joined;
    if (timeline->joined > 1) {
        out["joinedNote"] = fmt::format(
            "More windows were asked for than fit (maxPoints per series, and {} points in all), so each point joins {} of "
            "them: mean is over the joined span and max is the highest value inside it. Ask for a shorter span, or fewer "
            "series, for detail.",
            kTimelineTotalPoints, timeline->joined);
    }
    json list = json::array();
    for (const auto& s : timeline->series) {
        json entry{{"source", s.source}, {"feature", s.feature}, {"unit", s.unit}, {"mean", series(s.mean)}};
        if (values == "both") {
            entry["max"] = series(s.max);
        }
        list.push_back(std::move(entry));
    }
    out["series"] = std::move(list);
    out["unavailable"] = unavailableJson(timeline->unavailable);
    if (req.resolution == music::Resolution::Bar && read.input.grid.beatsPerBar == 0) {
        out["note"] = fmt::format("These bars assume {} beats each, which was not detected: in any other metre the windows do not "
                                  "start on bar lines.", read.input.meter.beatsPerBar);
    }
    return ToolResult::ok(std::move(out), fmt::format("{} point(s) for {} series", timeline->windows.size(), timeline->series.size()));
}

// ---- audio.find_events ----------------------------------------------------------------------------------------------

constexpr const char* kEventTypes[] = {"entrance", "exit", "silence", "build", "drop", "break"};

std::string eventTypeList() {
    std::string out;
    for (const char* t : kEventTypes) {
        out += (out.empty() ? "" : ", ") + std::string(t);
    }
    return out;
}

constexpr const char* kNoBuildFound =
    "No build was found here. That does not mean there is none: builds are often missed in finished masters, which hardly get "
    "louder. Look for a stem named for one (build, riser, sweep, fill), and at onsets, brightness and bass in the bars before a "
    "big entrance.";

ToolResult findEventsTool(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const SongRead read = readSong(engine);
    if (read.input.mix == nullptr || read.input.mix->empty()) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "the mix has no finished analysis to find events in (no audio is loaded, or its analysis is not done)",
                      "load the project's audio and let its analysis finish, then call again");
    }
    std::set<std::string> types;
    if (args.contains("types")) {
        for (const json& t : args.at("types")) {
            const std::string name = t.get<std::string>();
            if (std::find_if(std::begin(kEventTypes), std::end(kEventTypes), [&](const char* k) { return name == k; }) ==
                std::end(kEventTypes)) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not an event type (the types are {})", name, eventTypeList()),
                              "name some of those types, or leave types out for all of them", json{{"field", "types"}});
            }
            types.insert(name);
        }
    }
    const std::string stem = args.value("stem", std::string{});
    if (!stem.empty() && std::none_of(engine.stems().begin(), engine.stems().end(), [&](const auto& s) { return s.source.key == stem; })) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a stem in this project (the stems are: {})", stem, stemKeys(engine)),
                      "name a stem key from audio.get_song_overview, or leave stem out", json{{"field", "stem"}});
    }
    const double from = args.value("start", 0.0);
    const double to = args.contains("end") ? args.at("end").get<double>() : read.input.durationSeconds + 1.0;
    if (!(to > from)) {
        return refuse(ToolErrorCode::InvalidArguments, "end must be after start", "give a range in seconds, or leave both out for the whole song",
                      json{{"field", "end"}});
    }
    const std::size_t limit = static_cast<std::size_t>(std::clamp(args.value("limit", 40), 1, 200));

    const music::EventsResult found = music::findEvents(read.input);
    json events = json::array();
    bool buildFound = false; // among all that match, shown or not
    std::size_t total = 0;
    for (const music::MusicEvent& e : found.events) {
        if (!types.empty() && !types.contains(music::eventTypeName(e.type))) {
            continue;
        }
        if (!stem.empty() && std::find(e.stems.begin(), e.stems.end(), stem) == e.stems.end()) {
            continue;
        }
        const bool inside = e.span.end > e.span.start ? (e.span.start < to && e.span.end > from) : (e.span.start >= from && e.span.start < to);
        if (!inside) {
            continue;
        }
        ++total;
        buildFound = buildFound || e.type == music::EventType::Build;
        if (events.size() < limit) {
            events.push_back(eventJson(e));
        }
    }
    json out;
    out["events"] = std::move(events);
    out["total"] = total;
    out["shown"] = std::min(total, limit);
    out["leftOut"] = total - std::min(total, limit);
    out["limit"] = limit;
    if (total > limit) {
        out["note"] = fmt::format("{} of {} events shown, in time order. Narrow start and end, name a stem or some types, or raise limit "
                                  "(up to 200) to see the rest.",
                                  limit, total);
    }
    out["barSeconds"] = round3(found.barSeconds);
    out["barsFromBeatGrid"] = found.barsFromBeatGrid;
    out["unavailable"] = unavailableJson(found.unavailable);
    // The rules look for a level that climbs, which a loud, finished master hardly does (docs/music-intelligence/05-evaluation.md).
    // An answer without a build must not read as a song without one.
    if ((types.empty() || types.contains("build")) && !buildFound) {
        out["buildsNote"] = kNoBuildFound;
    }
    return ToolResult::ok(std::move(out), fmt::format("{} event(s){}", total, out.contains("buildsNote") ? "; no build found, which does not mean there is none" : ""));
}

// ---- audio.compare_sections -----------------------------------------------------------------------------------------

json sectionChangeJson(const music::SectionChange& c) {
    json j{{"what", c.what}, {"change", c.change}, {"text", c.text}};
    if (!c.subject.empty()) {
        j["subject"] = c.subject;
    }
    if (c.from) j["from"] = round3(*c.from);
    if (c.to) j["to"] = round3(*c.to);
    if (c.from || c.to) j["unit"] = c.unit;
    if (c.ordinaryVariation) j["ordinaryVariation"] = round3(*c.ordinaryVariation);
    return j;
}

json sectionRefJson(const music::SectionInput& s) {
    return json{{"id", s.id}, {"label", s.label}, {"start", round3(s.start)}, {"end", round3(s.end)}};
}

std::string sectionIds(const SongRead& read) {
    std::string out;
    for (const auto& s : read.input.sections) {
        out += (out.empty() ? "" : ", ") + s.id;
    }
    return out;
}

ToolResult compareSectionsTool(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const SongRead read = readSong(engine);
    if (read.input.mix == nullptr || read.input.mix->empty()) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "the mix has no finished analysis to compare sections in (no audio is loaded, or its analysis is not done)",
                      "load the project's audio and let its analysis finish, then call again");
    }
    if (read.input.sections.empty()) {
        return refuse(ToolErrorCode::FailedPrecondition, "this song has no sections to compare yet",
                      "run audio.analyze_song and wait for it, then call again; audio.get_song_overview lists the section ids");
    }
    auto compared = music::compareSections(read.input, args.at("a").get<std::string>(), args.at("b").get<std::string>());
    if (!compared) {
        return refuse(ToolErrorCode::InvalidArguments, compared.error().message,
                      fmt::format("the sections are: {}", sectionIds(read)));
    }
    json out = provenanceJson(compared->provenance);
    out["a"] = sectionRefJson(compared->a);
    out["b"] = sectionRefJson(compared->b);
    json changed = json::array();
    for (const auto& c : compared->changed) {
        changed.push_back(sectionChangeJson(c));
    }
    json unchanged = json::array();
    for (const auto& c : compared->unchanged) {
        unchanged.push_back(sectionChangeJson(c));
    }
    out["changed"] = std::move(changed);
    out["unchanged"] = std::move(unchanged);
    out["unavailable"] = unavailableJson(compared->unavailable);
    return ToolResult::ok(std::move(out), fmt::format("{} changed, {} unchanged", compared->changed.size(), compared->unchanged.size()));
}

// ---- audio.compare_stems --------------------------------------------------------------------------------------------

int relationRank(const std::string& r) {
    if (r == "together") return 4;
    if (r == "alternating") return 3;
    if (r == "same grid") return 2;
    if (r == "unrelated") return 1;
    return 0; // "too little to say"
}

double gapOf(const music::StemPair& p) {
    return p.together && p.expectedByChance ? static_cast<double>(*p.together - *p.expectedByChance) : -1.0;
}

// The relation in plain words, with the numbers a reader needs to judge it. "Together" is never cause.
std::string pairSummary(const music::StemPair& p) {
    const auto pct = [](float v) { return fmt::format("{:.0f}%", static_cast<double>(v) * 100.0); };
    const std::string share = p.together && p.expectedByChance
                                  ? fmt::format(" ({} of the sparser part's onsets have one of the other's within a few "
                                                "milliseconds; chance on the same rhythmic grid would give {})",
                                                pct(*p.together), pct(*p.expectedByChance))
                                  : std::string{};
    if (p.relation == "together") {
        return fmt::format("{} and {} land together well above chance{}. That shows they coincide, not that either causes the other.",
                           p.a, p.b, share);
    }
    if (p.relation == "alternating") {
        return fmt::format("{} and {} take turns: one tends to start as the other stops{}.", p.a, p.b, share);
    }
    if (p.relation == "same grid") {
        return fmt::format("{} and {} line up, but about as often as any two parts on the same rhythmic grid would{}. "
                           "That is not evidence that one follows the other.",
                           p.a, p.b, share);
    }
    if (p.relation == "unrelated") {
        return fmt::format("{} and {} do not line up more than chance{}.", p.a, p.b, share);
    }
    if (p.overlapSeconds <= 0.0) {
        return fmt::format("{} and {} never play at the same time here.", p.a, p.b);
    }
    return fmt::format("{} or {} has too few separate attacks here to judge whether they land together.", p.a, p.b);
}

ToolResult compareStems(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    std::vector<std::string> keys;
    if (args.contains("stems")) {
        for (const json& k : args.at("stems")) {
            keys.push_back(k.get<std::string>());
        }
    }
    if (keys.empty() && engine.stems().size() < 2) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      fmt::format("comparing needs at least two stems and this project has {}", engine.stems().size()),
                      "audio.import_stem adds a stem the person asks for; never bring one in to have something to compare");
    }
    const SongRead read = readSong(engine);
    music::TimeSpan span;
    span.start = args.value("start", 0.0);
    span.end = args.contains("end") ? args.at("end").get<double>() : read.input.durationSeconds;
    auto compared = music::compareStems(read.input, keys, span);
    if (!compared) {
        return refuse(ToolErrorCode::InvalidArguments, compared.error().message,
                      fmt::format("the stems are: {}", stemKeys(engine)));
    }
    std::vector<const music::StemPair*> order;
    for (const auto& p : compared->pairs) {
        order.push_back(&p);
    }
    std::stable_sort(order.begin(), order.end(), [](const music::StemPair* a, const music::StemPair* b) {
        if (relationRank(a->relation) != relationRank(b->relation)) {
            return relationRank(a->relation) > relationRank(b->relation);
        }
        if (gapOf(*a) != gapOf(*b)) {
            return gapOf(*a) > gapOf(*b);
        }
        return a->overlapSeconds > b->overlapSeconds;
    });
    const std::size_t limit = static_cast<std::size_t>(std::clamp(args.value("limit", 10), 1, 50));
    json pairs = json::array();
    for (std::size_t i = 0; i < order.size() && i < limit; ++i) {
        const music::StemPair& p = *order[i];
        json j{{"a", p.a}, {"b", p.b}, {"overlapSec", round2(p.overlapSeconds)}, {"relation", p.relation},
               {"summary", pairSummary(p)}, {"kind", music::valueKindName(p.provenance.kind)}};
        if (p.together && p.expectedByChance) {
            j["together"] = json{{"share", round2(*p.together)}, {"expectedByChance", round2(*p.expectedByChance)}};
        }
        if (p.lagMs) j["lagMs"] = std::round(*p.lagMs);
        if (p.lagSpreadMs) j["lagSpreadMs"] = std::round(*p.lagSpreadMs);
        putIf(j, "alternation", p.alternation);
        putTold(j, "confidence", music::Claim::StemRelation, p.provenance.confidence);
        j["sharedBands"] = p.sharedBands;
        pairs.push_back(std::move(j));
    }
    json out;
    out["span"] = json{{"start", round3(compared->span.start)}, {"end", round3(compared->span.end)}};
    out["pairs"] = std::move(pairs);
    out["pairsTotal"] = order.size();
    out["pairsShown"] = std::min(order.size(), limit);
    out["pairsLeftOut"] = order.size() - std::min(order.size(), limit);
    if (order.size() > limit) {
        out["note"] = fmt::format("{} of {} pairs shown, the most telling first (together, alternating, same grid, unrelated, then too "
                                  "little to say). Name stems to see the others.",
                                  limit, order.size());
    }
    json contrasts = json::array();
    constexpr std::size_t kContrastCap = 20;
    for (const auto& c : compared->contrasts) {
        if (contrasts.size() == kContrastCap) {
            break;
        }
        contrasts.push_back(json{{"stem", c.stem}, {"what", c.what}, {"at", round3(c.at)}});
    }
    out["contrasts"] = std::move(contrasts);
    out["contrastsLeftOut"] = compared->contrasts.size() - std::min(compared->contrasts.size(), kContrastCap);
    out["unavailable"] = unavailableJson(compared->unavailable);
    return ToolResult::ok(std::move(out), fmt::format("{} pair(s)", order.size()));
}

// ---- audio.set_feeds ------------------------------------------------------------------------------------------------

constexpr const char* kFeedNames[] = {"beat", "hits", "low", "onset", "levels", "history", "historySpectrum", "historyOnsets"};

std::string joinNames(const auto& names) {
    std::string out;
    for (const char* n : names) {
        out += (out.empty() ? "" : ", ") + std::string(n);
    }
    return out;
}

ToolResult setFeeds(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const json current = engine.projectBlock("feeds");
    const json before = current.is_object() ? current : json::object();
    json next = before;
    std::vector<std::string> named;
    for (const char* name : kFeedNames) {
        if (!args.contains(name)) {
            continue;
        }
        const std::string given = args.at(name).get<std::string>();
        std::string value;
        if (given.empty() || given == "audio") {
            value = "audio";
        } else if (given.starts_with("role.")) {
            if (!audio::feedRole(given)) {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("'{}' is not a role (the roles are {})", given, joinNames(audio::kSourceRoleNames)),
                              "use role.<role>, a stem key, or audio for the mix", json{{"field", name}});
            }
            value = given;
        } else if (audio::feedIsContact(given)) {
            const std::vector<std::string> sent = engine.composition() != nullptr ? engine.composition()->contactSignalNames() : std::vector<std::string>{};
            if (std::find(sent.begin(), sent.end(), given) == sent.end()) {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("no contact rule of this scene sends the signal '{}' (sent now: {})", given,
                                          sent.empty() ? "none" : fmt::format("{}", fmt::join(sent, ", "))),
                              "add it first: contact.set_rule with a `signal`", json{{"field", name}});
            }
            value = given;
        } else {
            const std::string key = given.starts_with("stem.") ? given.substr(5) : given;
            const bool stem = std::any_of(engine.stems().begin(), engine.stems().end(),
                                          [&](const auto& s) { return s.source.key == key; });
            if (!stem && engine.liveSourceIndex(key) < 0) {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("'{}' is not a stem in this project (the stems are: {})", key, stemKeys(engine)),
                              "name a stem key, role.<role> or audio for the mix", json{{"field", name}});
            }
            value = "stem." + key;
        }
        next[name] = value;
        named.push_back(name);
    }
    if (named.empty()) {
        return refuse(ToolErrorCode::InvalidArguments, "name at least one feed to set",
                      "the feeds are " + joinNames(kFeedNames));
    }
    auto parsed = audio::Feeds::fromJson(next);
    if (!parsed) {
        return refuse(ToolErrorCode::InvalidArguments, parsed.error().message);
    }
    const json canonical = parsed->toJson();
    json changed = json::array();
    for (const std::string& n : named) {
        const json was = before.contains(n) ? before.at(n) : json("audio");
        const json now = canonical.contains(n) ? canonical.at(n) : json("audio");
        if (was != now) {
            changed.push_back(n);
        }
    }
    json notes = json::array();
    for (const std::string& n : named) {
        const auto it = canonical.find(n);
        if (it == canonical.end() || !it->is_string()) {
            continue;
        }
        if (const auto role = audio::feedRole(it->get<std::string>())) {
            const bool any = std::any_of(engine.stems().begin(), engine.stems().end(),
                                         [&](const auto& s) { return s.source.role == *role; });
            if (!any) {
                notes.push_back(fmt::format("{}: no stem has the role {} yet, so it follows the mix until one does", n,
                                            audio::sourceRoleName(*role)));
            }
        }
    }
    if (canonical != before) {
        const json block = canonical.empty() ? json() : canonical;
        if (auto r = engine.checkProjectBlock("feeds", block); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
        if (auto r = engine.applyProjectBlocks({{"feeds", block}}); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
        engine.bumpProjectRevision();
        ctx.changes().note("project/feeds", "replace");
    }
    const json after = engine.projectBlock("feeds");
    json out{{"previous", before}, {"applied", after.is_object() ? after : json::object()}, {"changed", changed},
             {"notes", notes}};
    return ToolResult::ok(std::move(out),
                          changed.empty() ? "the feeds already were that" : fmt::format("{} feed(s) changed", changed.size()));
}

// ---- audio.apply_sections -------------------------------------------------------------------------------------------

ToolResult applySections(const json&, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const Hash128 key = engine.trackKey();
    if (engine.trackShared() == nullptr || engine.trackShared()->empty()) {
        return refuse(ToolErrorCode::FailedPrecondition, "the mix has no finished analysis, so there are no sections to write",
                      "load the project's audio, then run audio.analyze_song");
    }
    // ADR-3204: the sections the project stored come first; else the analysis cache's.
    std::optional<analysis::SongStructure> structure;
    std::string from = "analysis";
    if (const music::SongAnswers* stored = engine.songAnalysisForLoadedSong(); stored != nullptr && stored->sections.value) {
        structure = music::structureFromStored(*stored->sections.value, stored->durationSeconds,
                                               stored->beats.value ? stored->beats.value->bpm : 0.0);
        from = "stored (" + stored->sections.value->from.source + ")";
    } else {
        if (key == Hash128{}) {
            return refuse(ToolErrorCode::Unavailable, "the analysis cache is off, so found sections are not kept to write",
                          "turn the cache on and load the project again");
        }
        const auto found = music::cachedSections(key, analysis::AnalysisCache::shared());
        if (!found) {
            return refuse(ToolErrorCode::FailedPrecondition, "no sections have been found for this song yet",
                          "run audio.analyze_song and wait for it, then call again");
        }
        if (!found->structure || found->structure->sections.empty()) {
            return refuse(ToolErrorCode::FailedPrecondition,
                          "the analysis found no sections in this song" +
                              (found->reason.empty() ? std::string{} : ": " + found->reason),
                          "the song may be too short or have too few beats; sections can be added by hand");
        }
        structure = found->structure;
    }
    // The same fold the Studio panel's Analyze does, on a copy; the result goes in through the project-block path a
    // document patch uses, so undo, history and saving behave the same.
    seq::Sequence piece = engine.sequence();
    const seq::StructureApplied applied = seq::applyDetectedStructure(
        piece, *structure, true, engine.beatGrid().beats.beatTimes, engine.track() != nullptr);
    if (auto r = engine.applyProjectBlocks({{"sequence", piece.toJson()}}); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    engine.bumpProjectRevision();
    ctx.changes().note("project/sequence", "replace");

    json kept = json::array();
    std::set<std::string> seen;
    for (const std::string& k : applied.timeline.kept) {
        if (seen.insert(k).second) kept.push_back(k);
    }
    for (const std::string& k : applied.structure.keptSpans) {
        if (seen.insert(k).second) kept.push_back(k);
    }
    json out{{"applied", true},
             {"sections", piece.sectionTimeline.sections.size()},
             {"from", from},
             {"kept", kept},
             {"keptCount", kept.size()},
             {"summary", applied.summary},
             {"timeline", applied.timeline.summary()}};
    return ToolResult::ok(std::move(out), fmt::format("{} section(s) written; {} kept because a person set them",
                                                      piece.sectionTimeline.sections.size(), kept.size()));
}

// ---- audio.use_analysis ---------------------------------------------------------------------------------------------

// What the project's beats, sections and key are now, and where each comes from: read before and after, so the answer
// says what changed.
json analysisSummary(app::Engine& engine) {
    const SongRead read = readSong(engine);
    const analysis::TrackedGrid& grid = engine.beatGrid();
    json j;
    j["tempoBpm"] = grid.empty() ? json(nullptr) : json(round3(static_cast<double>(grid.beats.tempoBpm)));
    j["beatCount"] = grid.beats.beatTimes.size();
    j["beatsFrom"] = grid.manual                  ? "the project's manual beat clock"
                     : !grid.sourceKey.empty()    ? "stem." + grid.sourceKey
                     : !grid.stored.empty()       ? "stored (" + grid.stored + ")"
                                                  : "the analysis (not stored)";
    j["beatsPerBar"] = json{{"value", engine.meter().beatsPerBar}, {"assumed", grid.beatsPerBar == 0}};
    j["sections"] = json{{"count", read.sections.sections.size()}, {"from", read.sections.from}};
    json key = nullptr;
    if (read.stored != nullptr && read.stored->key.value) {
        std::map<std::pair<int, bool>, double> total;
        for (const auto& r : read.stored->key.value->ranges) {
            total[{r.tonic, r.minor}] += r.end - r.start;
        }
        const auto whole = std::max_element(total.begin(), total.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
        key = json{{"value", music::keyName(whole.first, whole.second)},
                   {"source", read.stored->key.value->from.source},
                   {"ranges", read.stored->key.value->ranges.size()}};
    } else if (!read.cacheOff) {
        if (const auto chroma = music::cachedKeyChroma(read.harmony, read.trackKey, analysis::AnalysisCache::shared())) {
            const music::SongKeys keys = music::findKeys(read.input, *chroma);
            if (keys.whole.key) {
                key = json{{"value", keys.whole.key->name()}, {"source", "the analysis (not stored)"}};
            }
        }
    }
    j["key"] = std::move(key);
    return j;
}

ToolResult useAnalysis(const json&, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    auto track = engine.trackShared();
    if (track == nullptr || track->empty() || engine.audioFile() == nullptr) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "no song is loaded (or its analysis is not finished), so there is nothing to store",
                      "load the project's audio and let its analysis finish, then run audio.analyze_song");
    }
    if (engine.trackKey() == Hash128{}) {
        return refuse(ToolErrorCode::Unavailable,
                      "the analysis cache is off (AVGEN_ANALYSIS_CACHE), so the analysis is not kept to store",
                      "turn the cache on and load the project again");
    }
    const SongRead read = readSong(engine);
    const music::Gathered gathered = music::gatherFromCache(analysisContext(engine, read), engine.songProviders(),
                                                            analysis::AnalysisCache::shared());
    if (!gathered.sectionsFound) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "audio.analyze_song has not been run for this song, so there is nothing to store yet",
                      "run audio.analyze_song, wait for the job to finish, then call audio.use_analysis again");
    }
    const music::Chosen chosen = music::chooseAnswers(gathered.inputs);
    const music::SongAnswers& answers = chosen.answers;
    if (!answers.beats.value && !answers.sections.value && !answers.key.value) {
        return refuse(ToolErrorCode::FailedPrecondition,
                      "the analysis found no beats, sections or key in this song, so there is nothing to store",
                      "check the song with audio.get_song_overview");
    }
    // What is stored is exactly what a save and a reload gives back.
    auto reread = music::SongAnswers::fromJson(answers.toJson());
    if (!reread) {
        return refuse(ToolErrorCode::Internal, "the chosen answers could not be stored: " + reread.error().message);
    }
    json passed = json::array();
    for (const music::PassedOver& p : chosen.passedOver) {
        passed.push_back(json{{"part", p.part}, {"source", p.source}, {"reason", p.reason}});
    }
    const json before = analysisSummary(engine);
    const bool same = engine.songAnalysis().has_value() && *engine.songAnalysis() == *reread;
    if (!same) {
        if (auto r = engine.applyProjectBlocks({{"songAnalysis", answers.toJson()}}); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
        engine.bumpProjectRevision();
        ctx.changes().note("project/songAnalysis", "replace");
    }
    json out{{"applied", !same}, {"before", before}, {"now", analysisSummary(engine)}, {"passedOver", std::move(passed)}};
    json sources = json::object();
    sources["beats"] = answers.beats.value ? json(answers.beats.value->from.source) : json(nullptr);
    sources["sections"] = answers.sections.value ? json(answers.sections.value->from.source) : json(nullptr);
    sources["key"] = answers.key.value ? json(answers.key.value->from.source) : json(nullptr);
    out["sources"] = std::move(sources);
    json missing = json::object();
    if (!answers.beats.value) missing["beats"] = answers.beats.reason;
    if (!answers.sections.value) missing["sections"] = answers.sections.reason;
    if (!answers.key.value) missing["key"] = answers.key.reason;
    out["noAnswer"] = std::move(missing);
    const std::string summary = same ? "the project already stores exactly these answers"
                                     : fmt::format("stored: beats from {}, sections from {}, key from {}",
                                                   answers.beats.value ? answers.beats.value->from.source : "none",
                                                   answers.sections.value ? answers.sections.value->from.source : "none",
                                                   answers.key.value ? answers.key.value->from.source : "none");
    return ToolResult::ok(std::move(out), summary);
}

} // namespace

// ---- the worker -----------------------------------------------------------------------------------------------------

SectionsJobResult runSectionsJob(std::shared_ptr<const analysis::AnalysisTrack> track, const Hash128& trackKey,
                                 analysis::AnalysisCache& cache, const std::function<bool()>& cancelled,
                                 const std::function<void(double, const std::string&)>& progress) {
    const music::JobProgress report = [&](double fraction, const std::string& phase) {
        if (progress) {
            progress(fraction, phase);
        }
        return !(cancelled && cancelled());
    };
    music::SectionsResult r = music::detectSections(std::move(track), trackKey, cache, report);
    SectionsJobResult out;
    out.cancelled = r.cancelled;
    if (!r.cancelled) {
        out.value = sectionsAnswer(r);
    }
    return out;
}

namespace {

// A flag a child process can poll, kept in step with the job's own cancel check while a provider call is under way: the
// helper runs for many seconds and the job's flag is a function, not an atomic.
class CancelBridge {
public:
    explicit CancelBridge(const std::function<bool()>& cancelled) {
        watcher_ = std::thread([this, &cancelled] {
            while (!stop_.load(std::memory_order_relaxed)) {
                if (cancelled && cancelled()) {
                    flag_.store(true, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
    }
    ~CancelBridge() {
        stop_.store(true, std::memory_order_relaxed);
        watcher_.join();
    }
    CancelBridge(const CancelBridge&) = delete;
    CancelBridge& operator=(const CancelBridge&) = delete;
    [[nodiscard]] const std::atomic<bool>* flag() const { return &flag_; }

private:
    std::atomic<bool> flag_{false};
    std::atomic<bool> stop_{false};
    std::thread watcher_;
};

template <typename T>
bool wasCancelled(const music::ProviderAnswer<T>& a) {
    return !a.outcome && a.outcome.error().cancelled;
}

} // namespace

SectionsJobResult runSongJob(const SongJobInput& input, analysis::AnalysisCache& cache, const std::function<bool()>& cancelled,
                             const std::function<void(double, const std::string&)>& progress) {
    // How much of the bar each part takes, by what it costs, counting only the parts still to do.
    constexpr double kBeatsWeight = 3.0;
    constexpr double kAppleWeight = 3.0;
    constexpr double kSectionsWeight = 3.0;
    constexpr double kOverAppleWeight = 1.0;
    constexpr double kKeyWeight = 5.0;
    constexpr double kLoudnessWeight = 2.0;
    const providers::RunControl none;
    const std::shared_ptr<const audio::AudioFile> noAudio;
    const double songSeconds = input.audio != nullptr ? input.audio->durationSeconds()
                               : input.track != nullptr && !input.track->empty() ? input.track->frames().back().timeSeconds
                                                                                 : 0.0;
    const bool haveBeats = music::askBeatThis(input.providers.beatThis, input.songHash, noAudio, cache, none, false).outcome.has_value() ||
                           !input.providers.beatThis.version || !input.providers.beatThis.version();
    const bool haveApple = music::askApple(input.providers.apple, input.songHash, noAudio, cache, none, false).outcome.has_value() ||
                           !input.providers.apple.version || !input.providers.apple.version();
    const bool haveSections = music::cachedSections(input.trackKey, cache).has_value();
    const bool haveKey = music::cachedKeyChroma(input.harmony, input.trackKey, cache).has_value();
    const bool haveLoudness = music::cachedLoudness(input.trackKey, cache).has_value();
    const double total = (haveBeats ? 0.0 : kBeatsWeight) + (haveApple ? 0.0 : kAppleWeight) +
                         (haveSections ? 0.0 : kSectionsWeight) + (haveKey ? 0.0 : kKeyWeight) +
                         (haveLoudness ? 0.0 : kLoudnessWeight);
    double base = 0.0;
    // `span` is this part's share of the bar; the parts after the first read it as they are reached.
    const auto partShare = [&](bool have, double weight) {
        const double from = base;
        const double span = have || total <= 0.0 ? 0.0 : weight / total;
        base += span;
        return std::pair<double, double>{from, span};
    };
    const auto partProgress = [&](bool have, double weight) -> music::JobProgress {
        const auto [from, span] = partShare(have, weight);
        return [=, &progress, &cancelled](double fraction, const std::string& phase) {
            if (progress) {
                progress(std::min(1.0, from + span * fraction), phase);
            }
            return !(cancelled && cancelled());
        };
    };
    const auto providerControl = [&](bool have, double weight, const CancelBridge& bridge) {
        const auto [from, span] = partShare(have, weight);
        providers::RunControl c;
        c.cancel = bridge.flag();
        c.progress = [=, &progress](double fraction, std::string_view phase) {
            if (progress) {
                progress(std::min(1.0, from + span * fraction), std::string(phase));
            }
        };
        return c;
    };

    SectionsJobResult out;

    // ---- the providers (ADR-3204): each raw answer is kept by the song's hash and the provider's version ----
    music::ProviderAnswer<providers::beat_this::BeatThisResult> beat;
    music::ProviderAnswer<providers::apple::AppleAnalysis> apple;
    {
        CancelBridge bridge(cancelled);
        if (cancelled && cancelled()) { // asked to stop before any provider ran
            out.cancelled = true;
            return out;
        }
        beat = music::askBeatThis(input.providers.beatThis, input.songHash, input.audio, cache,
                                  providerControl(haveBeats, kBeatsWeight, bridge));
        if (wasCancelled(beat) || (cancelled && cancelled())) {
            out.cancelled = true;
            return out;
        }
        apple = music::askApple(input.providers.apple, input.songHash, input.audio, cache,
                                providerControl(haveApple, kAppleWeight, bridge));
        if (wasCancelled(apple) || (cancelled && cancelled())) {
            out.cancelled = true;
            return out;
        }
    }
    if (!beat.outcome) {
        log::info("song analysis: Beat This! passed over: {}", beat.outcome.error().reason);
    }
    if (!apple.outcome) {
        log::info("song analysis: Apple's analysis passed over: {}", apple.outcome.error().reason);
    }

    // ---- the engine's own: sections, then the same detector over Apple's starts ----
    music::SectionsResult sections = music::detectSections(input.track, input.trackKey, cache, partProgress(haveSections, kSectionsWeight));
    if (sections.cancelled) {
        out.cancelled = true;
        return out;
    }
    music::PartOutcome sectionsPart;
    const bool found = sections.structure.has_value() && !sections.structure->sections.empty();
    sectionsPart.state = !found ? music::PartState::Unavailable : sections.fromCache ? music::PartState::Cached : music::PartState::Done;
    if (!found) {
        sectionsPart.reason = sections.reason.empty() ? "the song's analysis found no sections" : sections.reason;
    }
    std::optional<music::SectionsResult> overApple;
    bool overAppleFresh = false;
    if (apple.outcome) {
        const std::vector<double> starts = music::appleSectionStarts(*apple.outcome, songSeconds);
        if (!starts.empty()) {
            analysis::StructureConfig config;
            config.boundaries = starts;
            overApple = music::detectSections(input.track, input.trackKey, cache, partProgress(false, kOverAppleWeight), config);
            if (overApple->cancelled) {
                out.cancelled = true;
                return out;
            }
            overAppleFresh = !overApple->fromCache;
        }
    }

    const music::PartOutcome keyPart =
        music::findKeyPart(input.harmony, input.audio, input.trackKey, cache, partProgress(haveKey, kKeyWeight));
    if (keyPart.state == music::PartState::Cancelled) {
        out.cancelled = true;
        return out;
    }
    const music::PartOutcome loudPart =
        music::measureLoudnessPart(input.audio, input.trackKey, cache, partProgress(haveLoudness, kLoudnessWeight));
    if (loudPart.state == music::PartState::Cancelled) {
        out.cancelled = true;
        return out;
    }

    // ---- which source answered what: the ADR's order over what is now kept, with this run's failures' reasons ----
    music::SongAnalysisContext context;
    context.track = input.track;
    context.trackKey = input.trackKey;
    context.songHash = input.songHash;
    context.durationSeconds = songSeconds;
    context.harmony = input.harmony;
    context.engineVersion = input.engineVersion;
    music::Gathered gathered = music::gatherFromCache(context, input.providers, cache);
    gathered.inputs.beatThis = beat.outcome;
    gathered.inputs.beatThisVersion = beat.version;
    gathered.inputs.apple = apple.outcome;
    gathered.inputs.appleVersion = apple.version;
    if (overApple) {
        gathered.inputs.sectionsOverApple = overApple->structure && !overApple->structure->sections.empty()
                                                ? overApple->structure : std::nullopt;
        gathered.inputs.sectionsOverAppleReason = overApple->reason;
    }
    const music::Chosen chosen = music::chooseAnswers(gathered.inputs);
    for (const music::PassedOver& p : chosen.passedOver) {
        if (p.source != music::kSourceApple || p.part != "beats") {
            log::info("song analysis: {} for {} passed over: {}", p.source, p.part, p.reason);
        }
    }
    if (progress) {
        progress(1.0, "done");
    }

    const auto stateOf = [](bool fresh) { return fresh ? music::PartState::Done : music::PartState::Cached; };
    music::PartOutcome beatsPart{music::PartState::Unavailable, chosen.answers.beats.reason};
    if (chosen.answers.beats.value) {
        const bool fromBeatThis = chosen.answers.beats.value->from.source == music::kSourceBeatThis;
        beatsPart = {fromBeatThis ? stateOf(!beat.fromCache) : music::PartState::Cached, {}};
    }
    music::PartOutcome sectionsChosen = sectionsPart;
    if (chosen.answers.sections.value && chosen.answers.sections.value->from.source == music::kSourceApple) {
        sectionsChosen = {stateOf(!apple.fromCache || overAppleFresh), {}};
    } else if (!chosen.answers.sections.value && !sectionsPart.reason.empty()) {
        sectionsChosen = sectionsPart;
    }
    music::PartOutcome keyChosen = keyPart;
    if (chosen.answers.key.value && chosen.answers.key.value->from.source == music::kSourceApple) {
        keyChosen = {stateOf(!apple.fromCache), {}};
    } else if (!chosen.answers.key.value && keyPart.state != music::PartState::Unavailable) {
        keyChosen = {music::PartState::Unavailable, chosen.answers.key.reason};
    }
    out.value = sectionsAnswer(sections);
    out.value["parts"] = json{{"beats", partWithSource(beatsPart, chosen, "beats", sourceOf(chosen.answers.beats))},
                              {"sections", partWithSource(sectionsChosen, chosen, "sections", sourceOf(chosen.answers.sections))},
                              {"key", partWithSource(keyChosen, chosen, "key", sourceOf(chosen.answers.key))},
                              {"loudness", partJson(loudPart)}};
    out.value["next"] = "audio.use_analysis stores the chosen beats, sections and key in the project";
    return out;
}

// ---- registration ---------------------------------------------------------------------------------------------------

void registerMusicTools(ToolRegistry& registry) {
    add(registry, "audio.analyze_song", "Analyse the song: sections, key, loudness",
        "Find the song's beats, sections, key and loudness in the background (a job: job.wait for it, job.cancel stops it). "
        "It asks the engine's own analysis and, where they are installed, Beat This! (beats and bar lines) and Apple's "
        "analysis (section starts and key). It does not look for chords, melody or odd time signatures (5/4, 7/8). "
        "Returns at once with cached: true only when every part is already found and no "
        "installed source is left to ask; otherwise it does only what is missing, and `parts` says for each of beats, "
        "sections, key and loudness done, cached or unavailable, which `source` answered it, and in `passedOver` which other "
        "source did not and why (one failing does not lose the others). Needs the mix's analysis to be finished. Refused in "
        "a live show. Section labels are guesses from energy and repetition. Everything goes in the analysis cache and the "
        "project changes in no way: audio.get_song_overview reads it, audio.use_analysis stores the chosen answers in the "
        "project, and audio.apply_sections writes the sections into the timeline.",
        schema::object(json::object()), jobAnnotations(),
        schema::object({{"cached", schema::boolean("True when everything was already found and no installed source is left to ask: no job was started")},
                        {"job", schema::string("The job's id: job.wait, job.status, job.cancel")},
                        {"state", schema::string("queued, running or done")},
                        {"found", schema::boolean("Whether any sections were found")},
                        {"sections", schema::integer("How many sections")},
                        {"parts", anything("{beats, sections, key, loudness}, each {state: cached, done, unavailable, reason, source, passedOver}")}},
                       {"cached"}, true),
        analyzeSong);

    add(registry, "audio.get_song_overview", "The whole song at a glance",
        "The whole song in one answer: length, tempo (kind, source, confidence, alternatives), beats per bar (assumed, "
        "not detected; bar counts rest on it), sections with the stems active, entering and leaving in each, and what each stem does "
        "(active share, first entry, onsets per second, brightness), the key (a guess to check by ear, with confidence and "
        "alternatives; a section's key only where it differs from the song's), the loudness (measured), whether the beat "
        "looks steady (advice, worded as a doubt) and the silences. Reads finished analysis only and starts nothing: key, "
        "loudness and steadyBeat appear once audio.analyze_song has run. "
        "Sections are the project's own when it has them, else those audio.analyze_song found; sectionsFrom says which "
        "(sectionTimeline, structure, analysis, none). Section labels are guesses from energy. Not detected at all: chords, melody and time signatures such as 5/4 "
        "or 7/8 (beatsPerBar is then an assumed 4). `unavailable` names what "
        "could not be given and what to do. Read `warnings` first. A confidence is the share of such answers that were right on "
        "test songs: 0.8 or more is dependable, below it check before building on it.",
        schema::object(json::object()), readAnnotations(),
        schema::object({{"durationSec", schema::number("The song's length in seconds")},
                        {"tempo", anything("{bpm, kind, source, confidence, alternatives}, or null with no beat grid")},
                        {"beatsPerBar", anything("{value, assumed, kind, source}")},
                        {"sectionsFrom", schema::string("sectionTimeline, structure, analysis or none")},
                        {"key", anything("{value, verdict, kind, source, confidence, alternatives, heardFrom, note, sections}; absent until analysed")},
                        {"loudness", anything("{integratedLufs, shortTermMaxLufs, rangeLu, truePeakDbtp, kind, source}; absent until analysed")},
                        {"steadyBeat", anything("{looksSteady, confidence, kind, basis, advice}: advice only")},
                        {"silences", objects("{start, end, confidence, kind, basis}")},
                        {"sections", objects("In time order")},
                        {"stems", objects("One per stem")},
                        {"warnings", schema::array(schema::string("One sentence"), "Read these first: what would spoil a plan, such as bars that are assumed")},
                        {"unavailable", objects("{what, reason}")}},
                       {"durationSec", "sectionsFrom", "sections", "stems", "unavailable"}, true),
        getSongOverview);

    add(registry, "audio.get_timeline", "A feature over time",
        "Named features over a range, for the mix and/or stems (sources \"mix\", \"stem.<key>\"). Features: " + featureList() +
            ". Every point has the mean and the maximum over its window, so a short peak is not hidden; values \"mean\" "
            "gives the mean alone, half the size. resolution: seconds (with step), beat, bar, or section (needs found "
            "sections). maxPoints (default 400) is per series, with 4000 points over all series; if more windows are asked for "
            "they are joined and `joined` says how many at a time, so ask for a shorter span for detail. Absent values are null.",
        schema::object({{"sources", schema::array(schema::string("mix or stem.<key>"), "At least one", 1)},
                        {"features", schema::array(schema::string("A feature name"), "At least one", 1)},
                        {"start", schema::number("Seconds (default 0)", 0.0)},
                        {"end", schema::number("Seconds (default: the song's end)", 0.0)},
                        {"resolution", schema::string("Window size (default seconds)", {"seconds", "beat", "bar", "section"})},
                        {"step", schema::number("Seconds per window for resolution seconds (default 1)", 0.001)},
                        {"values", schema::string("Both the mean and the maximum (default), or the mean alone", {"both", "mean"})},
                        {"maxPoints", schema::integer("Most points for each series (default 400); all series together keep to 4000", 1, 2000)}},
                       {"sources", "features"}),
        readAnnotations(),
        schema::object({{"resolution", schema::string("What was used")},
                        {"starts", schema::array(schema::number("Window start, seconds"), "One per window")},
                        {"ends", schema::array(schema::number("Window end, seconds"), "One per window")},
                        {"joined", schema::integer("Windows joined into each point; 1 when none were")},
                        {"series", objects("{source, feature, unit, mean, max}")},
                        {"note", schema::string("Present for resolution bar when the bars are assumed, not detected")},
                        {"unavailable", objects("{what, reason}")}},
                       {"starts", "ends", "joined", "series"}, true),
        getTimeline);

    add(registry, "audio.find_events", "What happens in the song",
        "Entrances and exits of stems, silences, builds, drops and breaks, found by rules over the finished analysis (no model, "
        "nothing named by an instrument). Each event has its type, when (start and end, or `at` for an instant), the stems "
        "it is about, a confidence, kind and the plain-words `basis` it was found from. Builds and drops are the least "
        "certain: read the basis, and check a surprising one with audio.get_timeline. Most builds in finished songs are missed: none listed does not mean none there. No chord changes, melody or notes are found. Filters: types, start and end, stem. "
        "Time order; `limit` (default 40, most 200) cuts the list and `total`, `leftOut` and `note` say so. Starts nothing. "
        "Refused in a live show: it takes tens of milliseconds on a long song.",
        schema::object({{"types", schema::array(schema::string("An event type", {"entrance", "exit", "silence", "build", "drop", "break"}),
                                                "Only these types (default all)", 1)},
                        {"start", schema::number("Seconds: events from here (default 0)", 0.0)},
                        {"end", schema::number("Seconds: events before here (default: the song's end)", 0.0)},
                        {"stem", schema::string("Only events about this stem key")},
                        {"limit", schema::integer("Most events returned (default 40)", 1, 200)}}),
        heavyReadAnnotations("finding events reads the whole mix and every stem, which takes tens of milliseconds on a long song and would hold up the live frame"),
        schema::object({{"events", objects("In time order: {type, start/end or at, stems, confidence, kind, source, basis}")},
                        {"total", schema::integer("Events that match")},
                        {"shown", schema::integer("Events returned")},
                        {"leftOut", schema::integer("Events not returned")},
                        {"buildsNote", schema::string("Present when no build was found: builds are often missed, so it is not proof there is none")},
                        {"limit", schema::integer("The limit used")},
                        {"barSeconds", schema::number("What a bar was taken to be")},
                        {"barsFromBeatGrid", schema::boolean("True when bars came from the beat grid, else two seconds")},
                        {"unavailable", objects("{what, reason}")}},
                       {"events", "total", "leftOut"}, true),
        findEventsTool);

    add(registry, "audio.compare_sections", "What differs between two sections",
        "What changed from section a to section b, and what did not (ids from audio.get_song_overview, such as s3 and s7). "
        "A change is listed only when it is larger than the ordinary variation inside the two sections, and every "
        "value has its unit. `unchanged` says what was measured and held, so \"nothing changed in brightness\" is an "
        "answer; `unavailable` says what could not be measured. Covers stems entering or leaving, level, brightness, onset "
        "rate, width, low, mid and high bands, and length. Starts nothing. Refused in a live show: it takes over ten "
        "milliseconds on a long song.",
        schema::object({{"a", schema::string("The first section's id")}, {"b", schema::string("The second section's id")}}, {"a", "b"}),
        heavyReadAnnotations("comparing two sections reads the whole mix and every stem over them, which takes over ten milliseconds on a long song and would hold up the live frame"),
        schema::object({{"a", anything("{id, label, start, end}")},
                        {"b", anything("{id, label, start, end}")},
                        {"changed", objects("{what, subject, change, from, to, unit, ordinaryVariation, text}")},
                        {"unchanged", objects("Measured and not changed: the same shape")},
                        {"unavailable", objects("{what, reason}")}},
                       {"a", "b", "changed", "unchanged"}, true),
        compareSectionsTool);

    add(registry, "audio.compare_stems", "How the stems line up",
        "How stems relate over a span (default: the whole song, every stem). Per pair: the share of onsets that land "
        "together, the share chance alone gives on the same rhythmic grid, the relation in words, the usual lag and "
        "shared bands. Together is not cause: two parts on one grid line up without either following the other. Most "
        "telling pairs first; `limit` (default 10) caps the list and pairsLeftOut counts the rest, so name stems to see "
        "others. Contrasts say when a stem enters, exits or changes, the first 20 in time order: "
        "shorten the span for more. Refused in a live show: a long song with many stems takes a while.",
        schema::object({{"stems", schema::array(schema::string("A stem key"), "Which stems (default all)", 2)},
                        {"start", schema::number("Seconds (default 0)", 0.0)},
                        {"end", schema::number("Seconds (default: the song's end)", 0.0)},
                        {"limit", schema::integer("Most pairs returned (default 10)", 1, 50)}}),
        compareAnnotations(),
        schema::object({{"span", anything("{start, end}")},
                        {"pairs", objects("Most telling first")},
                        {"pairsTotal", schema::integer("All pairs compared")},
                        {"pairsLeftOut", schema::integer("Pairs not shown")},
                        {"contrasts", objects("{stem, what, at}")},
                        {"unavailable", objects("{what, reason}")}},
                       {"pairs", "pairsTotal", "pairsLeftOut"}, true),
        compareStems);

    json feedProps = json::object();
    for (const char* n : kFeedNames) {
        const std::string_view feed = n;
        const bool hit = feed == "hits" || feed == "low" || feed == "onset";
        feedProps[n] = schema::string(std::string("Source for ") + n + ": audio or \"\" (the mix), a stem key" +
                                      (hit ? ", role.<role>, or contact.<name>" : ", or role.<role>"));
    }
    add(registry, "audio.set_feeds", "Choose the audio feeds",
        "Choose which source drives each feed: beat (the beat clock), hits, low, onset, levels, history, historySpectrum, "
        "historyOnsets. A value is \"audio\" or \"\" (the mix), a stem key (or stem.<key>), or role.<role>. hits, low and onset also take "
        "contact.<name>, a signal that a contact rule of the scene sends (contact.set_rule): then steps, landings or touches "
        "drive all that follows the music's hits, and the sound does not. Feeds you do not name keep their value. Returns previous and applied. Checked: an unknown stem is refused with the valid "
        "names. One undoable step. Refused in a live show: it rebuilds the beat grid.",
        schema::object(std::move(feedProps)),
        editAnnotations("changing a feed rebuilds the beat grid and the response feed, which stalls the live frame"),
        schema::object({{"previous", anything("The feeds block before; {} means the mix feeds everything")},
                        {"applied", anything("The feeds block now")},
                        {"changed", schema::array(schema::string("A feed name"), "The feeds whose value changed")},
                        {"notes", schema::array(schema::string("A note"), "Worth knowing, e.g. a role no stem has")}},
                       {"previous", "applied", "changed"}, true),
        setFeeds);

    add(registry, "audio.apply_sections", "Write the found sections into the project",
        "Write the sections audio.analyze_song found into the project as one undoable step, the way Studio's Analyze "
        "does. Sections a person made or edited are kept (boundaries, label, type), and `kept` lists them. Afterwards "
        "the section.* signals and the overview use them without Studio. Needs audio.analyze_song to have run. Refused "
        "in a live show.",
        schema::object(json::object()),
        editAnnotations("it rewrites the section timeline the show is playing and installs the sequence"),
        schema::object({{"applied", schema::boolean("True when the sections were written")},
                        {"sections", schema::integer("Sections in the project now")},
                        {"kept", schema::array(schema::string("A kept section"), "What was kept because a person set it")},
                        {"keptCount", schema::integer("How many were kept")},
                        {"summary", schema::string("In words")}},
                       {"applied", "sections", "kept"}, true),
        applySections);

    add(registry, "audio.use_analysis", "Store the chosen beats, sections and key in the project",
        "Choose the best answer for the song's beats and bar lines (Beat This!, else the engine), section starts (Apple, else "
        "the engine) and key (Apple, else the engine) from what audio.analyze_song kept, and write them into the project as "
        "one undoable step. With them stored, the project plays, seeks and renders the same beats on every Mac, whatever "
        "analysis is installed there. Needs audio.analyze_song to have run: it refuses with a plain reason otherwise. "
        "Says what changed (tempo, beat count, beats per bar, sections, key, and where each came from) and, for every "
        "source that could have answered and did not, why. Replaces a previous stored analysis of this song, so call it "
        "once for a new song and again only when asked to. Changes nothing but this one block. Refused in a live show.",
        schema::object(json::object()),
        editAnnotations("it replaces the beat clock's grid and the meter a show is playing"),
        schema::object({{"applied", schema::boolean("False when the project already held exactly these answers")},
                        {"before", anything("{tempoBpm, beatCount, beatsFrom, beatsPerBar, sections, key} before")},
                        {"now", anything("The same, after")},
                        {"sources", anything("{beats, sections, key}: the source of each stored answer, or null")},
                        {"passedOver", objects("{part, source, reason}: a source that could have answered and did not")},
                        {"noAnswer", anything("{beats, sections, key}: the reason, for a part nothing could answer")}},
                       {"applied", "before", "now", "sources"}, true),
        useAnalysis);
}

} // namespace avgen::ai
