// avgen_music_export: what AV Gen's own analysis says about a song, written in the music lab's estimate format
// (tools/music_lab/FORMAT.md, method "engine") so the lab's scorer can set it beside a song's truth.
//
//   avgen_music_export SONG_DIR --out FILE [--input mix|stem:<key>] [--method-version TEXT]
//
// It runs exactly what the engine runs with default settings and nothing more: `AnalysisTrack::analyze` on the
// mix, `detectStructure` on that track, and `StemTrack::analyzeFile` for a stem. It adds no detection: the key,
// events, chords, stem activity and stem relationships are not given by today's engine and are written under
// `unavailable` with the reason. The beats-per-bar is assumed 4 today (`Meter` default) and is written as such.
//
// SONG_DIR/truth.json is read only to find the audio file names (`audio.mix`, `audio.stems`); no annotation is used.
// Peak memory is this process's peak resident set, so run one song per process. Links only the core.

#include "analysis/analysis_track.hpp"
#include "analysis/meter.hpp"
#include "analysis/stem_analysis.hpp"
#include "analysis/structure.hpp"
#include "audio/audio_file.hpp"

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
    unavailable(est, "keys", "today's engine does not detect a key");
    unavailable(est, "events", "today's engine does not detect builds, drops, breaks or entrances as events");
    unavailable(est, "chords", "today's engine does not detect chords");
    unavailable(est, "activity", "today's engine gives no stem activity spans, only per-hop levels");
    unavailable(est, "relations", "today's engine has no stem-relationship analysis");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: avgen_music_export SONG_DIR --out FILE [--input mix|stem:<key>] "
                             "[--method-version TEXT]\n");
        return 2;
    }
    const std::filesystem::path dir = argv[1];
    std::string outPath, input = "mix", version = "unversioned";
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) {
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
        const auto track = analysis::AnalysisTrack::analyze(*file, analysis::AnalyzerConfig{});
        const auto& beats = track.beats().beatTimes;
        const analysis::MeterEstimate& me = track.meterEstimate();
        est["durationSeconds"] = file->durationSeconds();

        est["beats"] = beats;
        est["beatsConfidence"] = track.beats().confidence;
        est["tempo"] = tempoSegments(beats, track.beats().confidence);
        // Bar lines the engine draws with nothing pinned: the estimated downbeat, then every beatsPerBar-th beat.
        analysis::Meter meter;
        meter.downbeat = me.downbeat;
        if (me.phraseBars > 0) {
            meter.phraseBars = me.phraseBars;
        }
        est["downbeats"] = meter.barTimes(beats);
        est["downbeatsConfidence"] = me.downbeatConfidence;
        est["meter"] = json::array({{{"start", 0}, {"beatsPerBar", meter.beatsPerBar}, {"beatUnit", 4}}});
        est["meterAssumed"] = true;
        est["notes"] = json::array({"beats per bar is assumed 4 by the engine today, not estimated; only which beat is "
                                    "beat 1 is estimated",
                                    "onsets are the analyzer's per-hop onset flags stamped at the hop's window centre, "
                                    "not corrected for the analysis delay"});

        std::vector<double> onsets;
        for (const auto& f : track.frames()) {
            if (f.onset) {
                onsets.push_back(f.timeSeconds);
            }
        }
        est["onsets"] = {{"mix", onsets}};

        auto found = analysis::detectStructure(track);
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
            }
            est["sections"] = secs;
        } else {
            unavailable(est, "sections", found.error().message);
        }
        if (beats.size() < 4) {
            unavailable(est, "tempo", "fewer than four beats tracked");
        }
        todayNotGiven(est);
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
