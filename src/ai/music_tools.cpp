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
#include "music/compare.hpp"
#include "music/overview.hpp"
#include "music/song_job.hpp"
#include "music/timeline.hpp"
#include "seq/apply_structure.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <set>

namespace avgen::ai {

namespace {

using nlohmann::json;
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

// Reads like the others, but its work grows with the square of the stem count, on the host thread: not in a show.
ToolAnnotations compareAnnotations() {
    ToolAnnotations a = readAnnotations();
    return withLive(std::move(a), LiveShow::Never, "comparing many stems takes long enough to hold up the live frame");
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
    out.cacheOff = key == Hash128{};
    if (!out.cacheOff) {
        out.found = music::cachedSections(key, analysis::AnalysisCache::shared());
    }
    out.sections = music::sectionsFor(engine.sequence(), out.found);
    in.sections = out.sections.sections;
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
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    if (const auto stored = music::cachedSections(key, cache)) {
        json out = sectionsAnswer(*stored);
        out["cached"] = true;
        out["state"] = "done";
        out["next"] = "audio.get_song_overview reads them; audio.apply_sections writes them into the project";
        return ToolResult::ok(std::move(out), "sections already found; no job started");
    }
    // The same song's job already running: hand back that one rather than start a second.
    for (const api::JobRecord& rec : session->jobs().list()) {
        if (rec.tool == "audio.analyze_song" && !api::jobFinished(rec.state) &&
            rec.request.value("trackKey", std::string{}) == key.hex()) {
            return ToolResult::ok(json{{"job", rec.id}, {"state", api::jobStateName(rec.state)}, {"kind", "sections"},
                                       {"tool", "audio.analyze_song"}, {"cached", false}, {"alreadyRunning", true}},
                                  rec.id + " is already finding this song's sections");
        }
    }
    json request{{"trackKey", key.hex()}};
    ToolResult started = api::startCpuJob(
        *session, "audio.analyze_song", "sections", std::move(request),
        [track = std::move(track), key](api::CpuJobContext& job) {
            api::CpuJobOutcome out;
            SectionsJobResult r = runSectionsJob(
                track, key, analysis::AnalysisCache::shared(), [&job] { return job.cancelled(); },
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
    out["durationSec"] = round3(o.durationSeconds);
    if (o.tempoBpm) {
        json t = provenanceJson(o.tempo);
        t["bpm"] = round3(*o.tempoBpm);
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
    }
    bpb.erase("alternatives");
    out["beatsPerBar"] = std::move(bpb);

    out["sectionsFrom"] = read.sections.from;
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
        putIf(j, "confidence", s.section.confidence);
        putIf(j, "startConfidence", s.section.startConfidence);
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
    out["unavailable"] = unavailableJson(o.unavailable);
    return ToolResult::ok(std::move(out), fmt::format("{} s, {} section(s), {} stem(s)", round3(o.durationSeconds),
                                                      o.sections.size(), o.stems.size()));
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
    req.maxPoints = static_cast<std::size_t>(args.value("maxPoints", 400));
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
    if (req.resolution == music::Resolution::Bar && !read.input.beatsPerBarStated) {
        out["barNote"] = fmt::format("Bars assume {} beats; beats per bar is not detected.", read.input.meter.sanitized().beatsPerBar);
    }
    out["starts"] = std::move(starts);
    out["ends"] = std::move(ends);
    out["joined"] = timeline->joined;
    if (timeline->joined > 1) {
        out["joinedNote"] = fmt::format(
            "More windows were asked for than maxPoints allows, so each point joins {} of them: mean is over the joined "
            "span and max is the highest value inside it. Ask for a shorter span for detail.",
            timeline->joined);
    }
    json list = json::array();
    for (const auto& s : timeline->series) {
        list.push_back(json{{"source", s.source}, {"feature", s.feature}, {"unit", s.unit}, {"mean", series(s.mean)},
                            {"max", series(s.max)}});
    }
    out["series"] = std::move(list);
    out["unavailable"] = unavailableJson(timeline->unavailable);
    return ToolResult::ok(std::move(out), fmt::format("{} point(s) for {} series", timeline->windows.size(), timeline->series.size()));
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
                      "audio.import_stem adds a stem");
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
        putIf(j, "confidence", p.provenance.confidence);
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
    // The same fold the Studio panel's Analyze does, on a copy; the result goes in through the project-block path a
    // document patch uses, so undo, history and saving behave the same.
    seq::Sequence piece = engine.sequence();
    const seq::StructureApplied applied = seq::applyDetectedStructure(
        piece, *found->structure, true, engine.beatGrid().beats.beatTimes, engine.track() != nullptr);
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
             {"from", "analysis"},
             {"kept", kept},
             {"keptCount", kept.size()},
             {"summary", applied.summary},
             {"timeline", applied.timeline.summary()}};
    return ToolResult::ok(std::move(out), fmt::format("{} section(s) written; {} kept because a person set them",
                                                      piece.sectionTimeline.sections.size(), kept.size()));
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

// ---- registration ---------------------------------------------------------------------------------------------------

void registerMusicTools(ToolRegistry& registry) {
    add(registry, "audio.analyze_song", "Find the song's sections",
        "Find the song's sections in the background (a job: job.wait for it, job.cancel stops it). Returns at once with "
        "cached: true when they are already found. Needs the mix's analysis to be finished. Refused in a live show. "
        "Section labels are guesses from energy and repetition. Found sections go in the analysis cache; "
        "audio.apply_sections writes them into the project.",
        schema::object(json::object()), jobAnnotations(),
        schema::object({{"cached", schema::boolean("True when the sections were already found: no job was started")},
                        {"job", schema::string("The job's id: job.wait, job.status, job.cancel")},
                        {"state", schema::string("queued, running or done")},
                        {"found", schema::boolean("Cached: whether any sections were found")},
                        {"sections", schema::integer("Cached: how many")}},
                       {"cached"}, true),
        analyzeSong);

    add(registry, "audio.get_song_overview", "The whole song at a glance",
        "The whole song in one answer: length, tempo (kind, source, confidence, alternatives), beats per bar (assumed, "
        "not detected; bar counts rest on it), sections with the stems active, entering and leaving in each, and what each stem does "
        "(active share, first entry, onsets per second, brightness). Reads finished analysis only and starts nothing. "
        "Sections are the project's own when it has them, else those audio.analyze_song found; sectionsFrom says which "
        "(sectionTimeline, structure, analysis, none). Section labels are guesses from energy. `unavailable` names what "
        "could not be given and what to do.",
        schema::object(json::object()), readAnnotations(),
        schema::object({{"durationSec", schema::number("The song's length in seconds")},
                        {"tempo", anything("{bpm, kind, source, confidence, alternatives}, or null with no beat grid")},
                        {"beatsPerBar", anything("{value, assumed, kind, source}")},
                        {"sectionsFrom", schema::string("sectionTimeline, structure, analysis or none")},
                        {"sections", objects("In time order")},
                        {"stems", objects("One per stem")},
                        {"unavailable", objects("{what, reason}")}},
                       {"durationSec", "sectionsFrom", "sections", "stems", "unavailable"}, true),
        getSongOverview);

    add(registry, "audio.get_timeline", "A feature over time",
        "Named features over a range, for the mix and/or stems (sources \"mix\", \"stem.<key>\"). Features: " + featureList() +
            ". Every point has the mean and the maximum over its window, so a short peak is not hidden. resolution: "
            "seconds (with step), beat, bar, or section (needs found sections). If more windows are asked for than "
            "maxPoints (default 400) they are joined and `joined` says how many at a time; ask for a shorter span for "
            "detail. Absent values are null.",
        schema::object({{"sources", schema::array(schema::string("mix or stem.<key>"), "At least one", 1)},
                        {"features", schema::array(schema::string("A feature name"), "At least one", 1)},
                        {"start", schema::number("Seconds (default 0)", 0.0)},
                        {"end", schema::number("Seconds (default: the song's end)", 0.0)},
                        {"resolution", schema::string("Window size (default seconds)", {"seconds", "beat", "bar", "section"})},
                        {"step", schema::number("Seconds per window for resolution seconds (default 1)", 0.001)},
                        {"maxPoints", schema::integer("Most points over all series (default 400)", 1, 2000)}},
                       {"sources", "features"}),
        readAnnotations(),
        schema::object({{"resolution", schema::string("What was used")},
                        {"starts", schema::array(schema::number("Window start, seconds"), "One per window")},
                        {"ends", schema::array(schema::number("Window end, seconds"), "One per window")},
                        {"joined", schema::integer("Windows joined into each point; 1 when none were")},
                        {"series", objects("{source, feature, unit, mean, max}")},
                        {"unavailable", objects("{what, reason}")}},
                       {"starts", "ends", "joined", "series"}, true),
        getTimeline);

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
        feedProps[n] = schema::string(std::string("Source for ") + n + ": audio or \"\" (the mix), a stem key, or role.<role>");
    }
    add(registry, "audio.set_feeds", "Choose the audio feeds",
        "Choose which source drives each feed: beat (the beat clock), hits, low, onset, levels, history, historySpectrum, "
        "historyOnsets. A value is \"audio\" or \"\" (the mix), a stem key (or stem.<key>), or role.<role>. Feeds you do "
        "not name keep their value. Returns previous and applied. Checked: an unknown stem is refused with the valid "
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
}

} // namespace avgen::ai
