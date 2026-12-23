// ADR-3200 package E: sections with no window open, kept in the analysis cache (ADR-3071).

#include "music/song_job.hpp"

#include "analysis/structure.hpp"
#include "music/harmony.hpp"
#include "music/loudness.hpp"
#include "song/section_timeline.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <set>
#include <utility>

namespace avgen::music {

namespace {

constexpr const char* kCacheKind = "music-sections";

// Bump when the stored record's meaning changes in a way the key's fields cannot show (a field reinterpreted), or when
// `detectStructure`'s result changes for the same audio and config.
// 2: package G -- a track with no steady beat gets sections on a time grid, and the record says whether the beat was
//    steady (`foundWithoutBeat`, `steadyBeat`).
constexpr std::uint32_t kSectionsCacheVersion = 2;

// Limits on what a stored record may claim. A real song has dozens of sections and a few thousand beats; these are far
// above that and far below anything that would allocate a problem.
constexpr std::uint64_t kMaxSections = 4096;
constexpr std::uint64_t kMaxBeats = 1u << 21;
constexpr std::uint64_t kMaxLabelBytes = 4096;
constexpr std::uint64_t kMaxReasonBytes = 4096;

// Every field of the config is written below, one by one. If a field is added the size changes and this stops
// compiling until the key (and `keyConfig`) knows it: vector, three floats, a double, a float and an int, a bool and a
// double, with the alignment padding the compiler puts before each double.
static_assert(sizeof(analysis::StructureConfig) ==
                  sizeof(std::vector<int>) + 3 * 4 + 4 + 8 + 4 + 4 + 8 /*bool + padding*/ + 8 + sizeof(std::vector<double>),
              "StructureConfig changed: key the new field in keyConfig and serialise nothing else");
static_assert(std::is_same_v<decltype(analysis::StructureConfig::kernelBeats), std::vector<int>>);

// A section is written field by field (it has padding, so it is never written whole). Its size is pinned to what its
// fields add up to, with the padding the compiler puts after the one-byte enum at the start and at the end.
static_assert(sizeof(analysis::SongSection) ==
                  8 /*function + padding*/ + sizeof(std::string) + 2 * sizeof(double) + 3 * sizeof(float) +
                      2 * sizeof(int) + 2 * sizeof(float) + 4 /*origin + padding*/,
              "SongSection changed: write the new field in writeSection / readSection");

Hash128 sectionsKey(const Hash128& trackKey, const analysis::StructureConfig& c) {
    analysis::ByteWriter key;
    key.str(kCacheKind);
    key.pod(kSectionsCacheVersion);
    key.pod(trackKey.lo);
    key.pod(trackKey.hi);
    // Every field of StructureConfig.
    key.vec(c.kernelBeats);
    key.pod(c.chromaWeight);
    key.pod(c.timbreWeight);
    key.pod(c.energyWeight);
    key.pod(c.minSectionSeconds);
    key.pod(c.peakThresholdMad);
    key.pod(c.maxSections);
    key.pod(static_cast<std::uint8_t>(c.forceTimeGrid ? 1 : 0));
    key.pod(c.beatlessGridSeconds);
    // ADR-3204: written only when given, so the key of every config with none is what it was and the sections already in
    // a cache stay found.
    if (!c.boundaries.empty()) {
        key.str("boundaries");
        key.vec(c.boundaries);
    }
    return key.hash();
}

void writeSection(analysis::ByteWriter& w, const analysis::SongSection& s) {
    w.pod(static_cast<std::uint8_t>(s.function));
    w.str(s.label);
    w.pod(s.startSeconds);
    w.pod(s.endSeconds);
    w.pod(s.labelConfidence);
    w.pod(s.startConfidence);
    w.pod(s.endConfidence);
    w.pod(static_cast<std::int32_t>(s.repetitionGroup));
    w.pod(static_cast<std::int32_t>(s.occurrence));
    w.pod(s.energy);
    w.pod(s.density);
    w.pod(static_cast<std::uint8_t>(s.origin));
}

bool readSection(analysis::ByteReader& r, analysis::SongSection& s) {
    std::uint8_t function = 0;
    std::uint8_t origin = 0;
    std::int32_t group = 0;
    std::int32_t occurrence = 0;
    if (!r.pod(function) || function > static_cast<std::uint8_t>(analysis::SectionFunction::Other) ||
        !r.str(s.label) || s.label.size() > kMaxLabelBytes || !r.pod(s.startSeconds) || !r.pod(s.endSeconds) ||
        !r.pod(s.labelConfidence) || !r.pod(s.startConfidence) || !r.pod(s.endConfidence) || !r.pod(group) ||
        !r.pod(occurrence) || !r.pod(s.energy) || !r.pod(s.density) || !r.pod(origin) ||
        origin > static_cast<std::uint8_t>(analysis::SectionOrigin::Authored)) {
        return false;
    }
    s.function = static_cast<analysis::SectionFunction>(function);
    s.origin = static_cast<analysis::SectionOrigin>(origin);
    s.repetitionGroup = group;
    s.occurrence = occurrence;
    return true;
}

// The record: version, then whether a structure follows, the reason, and the structure.
std::string serialise(const SectionsResult& result) {
    analysis::ByteWriter w;
    w.pod(kSectionsCacheVersion);
    w.pod(static_cast<std::uint8_t>(result.structure.has_value() ? 1 : 0));
    w.str(result.reason);
    if (result.structure.has_value()) {
        const analysis::SongStructure& s = *result.structure;
        w.pod(static_cast<std::uint64_t>(s.sections.size()));
        for (const analysis::SongSection& section : s.sections) {
            writeSection(w, section);
        }
        w.pod(s.durationSeconds);
        w.pod(s.tempoBpm);
        w.pod(s.tempoConfidence);
        w.vec(s.beatTimes);
        w.vec(s.novelty);
        w.pod(static_cast<std::uint8_t>(s.foundWithoutBeat ? 1 : 0));
        w.pod(static_cast<std::uint8_t>(s.steadyBeat.steady ? 1 : 0));
        w.pod(s.steadyBeat.confidence);
        w.pod(s.steadyBeat.periodicity);
        w.pod(s.steadyBeat.consistency);
        w.pod(static_cast<std::uint64_t>(s.steadyBeat.windows));
        w.str(s.steadyBeat.basis);
    }
    return w.take();
}

std::optional<SectionsResult> deserialise(std::string_view bytes) {
    analysis::ByteReader r(bytes);
    std::uint32_t version = 0;
    std::uint8_t has = 0;
    SectionsResult out;
    if (!r.pod(version) || version != kSectionsCacheVersion || !r.pod(has) || has > 1 || !r.str(out.reason) ||
        out.reason.size() > kMaxReasonBytes) {
        return std::nullopt;
    }
    if (has == 1) {
        analysis::SongStructure s;
        std::uint64_t count = 0;
        // Each section takes well over one byte, so a count the rest of the record cannot hold is refused before
        // anything is reserved.
        if (!r.pod(count) || count > kMaxSections || count > bytes.size()) {
            return std::nullopt;
        }
        s.sections.resize(static_cast<std::size_t>(count));
        for (analysis::SongSection& section : s.sections) {
            if (!readSection(r, section)) {
                return std::nullopt;
            }
        }
        std::uint8_t without = 0;
        std::uint8_t steadyFlag = 0;
        std::uint64_t windows = 0;
        if (!r.pod(s.durationSeconds) || !r.pod(s.tempoBpm) || !r.pod(s.tempoConfidence) || !r.vec(s.beatTimes) ||
            s.beatTimes.size() > kMaxBeats || !r.vec(s.novelty) || s.novelty.size() > kMaxBeats || !r.pod(without) ||
            without > 1 || !r.pod(steadyFlag) || steadyFlag > 1 || !r.pod(s.steadyBeat.confidence) ||
            !r.pod(s.steadyBeat.periodicity) || !r.pod(s.steadyBeat.consistency) || !r.pod(windows) ||
            windows > kMaxBeats || !r.str(s.steadyBeat.basis) || s.steadyBeat.basis.size() > kMaxReasonBytes) {
            return std::nullopt;
        }
        s.foundWithoutBeat = without == 1;
        s.steadyBeat.steady = steadyFlag == 1;
        s.steadyBeat.windows = static_cast<std::size_t>(windows);
        out.structure = std::move(s);
    }
    if (!r.done()) {
        return std::nullopt;
    }
    out.fromCache = true;
    return out;
}

SectionsResult answer(std::string reason) {
    SectionsResult r;
    r.reason = std::move(reason);
    return r;
}

} // namespace

SectionsResult detectSections(std::shared_ptr<const analysis::AnalysisTrack> track, const Hash128& trackKey,
                              analysis::AnalysisCache& cache, const JobProgress& progress,
                              const analysis::StructureConfig& config) {
    if (track == nullptr || track->empty()) {
        return answer("there is no analysed audio to find sections in");
    }
    const bool useCache = trackKey != Hash128{};
    const Hash128 key = useCache ? sectionsKey(trackKey, config) : Hash128{};
    if (useCache) {
        if (auto stored = cache.read(kCacheKind, key)) {
            if (auto hit = deserialise(*stored)) {
                return std::move(*hit);
            }
        }
    }

    // Before and after the one call: `detectStructure` does not know how far through itself it is.
    const auto go = [&](double fraction, const char* phase) { return !progress || progress(fraction, phase); };
    const auto cancelled = [] {
        SectionsResult r;
        r.cancelled = true;
        return r;
    };
    if (!go(0.0, "finding the song's sections")) {
        return cancelled();
    }
    auto found = analysis::detectStructure(*track, config);
    if (!go(1.0, "sections found")) {
        return cancelled();
    }

    SectionsResult result;
    bool keep = false;
    if (found) {
        result.structure = std::move(*found);
        keep = true;
    } else {
        result.reason = found.error().message;
        // Too few beats is a fact about the song, so it is kept; any other refusal is not.
        keep = track->beats().beatTimes.size() < 8;
    }
    if (useCache && keep) {
        cache.write(kCacheKind, key, serialise(result));
    }
    return result;
}

std::optional<SectionsResult> cachedSections(const Hash128& trackKey, analysis::AnalysisCache& cache,
                                             const analysis::StructureConfig& config) {
    if (trackKey == Hash128{}) {
        return std::nullopt;
    }
    auto stored = cache.read(kCacheKind, sectionsKey(trackKey, config));
    if (!stored) {
        return std::nullopt;
    }
    return deserialise(*stored);
}

// ---- which sections a reader sees -----------------------------------------------------------------------------------

namespace {

SectionsForReader finish(std::vector<SectionInput> sections, std::string from) {
    std::stable_sort(sections.begin(), sections.end(),
                     [](const SectionInput& a, const SectionInput& b) { return a.start < b.start; });
    for (std::size_t i = 0; i < sections.size(); ++i) {
        sections[i].id = "s" + std::to_string(i + 1);
    }
    SectionsForReader out;
    out.sections = std::move(sections);
    out.from = std::move(from);
    return out;
}

void makeStated(SectionInput& s) {
    s.kind = ValueKind::Stated;
    s.confidence.reset();
    s.startConfidence.reset();
}

} // namespace

SectionsForReader sectionsFor(const seq::Sequence& sequence, const std::optional<SectionsResult>& found,
                              const std::optional<analysis::SongStructure>& stored) {
    std::vector<SectionInput> sections;
    if (!sequence.sectionTimeline.sections.empty()) {
        for (const song::Section& s : sequence.sectionTimeline.sections) {
            SectionInput in;
            in.label = s.label.empty() ? s.type : s.label;
            in.start = s.startSeconds;
            in.end = s.endSeconds;
            in.confidence = s.labelConfidence;
            in.startConfidence = s.startConfidence;
            in.group = s.repetitionGroup;
            in.occurrence = s.occurrence;
            // A person made it, or changed any field of it.
            if (s.authored || s.edited != song::SectionField::None) {
                makeStated(in);
            }
            sections.push_back(std::move(in));
        }
        return finish(std::move(sections), "sectionTimeline");
    }
    const auto fromStructure = [](const analysis::SongStructure& structure) {
        std::vector<SectionInput> out;
        for (const analysis::SongSection& s : structure.sections) {
            SectionInput in;
            in.label = s.label.empty() ? analysis::sectionFunctionName(s.function) : s.label;
            in.start = s.startSeconds;
            in.end = s.endSeconds;
            in.confidence = s.labelConfidence;
            in.startConfidence = s.startConfidence;
            in.group = s.repetitionGroup;
            in.occurrence = s.occurrence;
            if (s.origin != analysis::SectionOrigin::Detected) {
                makeStated(in);
            }
            out.push_back(std::move(in));
        }
        return out;
    };
    if (!sequence.structure.sections.empty()) {
        return finish(fromStructure(sequence.structure), "structure");
    }
    if (stored.has_value() && !stored->sections.empty()) {
        return finish(fromStructure(*stored), "stored");
    }
    if (found.has_value() && found->structure.has_value() && !found->structure->sections.empty()) {
        return finish(fromStructure(*found->structure), "analysis");
    }
    SectionsForReader none;
    none.from = "none";
    if (found.has_value() && !found->reason.empty()) {
        none.reason = found->reason;
    } else if (found.has_value()) {
        none.reason = "the song's analysis found no sections";
    } else {
        none.reason = "the project has no sections and none have been looked for in this song yet";
    }
    return none;
}

// ---- the key and the loudness -----------------------------------------------------------------------------------------

const char* partStateName(PartState state) {
    switch (state) {
    case PartState::Cached: return "cached";
    case PartState::Done: return "done";
    case PartState::Unavailable: return "unavailable";
    case PartState::Cancelled: return "cancelled";
    }
    return "unavailable";
}

namespace {

PartOutcome outcome(PartState state, std::string reason = {}) {
    PartOutcome o;
    o.state = state;
    o.reason = std::move(reason);
    return o;
}

// A part of a job reports 0..1 inside itself; false from the caller stops it.
bool go(const JobProgress& progress, double fraction, const std::string& phase) {
    return !progress || progress(fraction, phase);
}

} // namespace

HarmonyPlan planHarmony(const SongInput& song, const std::vector<std::pair<std::string, std::filesystem::path>>& stemFiles) {
    HarmonyPlan plan;
    const std::vector<std::string> heard = harmonicStemKeys(song);
    if (heard.empty()) {
        return plan;
    }
    std::string names = "stems: ";
    std::vector<std::pair<std::string, std::filesystem::path>> chosen;
    for (const std::string& key : heard) {
        const auto stem = std::find_if(song.stems.begin(), song.stems.end(), [&](const StemInput& s) { return s.key == key; });
        const auto file = std::find_if(stemFiles.begin(), stemFiles.end(), [&](const auto& f) { return f.first == key; });
        if (stem == song.stems.end() || file == stemFiles.end() || file->second.empty()) {
            continue;
        }
        if (stem->offsetSeconds != 0.0) {
            return plan; // not on the mix's time axis: hear the mix
        }
        names += (chosen.empty() ? "" : ", ") + key;
        chosen.push_back(*file);
    }
    if (chosen.empty()) {
        return plan;
    }
    plan.sourceKey = std::move(names);
    plan.stems = std::move(chosen);
    return plan;
}

std::optional<ChromaTrack> cachedKeyChroma(const HarmonyPlan& plan, const Hash128& trackKey, analysis::AnalysisCache& cache) {
    if (auto stored = cachedChroma(trackKey, plan.sourceKey, cache)) {
        return stored;
    }
    // The job falls back to the mix when a stem cannot be read, and keeps that under the mix's name.
    return plan.sourceKey == "mix" ? std::nullopt : cachedChroma(trackKey, "mix", cache);
}

PartOutcome findKeyPart(const HarmonyPlan& plan, const std::shared_ptr<const audio::AudioFile>& mix, const Hash128& trackKey,
                        analysis::AnalysisCache& cache, const JobProgress& progress) {
    if (cachedKeyChroma(plan, trackKey, cache)) {
        return outcome(PartState::Cached);
    }
    if (mix == nullptr && plan.stems.empty()) {
        return outcome(PartState::Unavailable,
                       "the song's audio is not loaded, so its key cannot be read; load the project's audio and run audio.analyze_song again");
    }
    const auto report = [&](double base, double span, double fraction, const char* what) {
        return go(progress, base + span * fraction, what);
    };
    ChromaTrack chroma;
    std::string heardFrom = "mix";
    bool fromStems = false;
    if (!plan.stems.empty()) {
        std::vector<ChromaTrack> parts;
        const double share = 1.0 / static_cast<double>(plan.stems.size());
        for (std::size_t i = 0; i < plan.stems.size(); ++i) {
            const double base = share * static_cast<double>(i);
            if (!report(base, share, 0.0, "listening to the parts for the key")) {
                return outcome(PartState::Cancelled);
            }
            auto file = audio::AudioFile::load(plan.stems[i].second);
            if (!file) {
                parts.clear(); // one part cannot be read: hear the mix instead, for all of them
                break;
            }
            bool stopped = false;
            ChromaTrack part = computeChroma(*file, {}, [&](double f) {
                stopped = !report(base, share, f, "listening to the parts for the key");
                return !stopped;
            });
            if (stopped) {
                return outcome(PartState::Cancelled);
            }
            parts.push_back(std::move(part));
        }
        if (!parts.empty()) {
            chroma = mergeChroma(parts, plan.sourceKey);
            heardFrom = plan.sourceKey;
            fromStems = true;
        }
    }
    if (!fromStems) {
        if (mix == nullptr) {
            return outcome(PartState::Unavailable,
                           "a part of the song could not be read and the mix is not loaded, so its key cannot be read; check the stem files");
        }
        bool stopped = false;
        chroma = computeChroma(*mix, {}, [&](double f) {
            stopped = !go(progress, f, "listening to the mix for the key");
            return !stopped;
        });
        if (stopped) {
            return outcome(PartState::Cancelled);
        }
    }
    if (!go(progress, 1.0, "key read")) {
        return outcome(PartState::Cancelled);
    }
    // An empty track (audio under about a third of a second) is kept as an answer: reading it again would say the same.
    storeChroma(trackKey, heardFrom, cache, chroma);
    return outcome(PartState::Done);
}

PartOutcome measureLoudnessPart(const std::shared_ptr<const audio::AudioFile>& mix, const Hash128& trackKey,
                                analysis::AnalysisCache& cache, const JobProgress& progress) {
    if (cachedLoudness(trackKey, cache)) {
        return outcome(PartState::Cached);
    }
    if (mix == nullptr) {
        return outcome(PartState::Unavailable,
                       "the song's audio is not loaded, so its loudness cannot be measured; load the project's audio and run audio.analyze_song again");
    }
    bool stopped = false;
    auto measured = measureLoudness(*mix, [&](double f) {
        stopped = !go(progress, f, "measuring loudness");
        return !stopped;
    });
    if (stopped) {
        return outcome(PartState::Cancelled);
    }
    if (!measured) {
        return outcome(PartState::Unavailable, measured.error().message);
    }
    storeLoudness(trackKey, cache, *measured);
    return outcome(PartState::Done);
}

// ---- the providers' step ----------------------------------------------------------------------------------------------

namespace {

constexpr std::uint32_t kProviderCacheVersion = 1;
constexpr const char* kBeatThisKind = "music-beat-this";
constexpr const char* kAppleKind = "music-apple";

template <typename T, typename Serialise, typename Deserialise>
ProviderAnswer<T> askProvider(const ProviderSlot<T>& slot, const char* kind, const Hash128& songHash,
                              const std::shared_ptr<const audio::AudioFile>& audio, analysis::AnalysisCache& cache,
                              const providers::RunControl& control, bool allowRun, Serialise serialise,
                              Deserialise deserialise) {
    ProviderAnswer<T> out;
    if (!slot.version) {
        out.outcome = providers::unavailable("it is not available in this build");
        out.unavailableHere = true;
        return out;
    }
    auto version = slot.version();
    if (!version) {
        out.outcome = std::unexpected(version.error());
        out.unavailableHere = true;
        return out;
    }
    out.version = std::move(*version);
    const bool useCache = songHash != Hash128{};
    const Hash128 key = providerCacheKey(kind, songHash, out.version);
    if (useCache) {
        if (auto stored = cache.read(kind, key)) {
            if (auto hit = deserialise(*stored)) {
                out.outcome = std::move(*hit);
                out.fromCache = true;
                return out;
            }
        }
    }
    if (!allowRun) {
        out.outcome = providers::unavailable(
            "no answer from it is kept for this song: it has not been asked, or it failed or timed out last time; "
            "run audio.analyze_song to ask it");
        return out;
    }
    if (audio == nullptr || !slot.run) {
        out.outcome = providers::unavailable("the song's audio is not loaded, so it could not be asked");
        return out;
    }
    if (control.cancelled()) {
        out.outcome = providers::cancelledOutcome();
        return out;
    }
    out.outcome = slot.run(*audio, control);
    // Only an answer is kept: a failure may be a busy machine, a timeout or a moved file, and the next run should try.
    if (out.outcome && useCache) {
        cache.write(kind, key, serialise(*out.outcome));
    }
    return out;
}

} // namespace

Hash128 providerCacheKey(std::string_view kind, const Hash128& songHash, std::string_view version) {
    analysis::ByteWriter key;
    key.str(kind);
    key.pod(kProviderCacheVersion);
    key.pod(songHash.lo);
    key.pod(songHash.hi);
    key.str(version);
    return key.hash();
}

ProviderAnswer<providers::beat_this::BeatThisResult>
askBeatThis(const ProviderSlot<providers::beat_this::BeatThisResult>& slot, const Hash128& songHash,
            const std::shared_ptr<const audio::AudioFile>& audio, analysis::AnalysisCache& cache,
            const providers::RunControl& control, bool allowRun) {
    return askProvider<providers::beat_this::BeatThisResult>(
        slot, kBeatThisKind, songHash, audio, cache, control, allowRun,
        [](const auto& r) { return serialiseBeatThis(r); }, [](std::string_view b) { return deserialiseBeatThis(b); });
}

ProviderAnswer<providers::apple::AppleAnalysis>
askApple(const ProviderSlot<providers::apple::AppleAnalysis>& slot, const Hash128& songHash,
         const std::shared_ptr<const audio::AudioFile>& audio, analysis::AnalysisCache& cache,
         const providers::RunControl& control, bool allowRun) {
    return askProvider<providers::apple::AppleAnalysis>(
        slot, kAppleKind, songHash, audio, cache, control, allowRun,
        [](const auto& r) { return serialiseApple(r); }, [](std::string_view b) { return deserialiseApple(b); });
}

std::optional<StoredKey> engineKeyAnswer(const KeyEstimate& whole, const std::string& engineVersion, double durationSeconds,
                                         std::string& why) {
    if (!whole.key) {
        why = whole.verdict.empty() ? "the engine found no clear key" : "the engine found " + whole.verdict;
        return std::nullopt;
    }
    StoredKey k;
    std::string basis = "the pitches heard, correlated with a scale template";
    for (const std::string& b : whole.provenance.basis) {
        basis += "; " + b;
    }
    k.from = {kSourceEngine, engineVersion, round4(std::clamp<double>(whole.provenance.confidence.value_or(0.0f), 0.0, 1.0)),
              basis.substr(0, kMaxStoredText)};
    k.ranges.push_back({0.0, round4(durationSeconds), whole.key->tonic, whole.key->minor});
    for (const KeyAlternative& a : whole.alternatives) {
        if (k.alternatives.size() < kMaxStoredAlternatives) {
            k.alternatives.push_back({a.key.tonic, a.key.minor, a.relation});
        }
    }
    return k;
}

Gathered gatherFromCache(const SongAnalysisContext& context, const SongProviders& providers, analysis::AnalysisCache& cache) {
    Gathered out;
    ChooseInputs& in = out.inputs;
    in.song = context.songHash.hex();
    in.durationSeconds = context.durationSeconds;
    in.engine.version = context.engineVersion;
    if (context.track != nullptr) {
        in.engine.beats = context.track->beats();
    }
    const bool cacheOn = context.trackKey != Hash128{};
    SectionsResult found;
    if (cacheOn) {
        if (auto stored = cachedSections(context.trackKey, cache)) {
            out.sectionsFound = true;
            found = std::move(*stored);
        }
    }
    in.engine.sections = found.structure && !found.structure->sections.empty() ? found.structure : std::nullopt;
    in.engine.sectionsReason = found.structure ? std::string{} : found.reason;
    if (out.sectionsFound && !in.engine.sections && in.engine.sectionsReason.empty()) {
        in.engine.sectionsReason = "the engine found no sections in this song";
    }

    const providers::RunControl none;
    const std::shared_ptr<const audio::AudioFile> noAudio;
    auto beat = askBeatThis(providers.beatThis, context.songHash, noAudio, cache, none, false);
    out.beatThisSettled = beat.fromCache || beat.unavailableHere;
    in.beatThis = std::move(beat.outcome);
    in.beatThisVersion = std::move(beat.version);
    auto apple = askApple(providers.apple, context.songHash, noAudio, cache, none, false);
    out.appleSettled = apple.fromCache || apple.unavailableHere;
    in.apple = std::move(apple.outcome);
    in.appleVersion = std::move(apple.version);

    if (in.apple && *in.apple && cacheOn) {
        const std::vector<double> starts = appleSectionStarts(**in.apple, context.durationSeconds);
        if (!starts.empty()) {
            analysis::StructureConfig config;
            config.boundaries = starts;
            out.sectionsOverAppleSettled = false;
            if (auto over = cachedSections(context.trackKey, cache, config)) {
                out.sectionsOverAppleSettled = true;
                if (over->structure && !over->structure->sections.empty()) {
                    in.sectionsOverApple = std::move(over->structure);
                } else {
                    in.sectionsOverAppleReason = over->reason;
                }
            }
        }
    }

    if (cacheOn) {
        if (auto chroma = cachedKeyChroma(context.harmony, context.trackKey, cache)) {
            SongInput song;
            song.durationSeconds = context.durationSeconds;
            const SongKeys keys = findKeys(song, *chroma);
            in.engine.key = engineKeyAnswer(keys.whole, context.engineVersion, context.durationSeconds, in.engine.keyReason);
        } else {
            in.engine.keyReason = "the key has not been worked out for this song";
        }
    }
    return out;
}

} // namespace avgen::music
