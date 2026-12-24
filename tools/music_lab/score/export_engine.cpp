// avgen_music_export: what AV Gen's own analysis says about a song, written in the music lab's estimate format
// (tools/music_lab/FORMAT.md, method "engine") so the lab's scorer can set it beside a song's truth.
//
//   avgen_music_export SONG_DIR --out FILE [--input mix|stem:<key>] [--method-version TEXT] [--stems]
//
// It runs exactly what the engine runs with default settings and nothing more: `AnalysisTrack::analyze` on the
// mix, `detectStructure` on that track, `music::findEvents`, `music::findKeys` over a chroma pass and
// `music::measureLoudness`, and `StemTrack::analyzeFile` for a stem. With `--stems` every stem named in truth.json is
// analysed too: events then include each part's entrances and exits, `activity` is written, and the chroma is taken
// from the stems that are not drums when their roles are known. Chords and stem relationships are not given and are
// written under `unavailable` with the reason. The beats-per-bar is assumed 4 today (`Meter` default) and is written as
// such. `steadyBeat` is the engine's judgement of whether the music has a steady beat; it advises and never removes the
// beats, tempo or bar lines, which are always written.
//
// SONG_DIR/truth.json is read only to find the audio file names (`audio.mix`, `audio.stems`); no annotation is used.
// Peak memory is this process's peak resident set, so run one song per process. Links only the core.

#include "analysis/analysis_track.hpp"
#include "analysis/meter.hpp"
#include "analysis/stem_analysis.hpp"
#include "analysis/structure.hpp"
#include "audio/audio_file.hpp"
#include "music/events.hpp"
#include "music/harmony.hpp"
#include "music/loudness.hpp"
#include "music/overview.hpp"

#include <nlohmann/json.hpp>

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;

namespace {

double peakMemoryMb() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0); // bytes on macOS
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0; // kilobytes elsewhere
#endif
}

double median(std::vector<double> v) {
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// Tempo segments from the spacing of the tracked beats: the local tempo at each beat (median of the eight intervals
// round it, the engine's own `localBpmAt`), grouped while it stays within 4 % of the segment so far for the next four
// beats too, and a segment of fewer than eight beats is joined to the one before it.
json tempoSegments(const std::vector<double>& beats, float confidence) {
    json out = json::array();
    if (beats.size() < 4) {
        return out;
    }
    std::vector<double> bpm(beats.size());
    for (std::size_t i = 0; i < beats.size(); ++i) {
        bpm[i] = analysis::localBpmAt(beats, beats[i]);
    }
    struct Seg {
        std::size_t first, last;
    };
    std::vector<Seg> segs;
    std::size_t first = 0;
    std::vector<double> cur{bpm[0]};
    const auto off = [](double v, double ref) { return std::fabs(v - ref) > 0.04 * ref; };
    for (std::size_t i = 1; i < beats.size(); ++i) {
        const double ref = median(cur);
        bool brk = off(bpm[i], ref);
        for (std::size_t k = 1; brk && k <= 4 && i + k < beats.size(); ++k) {
            brk = off(bpm[i + k], ref);
        }
        if (brk && i - first >= 8) {
            segs.push_back({first, i - 1});
            first = i;
            cur.clear();
        }
        cur.push_back(bpm[i]);
    }
    segs.push_back({first, beats.size() - 1});
    for (const Seg& s : segs) {
        const std::vector<double> part(bpm.begin() + static_cast<std::ptrdiff_t>(s.first),
                                       bpm.begin() + static_cast<std::ptrdiff_t>(s.last) + 1);
        const double m = median(part);
        out.push_back({{"start", beats[s.first]}, {"end", beats[s.last]}, {"bpm", m}, {"bpmEnd", m},
                       {"confidence", confidence}});
    }
    return out;
}

void unavailable(json& est, const char* what, const std::string& reason) {
    est["unavailable"].push_back({{"what", what}, {"reason", reason}});
}

void todayNotGiven(json& est) {
    unavailable(est, "keys", "the engine reads a key from the mix only; a single stem is not asked");
    unavailable(est, "events", "events are read from the mix (and its stems together), not from one stem");
    unavailable(est, "chords", "today's engine does not detect chords");
    unavailable(est, "activity", "activity spans are given only with the stems heard together (--stems)");
    unavailable(est, "relations", "stem relationships are not part of this export");
}

const char* kNotes[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

json keyJson(const music::KeyEstimate& e) {
    json j = {{"start", e.span.start}, {"end", e.span.end}, {"verdict", e.verdict}};
    if (e.key) {
        j["tonic"] = kNotes[e.key->tonic];
        j["mode"] = e.key->minor ? "minor" : "major";
        j["correlation"] = e.key->correlation;
    }
    if (e.provenance.confidence) {
        j["confidence"] = *e.provenance.confidence;
    }
    json alts = json::array();
    for (const auto& a : e.alternatives) {
        alts.push_back({{"name", a.key.name()}, {"relation", a.relation}, {"correlation", a.key.correlation}});
    }
    j["alternatives"] = alts;
    return j;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: avgen_music_export SONG_DIR --out FILE [--input mix|stem:<key>] "
                             "[--method-version TEXT] [--stems]\n");
        return 2;
    }
    const std::filesystem::path dir = argv[1];
    std::string outPath, input = "mix", version = "unversioned";
    bool withStems = false;
    music::EventsConfig eventsConfig;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--events-scale" && i + 1 < argc) {
            // NAME=FACTOR: the sensitivity sweep of the events thresholds (see docs: ADR-3202).
            const std::string spec = argv[++i];
            const auto eq = spec.find('=');
            const std::string name = spec.substr(0, eq);
            const double f = eq == std::string::npos ? 1.0 : std::stod(spec.substr(eq + 1));
            auto& c = eventsConfig;
            if (name == "levelRise") c.levelRiseDbPerS *= f;
            else if (name == "brightnessRise") c.brightnessRisePerS *= f;
            else if (name == "onsetRise") { c.onsetRiseRelative *= f; c.onsetRiseMinPerS *= f; }
            else if (name == "bassFall") c.bassFallDbPerS *= f;
            else if (name == "riserStem") c.riserStemDbPerS *= f;
            else if (name == "minBuildBars") c.minBuildBars *= f;
            else if (name == "minBuildRise") c.minBuildRiseDb *= f;
            else if (name == "maxBuildStepShare") c.maxBuildStepShare *= f;
            else if (name == "breakBass") c.breakBassDb *= f;
            else if (name == "breakLevel") c.breakLevelDb *= f;
            else if (name == "dropBassStep") c.dropBassStepDb *= f;
            else if (name == "dropLevelStep") c.dropLevelStepDb *= f;
            else if (name == "dropSustain") c.dropSustainBars *= f;
            else { std::fprintf(stderr, "unknown events threshold '%s'\n", name.c_str()); return 2; }
        } else if (a == "--stems") {
            withStems = true;
        } else if (a == "--out" && i + 1 < argc) {
            outPath = argv[++i];
        } else if (a == "--input" && i + 1 < argc) {
            input = argv[++i];
        } else if (a == "--method-version" && i + 1 < argc) {
            version = argv[++i];
        } else {
            std::fprintf(stderr, "unknown argument '%s'\n", a.c_str());
            return 2;
        }
    }
    if (outPath.empty() || (input != "mix" && input.rfind("stem:", 0) != 0)) {
        std::fprintf(stderr, "need --out FILE and --input mix or stem:<key>\n");
        return 2;
    }

    json est = {{"format", "avgen-music-lab-estimate"}, {"version", 1}, {"method", "engine"},
                {"methodVersion", version}, {"input", input}, {"unavailable", json::array()}};
    const auto write = [&](int code) {
        std::ofstream(outPath) << est.dump(1) << "\n";
        return code;
    };
    const auto failAll = [&](const std::string& reason) {
        for (const char* w : {"tempo", "meter", "beats", "downbeats", "sections", "onsets"}) {
            unavailable(est, w, reason);
        }
        todayNotGiven(est);
        std::fprintf(stderr, "%s\n", reason.c_str());
        return write(1);
    };

    // Which file: only the audio names are read from truth.json.
    std::string audioRel;
    est["id"] = dir.filename().string();
    try {
        std::ifstream in(dir / "truth.json");
        json truth = json::parse(in);
        est["id"] = truth.value("id", est["id"].get<std::string>());
        if (input == "mix") {
            audioRel = truth.at("audio").at("mix").get<std::string>();
        } else {
            audioRel = truth.at("audio").at("stems").at(input.substr(5)).at("file").get<std::string>();
        }
    } catch (const std::exception& e) {
        return failAll(std::string("cannot find the audio file named in truth.json: ") + e.what());
    }
    const std::filesystem::path audioPath = dir / audioRel;

    const auto t0 = std::chrono::steady_clock::now();
    const auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

    if (input == "mix") {
        auto file = audio::AudioFile::load(audioPath);
        if (!file) {
            return failAll("cannot read the audio: " + file.error().message);
        }
        const double loadSeconds = since();
        (void)loadSeconds;
        auto track = std::make_shared<const analysis::AnalysisTrack>(
            analysis::AnalysisTrack::analyze(*file, analysis::AnalyzerConfig{}));
        const auto& beats = track->beats().beatTimes;
        const analysis::MeterEstimate& me = track->meterEstimate();
        est["durationSeconds"] = file->durationSeconds();

        // Whether there is a steady beat at all (package G): reported, never used to withhold the tracker's beats.
        auto found = analysis::detectStructure(*track);
        const analysis::SteadyBeat steady = found ? found->steadyBeat : analysis::judgeSteadyBeat(*track);
        est["steadyBeat"] = {{"steady", steady.steady}, {"confidence", steady.confidence}, {"periodicity", steady.periodicity},
                             {"consistency", steady.consistency}, {"windows", steady.windows}, {"basis", steady.basis}};

        est["beatsConfidence"] = track->beats().confidence;
        est["meterAssumed"] = true;
        json notes = json::array({"beats per bar is assumed 4 by the engine today, not estimated; only which beat is "
                                  "beat 1 is estimated",
                                  "onsets are the analyzer's per-hop onset flags stamped at the hop's window centre, "
                                  "not corrected for the analysis delay"});
        analysis::Meter meter;
        meter.downbeat = me.downbeat;
        if (me.phraseBars > 0) {
            meter.phraseBars = me.phraseBars;
        }
        // The beats are always written: the steady-beat judgement advises and never removes them.
        est["beats"] = beats;
        est["tempo"] = tempoSegments(beats, track->beats().confidence);
        // Bar lines the engine draws with nothing pinned: the estimated downbeat, then every beatsPerBar-th beat.
        est["downbeats"] = meter.barTimes(beats);
        est["downbeatsConfidence"] = me.downbeatConfidence;
        est["meter"] = json::array({{{"start", 0}, {"beatsPerBar", meter.beatsPerBar}, {"beatUnit", 4}}});
        if (beats.size() < 4) {
            unavailable(est, "tempo", "fewer than four beats tracked");
        }
        if (!steady.steady) {
            notes.push_back("the engine judges there is no steady beat (the tracker drew " + std::to_string(beats.size()) +
                            " beats at confidence " + std::to_string(track->beats().confidence) + "); the beats are still given");
        }
        est["notes"] = notes;

        std::vector<double> onsets;
        for (const auto& f : track->frames()) {
            if (f.onset) {
                onsets.push_back(f.timeSeconds);
            }
        }
        est["onsets"] = {{"mix", onsets}};

        std::vector<music::SectionInput> sectionInputs;
        if (found) {
            json secs = json::array();
            int own = 0;
            for (const auto& s : found->sections) {
                // -1 means "grouped with nothing": give it a group of its own so it is not scored as one big group.
                const std::string group = s.repetitionGroup >= 0 ? std::to_string(s.repetitionGroup)
                                                                 : "u" + std::to_string(own++);
                secs.push_back({{"start", s.startSeconds}, {"end", s.endSeconds},
                                {"label", analysis::sectionFunctionName(s.function)}, {"group", group},
                                {"occurrence", s.occurrence}, {"confidence", s.startConfidence},
                                {"labelConfidence", s.labelConfidence}});
                music::SectionInput in;
                in.id = "s" + std::to_string(sectionInputs.size() + 1);
                in.start = s.startSeconds;
                in.end = s.endSeconds;
                sectionInputs.push_back(in);
            }
            est["sections"] = secs;
            est["sectionsFoundWithoutBeat"] = found->foundWithoutBeat;
        } else {
            unavailable(est, "sections", found.error().message);
        }

        // The song as the music layer reads it.
        music::SongInput song;
        song.mix = track;
        song.durationSeconds = file->durationSeconds();
        song.grid.beats = track->beats();
        song.grid.meter = me;
        song.meter = meter;
        song.sections = sectionInputs;
        std::vector<std::pair<std::string, std::filesystem::path>> stemFiles;
        if (withStems) {
            try {
                std::ifstream in(dir / "truth.json");
                json truth = json::parse(in);
                for (const auto& [key, info] : truth.at("audio").at("stems").items()) {
                    music::StemInput stem;
                    stem.key = key;
                    stem.label = info.value("label", key);
                    stem.role = audio::sourceRoleFromName(info.value("role", "other")).value_or(audio::SourceRole::Other);
                    const std::filesystem::path stemPath = dir / info.at("file").get<std::string>();
                    audio::StemFileFacts facts;
                    auto t = analysis::StemTrack::analyzeFile(stemPath, analysis::StemAnalysisConfig{}, facts);
                    if (t) {
                        stem.track = std::make_shared<const analysis::StemTrack>(std::move(*t));
                    }
                    stemFiles.emplace_back(key, stemPath);
                    song.stems.push_back(std::move(stem));
                }
            } catch (const std::exception& e) {
                unavailable(est, "activity", std::string("the stems could not be read: ") + e.what());
            }
        }
        est["stemsHeard"] = !song.stems.empty();
        est["input"] = song.stems.empty() ? "mix" : "mix+stems";

        // Events (entrances and exits need the stems).
        const music::EventsResult ev = music::findEvents(song, eventsConfig);
        json events = json::array();
        for (const auto& e : ev.events) {
            json j = {{"type", music::eventTypeName(e.type)}, {"start", e.span.start}, {"end", e.span.end},
                      {"stems", e.stems}, {"basis", e.provenance.basis}};
            if (e.provenance.confidence) {
                j["confidence"] = *e.provenance.confidence;
            }
            events.push_back(std::move(j));
        }
        est["events"] = events;
        est["eventsBarSeconds"] = ev.barSeconds;
        est["eventsBarsFromBeatGrid"] = ev.barsFromBeatGrid;
        if (!song.stems.empty()) {
            json act = json::object();
            for (const auto& stem : song.stems) {
                json spans = json::array();
                for (const auto& sp : music::activitySpans(stem)) {
                    spans.push_back({sp.start, sp.end});
                }
                act[stem.key] = spans;
            }
            est["activity"] = act;
        } else {
            unavailable(est, "activity", "activity spans are given only with the stems heard together (--stems)");
        }

        // The key: from the decoded mix, or from the stems that are not drums when their roles are known.
        {
            music::ChromaTrack chroma;
            const auto heard = music::harmonicStemKeys(song);
            if (!heard.empty()) {
                std::vector<music::ChromaTrack> parts;
                std::string names = "stems: ";
                for (const auto& key : heard) {
                    for (const auto& [k, path] : stemFiles) {
                        if (k != key) {
                            continue;
                        }
                        auto stemFile = audio::AudioFile::load(path);
                        if (stemFile) {
                            parts.push_back(music::computeChroma(*stemFile));
                            names += (names.size() > 7 ? ", " : "") + key;
                        }
                    }
                }
                chroma = music::mergeChroma(parts, names);
            }
            if (chroma.frames.empty()) {
                chroma = music::computeChroma(*file);
            }
            const music::SongKeys keys = music::findKeys(song, chroma);
            est["keys"] = json::array();
            if (keys.whole.key) {
                est["keys"].push_back(keyJson(keys.whole));
            }
            est["keyVerdict"] = keys.whole.verdict;
            est["keyHeard"] = chroma.source;
            est["tuningCents"] = chroma.tuningCents;
            json sk = json::array();
            for (const auto& s : keys.sections) {
                json j = keyJson(s.key);
                j["section"] = s.sectionId;
                sk.push_back(std::move(j));
            }
            est["sectionKeys"] = sk;
        }

        // Loudness.
        {
            auto l = music::measureLoudness(*file);
            if (l) {
                json j = {{"durationSeconds", l->durationSeconds}};
                if (l->integratedLufs) j["integratedLufs"] = *l->integratedLufs;
                if (l->shortTermMaxLufs) j["shortTermMaxLufs"] = *l->shortTermMaxLufs;
                if (l->rangeLu) j["rangeLu"] = *l->rangeLu;
                if (l->truePeakDbtp) j["truePeakDbtp"] = *l->truePeakDbtp;
                est["loudness"] = j;
            } else {
                unavailable(est, "loudness", l.error().message);
            }
        }
        unavailable(est, "chords", "today's engine does not detect chords");
        unavailable(est, "relations", "stem relationships are not part of this export");
    } else {
        const std::string key = input.substr(5);
        audio::StemFileFacts facts;
        auto stem = analysis::StemTrack::analyzeFile(audioPath, analysis::StemAnalysisConfig{}, facts);
        if (!stem) {
            return failAll("cannot read the audio: " + stem.error().message);
        }
        std::vector<double> onsets;
        for (const auto& f : stem->frames()) {
            if (f.onset) {
                onsets.push_back(f.timeSeconds);
            }
        }
        est["durationSeconds"] = stem->durationSeconds();
        est["onsets"] = json::object();
        est["onsets"][key] = onsets;
        const std::string why = "the engine tracks beats, meter and structure on the mix only (a stem drives the beat "
                                "clock only through feeds.beat)";
        for (const char* w : {"tempo", "meter", "beats", "downbeats", "sections"}) {
            unavailable(est, w, why);
        }
        todayNotGiven(est);
    }

    est["cost"] = {{"seconds", since()}, {"peakMemoryMb", peakMemoryMb()}, {"cached", false}};
    return write(0);
}
