// ADR-3200 package F: the agent tools that let an AI see a whole song.
//
// What these tests hold to: each tool answers on a small generated song (a mix and three stems, A B A at 120 BPM)
// through the real path (the registry, a Session, the Studio history sink); a bad argument is refused with what would
// have worked; the reads never start a job and the section job never runs in a show; set_feeds and apply_sections are
// ONE undoable step that puts the project back exactly; a person's edited section survives apply_sections; and the
// tools cannot change a single signal the engine publishes.
//
// Every song is generated here. The analysis cache is the test process's own (tests/support/per_process_tmpdir.cpp),
// and a test that needs a song nobody has analysed uses a variant number no other test uses.

#include "ai/music_tools.hpp"
#include "ai/tool_api.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "music/song_job.hpp"
#include "song/section_timeline.hpp"
#include "support/temp_dir.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;

// ---- a small song ---------------------------------------------------------------------------------------------------

struct Material {
    std::vector<float> partials;
    float level;
    float brightness;
};

// One section of music: a chord plus a click on every beat (the beat tracker needs the click). `shift` moves every
// partial so a variant is a different file with a different cache key.
void appendMix(std::vector<float>& out, const Material& m, double seconds, double bpm, float shift) {
    const auto samples = static_cast<std::size_t>(seconds * kRate);
    const auto beatSamples = static_cast<std::size_t>(60.0 / bpm * kRate);
    const std::size_t start = out.size();
    for (std::size_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / kRate;
        float value = 0.0f;
        for (std::size_t p = 0; p < m.partials.size(); ++p) {
            const float amp = p + 1 == m.partials.size() ? m.level * m.brightness : m.level;
            value += amp * static_cast<float>(std::sin(2.0 * std::numbers::pi * (m.partials[p] + shift) * t));
        }
        const std::size_t since = (start + i) % beatSamples;
        if (since < beatSamples / 8) {
            const float decay = 1.0f - static_cast<float>(since) / static_cast<float>(beatSamples / 8);
            value += 0.5f * decay * decay * static_cast<float>(std::sin(2.0 * std::numbers::pi * 2000.0 * t));
        }
        out.push_back(std::tanh(value * 0.6f));
    }
}

void burst(std::vector<float>& m, double t, double hz, float amp, double decay) {
    const auto first = static_cast<std::size_t>(t * kRate);
    const auto count = static_cast<std::size_t>(0.12 * kRate);
    if (m.size() < first + count) {
        m.resize(first + count, 0.0f);
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(i) / kRate;
        m[first + i] += amp * static_cast<float>(std::exp(-x * decay) * std::sin(2.0 * std::numbers::pi * hz * x));
    }
}

void writeWav(const fs::path& path, std::vector<float> mono, std::size_t frames) {
    mono.resize(frames, 0.0f);
    auto file = audio::AudioFile::fromInterleaved(std::move(mono), 1, kRate);
    REQUIRE(file.writeWav(path).has_value());
}

struct SongFiles {
    fs::path dir;
    fs::path mix;
    fs::path drums;
    fs::path bass;
    fs::path lead;
    fs::path broken; // not audio
};

// 16 s A, 16 s B (louder, brighter, the lead comes in), 16 s A. The drums play all the way through with extra hits in
// B; the bass plays throughout; the lead plays only in B.
const SongFiles& song(int variant) {
    static std::map<int, SongFiles> made;
    if (const auto it = made.find(variant); it != made.end()) {
        return it->second;
    }
    SongFiles f;
    f.dir = testsupport::processTempDir() / ("music-tools-song-" + std::to_string(variant));
    fs::create_directories(f.dir);
    f.mix = f.dir / "mix.wav";
    f.drums = f.dir / "drums.wav";
    f.bass = f.dir / "bass.wav";
    f.lead = f.dir / "lead.wav";
    f.broken = f.dir / "broken.wav";
    const float shift = static_cast<float>(variant) * 1.7f;
    const Material a{{220.0f, 277.2f, 329.6f, 1760.0f}, 0.30f, 0.15f};
    const Material b{{293.7f, 370.0f, 440.0f, 1760.0f}, 0.55f, 0.85f};
    std::vector<float> mix;
    appendMix(mix, a, 16.0, 120.0, shift);
    appendMix(mix, b, 16.0, 120.0, shift);
    appendMix(mix, a, 16.0, 120.0, shift);
    const std::size_t frames = mix.size();
    writeWav(f.mix, std::move(mix), frames);

    std::vector<float> drums;
    std::vector<float> bass;
    std::vector<float> lead;
    for (int beat = 0; beat < 96; ++beat) {
        const double t = beat * 0.5;
        const bool inB = t >= 16.0 && t < 32.0;
        burst(drums, t, 2000.0, 0.5f, 90.0);
        if (inB) {
            burst(drums, t + 0.25, 4500.0, 0.3f, 120.0);
            burst(lead, t, 440.0 + shift, 0.4f, 6.0);
        }
        burst(bass, t, 55.0, inB ? 0.6f : 0.35f, 5.0);
    }
    writeWav(f.drums, std::move(drums), frames);
    writeWav(f.bass, std::move(bass), frames);
    writeWav(f.lead, std::move(lead), frames);
    std::ofstream(f.broken) << "this is not audio";
    return made.emplace(variant, std::move(f)).first->second;
}

fs::path writeProject(const SongFiles& s, const std::string& name, bool withAudio, bool withStems, bool withBroken) {
    const fs::path dir = s.dir / name;
    fs::create_directories(dir);
    json assets = {{"scene", {{"kind", "orb"}}}};
    if (withAudio) {
        assets["audio"] = s.mix.string();
    }
    if (withStems) {
        assets["stems"] = json::array({{{"key", "drums"}, {"label", "Drums"}, {"file", s.drums.string()}, {"role", "drums"}},
                                       {{"key", "bass"}, {"label", "Bass"}, {"file", s.bass.string()}, {"role", "bass"}},
                                       {{"key", "lead"}, {"label", "Lead"}, {"file", s.lead.string()}, {"role", "synth"}}});
        if (withBroken) {
            assets["stems"].push_back({{"key", "broken"}, {"label", "Broken"}, {"file", s.broken.string()}});
        }
    }
    json p = {{"format", "avgen-project"},
              {"version", 4},
              {"assets", assets},
              {"parameters", json::object()},
              {"routes", json::array()}};
    std::ofstream(dir / "project.json") << p.dump(1);
    return dir / "project.json";
}

// ---- a session with the Studio history sink, as a Studio call has -------------------------------------------------

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    bool show = false;

    explicit Rig(int variant, const std::string& name = "p", bool withAudio = true, bool withStems = true,
                 bool withBroken = false, api::ClientKind kind = api::ClientKind::Test, bool live = false) {
        REQUIRE(engine.loadProject(writeProject(song(variant), name, withAudio, withStems, withBroken)).has_value());
        if (live) {
            host.setShowPredicate([this] { return show; }, [] { return std::optional<double>(5.0); });
        }
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.policy = live ? api::HostPolicy::Live : api::HostPolicy::Authoring;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        if (s) {
            (void)s->setTransactionSink(nullptr);
        }
        s.reset();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args = json::object()) { return s->call(tool, args); }
    api::CallResult ok(const std::string& tool, const json& args = json::object()) {
        auto r = call(tool, args);
        INFO(tool << " " << args.dump().substr(0, 600));
        if (r.error) {
            UNSCOPED_INFO(ai::toolErrorCodeName(r.error->code) << ": " << r.error->message);
        }
        REQUIRE(r.success);
        const ai::Tool* t = s->tools().find(tool);
        REQUIRE(t != nullptr);
        const auto problem = ai::validateAgainstSchema(t->definition.outputSchema, r.result, tool);
        INFO((problem ? problem->message : std::string{}) << "\n" << r.result.dump(1).substr(0, 1500));
        CHECK_FALSE(problem.has_value());
        return r;
    }
    ai::ToolErrorCode refused(const std::string& tool, const json& args, std::string* message = nullptr) {
        auto r = call(tool, args);
        INFO(tool << " " << args.dump().substr(0, 600));
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error.has_value());
        if (message != nullptr) {
            *message = r.error->message + " | " + r.error->recovery;
        }
        return r.error->code;
    }
    // Starts the section job (or reads the cached answer) and waits for it.
    json analyse() {
        const auto r = ok("audio.analyze_song");
        if (r.job.has_value()) {
            const auto done = s->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 120000}});
            REQUIRE(done.success);
            REQUIRE(done.result.at("state") == "succeeded");
            return done.result;
        }
        return r.result;
    }
    [[nodiscard]] std::size_t jobCount() const { return s->jobs().list().size(); }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
    bool redo() { return edits.execute(app::EditAction::Redo, engine); }
};

bool mentions(const json& unavailable, const std::string& what) {
    for (const json& u : unavailable) {
        if (u.at("what").get<std::string>().find(what) != std::string::npos) {
            return true;
        }
    }
    return false;
}

const json* stemEntry(const json& stems, const std::string& key) {
    for (const json& s : stems) {
        if (s.at("key") == key) {
            return &s;
        }
    }
    return nullptr;
}

// The whole signal bus, value and event flag of every signal.
using BusFrame = std::vector<std::pair<float, bool>>;
BusFrame snapshot(app::Engine& e) {
    BusFrame out;
    for (std::size_t i = 0; i < e.signals().size(); ++i) {
        const auto id = static_cast<signals::SignalId>(i);
        out.emplace_back(e.signals().value(id), e.signals().event(id));
    }
    return out;
}

void frame(app::Engine& e, long long k, double fps) {
    e.update(FrameTime{static_cast<double>(k) / fps, k == 0 ? 0.0 : 1.0 / fps, static_cast<std::uint64_t>(k)});
}

} // namespace

// ---- audio.analyze_song -----------------------------------------------------------------------------------------------

TEST_CASE("music tools: analyze_song starts a job, and the second call answers from the cache and starts none",
          "[music][music-f][analyze]") {
    Rig rig(1);
    const auto first = rig.ok("audio.analyze_song");
    REQUIRE(first.job.has_value());
    CHECK(first.result.at("cached") == false);
    const auto done = rig.s->call("job.wait", json{{"id", *first.job}, {"timeoutMs", 120000}});
    REQUIRE(done.success);
    CHECK(done.result.at("state") == "succeeded");
    const json& result = done.result.at("result");
    CHECK(result.at("found") == true);
    CHECK(result.at("sections").get<int>() >= 2);

    const std::size_t jobs = rig.jobCount();
    const auto again = rig.ok("audio.analyze_song");
    CHECK_FALSE(again.job.has_value());
    CHECK(again.result.at("cached") == true);
    CHECK(again.result.at("sections").get<int>() == result.at("sections").get<int>());
    CHECK(rig.jobCount() == jobs);
    CHECK(rig.s->jobs().unfinished() == 0);
}

TEST_CASE("music tools: analyze_song says so when there is no finished analysis, and refuses bad arguments",
          "[music][music-f][analyze]") {
    Rig none(2, "noaudio", false, false);
    std::string message;
    CHECK(none.refused("audio.analyze_song", json::object(), &message) == ai::ToolErrorCode::FailedPrecondition);
    CHECK(message.find("analys") != std::string::npos);
    CHECK(none.jobCount() == 0);

    Rig rig(3);
    CHECK(rig.refused("audio.analyze_song", json{{"force", true}}) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.jobCount() == 0);
}

TEST_CASE("music tools: a cancelled section job stores nothing, and the worker needs no engine",
          "[music][music-f][analyze][cancel]") {
    Rig rig(4);
    const auto track = rig.engine.trackShared();
    REQUIRE(track != nullptr);
    const Hash128 key = rig.engine.trackKey();
    REQUIRE(key != Hash128{});
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();

    const auto cancelledJob = ai::runSectionsJob(track, key, cache, [] { return true; }, [](double, const std::string&) {});
    CHECK(cancelledJob.cancelled);
    CHECK_FALSE(music::cachedSections(key, cache).has_value());

    double lastProgress = -1.0;
    const auto done = ai::runSectionsJob(track, key, cache, [] { return false; },
                                         [&](double f, const std::string&) { lastProgress = f; });
    CHECK_FALSE(done.cancelled);
    CHECK(done.value.at("found") == true);
    CHECK(lastProgress == Catch::Approx(1.0));
    CHECK(music::cachedSections(key, cache).has_value());
}

TEST_CASE("music tools: job.cancel on a section job ends it cancelled or finished, and the cache agrees",
          "[music][music-f][analyze][cancel]") {
    Rig rig(5);
    const auto started = rig.ok("audio.analyze_song");
    REQUIRE(started.job.has_value());
    (void)rig.s->call("job.cancel", json{{"id", *started.job}});
    const auto done = rig.s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 120000}});
    REQUIRE(done.success);
    const std::string state = done.result.at("state");
    CHECK((state == "cancelled" || state == "succeeded"));
    // Each part is kept as it finishes, so a cancel after the sections leaves them stored; a job that finished has them all.
    const bool stored = music::cachedSections(rig.engine.trackKey(), analysis::AnalysisCache::shared()).has_value();
    if (state == "succeeded") {
        CHECK(stored);
        CHECK(music::cachedLoudness(rig.engine.trackKey(), analysis::AnalysisCache::shared()).has_value());
    }
}

// ---- audio.get_song_overview ----------------------------------------------------------------------------------------

TEST_CASE("music tools: the overview before analysis says to run analyze_song and starts nothing",
          "[music][music-f][overview]") {
    Rig rig(6, "p", true, true, true);
    const auto r = rig.ok("audio.get_song_overview");
    const json& o = r.result;
    CHECK(o.at("durationSec").get<double>() == Catch::Approx(48.0).margin(0.5));
    CHECK(o.at("sections").empty());
    CHECK(o.at("sectionsFrom") == "none");
    REQUIRE(mentions(o.at("unavailable"), "sections"));
    bool pointsAtTool = false;
    for (const json& u : o.at("unavailable")) {
        pointsAtTool = pointsAtTool || u.at("reason").get<std::string>().find("audio.analyze_song") != std::string::npos;
    }
    CHECK(pointsAtTool);
    CHECK(o.at("stems").size() == 4);
    // The stem with no analysis is named, not left out.
    CHECK(mentions(o.at("unavailable"), "broken"));
    CHECK(rig.jobCount() == 0);
}

TEST_CASE("music tools: the overview after analysis has tempo with its source, sections and what enters and leaves",
          "[music][music-f][overview]") {
    Rig rig(7);
    rig.analyse();
    const json o = rig.ok("audio.get_song_overview").result;
    CHECK(o.at("beatsPerBar").at("assumed") == true); // nothing detects it, and the answer says what that spoils
    CHECK(o.at("beatsPerBar").contains("note"));
    const json& tempo = o.at("tempo");
    CHECK(tempo.at("bpm").get<double>() == Catch::Approx(120.0).margin(3.0));
    CHECK(tempo.at("kind") == "estimated");
    CHECK(tempo.contains("source"));
    CHECK(tempo.contains("confidence"));
    CHECK(tempo.at("alternatives").is_array());
    CHECK(o.at("beatsPerBar").at("value") == 4);
    CHECK(o.at("beatsPerBar").at("assumed") == true);

    CHECK(o.at("sectionsFrom") == "analysis"); // found, not written into the project
    const json& sections = o.at("sections");
    REQUIRE(sections.size() >= 2);
    for (const json& s : sections) {
        CHECK(s.at("id").get<std::string>().starts_with("s"));
        CHECK(s.at("end").get<double>() > s.at("start").get<double>());
        CHECK(s.at("activeStems").is_array());
        CHECK(s.at("entering").is_array());
        CHECK(s.at("leaving").is_array());
    }
    // The lead plays only in B, so it enters with the middle section and leaves with it.
    bool entered = false;
    bool left = false;
    for (const json& s : sections) {
        for (const json& k : s.at("entering")) {
            entered = entered || k == "lead";
        }
        for (const json& k : s.at("leaving")) {
            left = left || k == "lead";
        }
    }
    CHECK(entered);
    CHECK(left);
    const json* lead = stemEntry(o.at("stems"), "lead");
    REQUIRE(lead != nullptr);
    CHECK(lead->at("activeShare").get<double>() < 0.6);
    CHECK(rig.jobCount() <= 1); // the analysis job, nothing from the overview
}

TEST_CASE("music tools: the project's own sections win over found ones, and the answer says where they came from",
          "[music][music-f][overview]") {
    Rig rig(8);
    rig.analyse();
    analysis::SongSection mine;
    mine.function = analysis::SectionFunction::Verse;
    mine.label = "My verse";
    mine.startSeconds = 0.0;
    mine.endSeconds = 48.0;
    mine.origin = analysis::SectionOrigin::Authored;
    rig.engine.sequence().structure.sections = {mine};
    rig.engine.sequence().structure.durationSeconds = 48.0;
    const json o = rig.ok("audio.get_song_overview").result;
    CHECK(o.at("sectionsFrom") == "structure");
    REQUIRE(o.at("sections").size() == 1);
    CHECK(o.at("sections")[0].at("label") == "My verse");
    CHECK(o.at("sections")[0].at("kind") == "stated");
}

// ---- audio.get_timeline -----------------------------------------------------------------------------------------------

TEST_CASE("music tools: the timeline gives the mean and the maximum per window, for the mix and a stem",
          "[music][music-f][timeline]") {
    Rig rig(9);
    const json t = rig.ok("audio.get_timeline", json{{"sources", {"mix", "stem.drums"}},
                                                     {"features", {"onsetRate", "brightness"}},
                                                     {"start", 0.0}, {"end", 48.0}, {"resolution", "seconds"}, {"step", 4.0}})
                       .result;
    CHECK(t.at("resolution") == "seconds");
    CHECK(t.at("starts").size() == 12);
    CHECK(t.at("ends").size() == 12);
    REQUIRE(t.at("series").size() == 4);
    for (const json& s : t.at("series")) {
        CHECK(s.at("mean").size() == 12);
        CHECK(s.at("max").size() == 12);
        for (std::size_t i = 0; i < 12; ++i) {
            if (!s.at("mean")[i].is_null()) {
                CHECK(s.at("max")[i].get<double>() >= s.at("mean")[i].get<double>() - 1e-4);
            }
        }
    }
    CHECK(t.at("joined").get<int>() == 1);
}

TEST_CASE("music tools: the timeline by bar and by section, and it says when windows were joined",
          "[music][music-f][timeline][limits]") {
    Rig rig(10);
    const json bars = rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"resolution", "bar"}}).result;
    CHECK(bars.at("starts").size() >= 20);
    CHECK(bars.at("resolution") == "bar");

    rig.analyse();
    const json sections =
        rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"energy"}}, {"resolution", "section"}}).result;
    CHECK(sections.at("starts").size() >= 2);

    const json many = rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"resolution", "seconds"},
                                                        {"step", 0.05}, {"maxPoints", 100}})
                          .result;
    CHECK(many.at("joined").get<int>() > 1);
    CHECK(many.at("starts").size() <= 100);
    CHECK(many.contains("joinedNote"));
    // The whole span is still covered.
    CHECK(many.at("ends").back().get<double>() >= 47.9);
}

TEST_CASE("music tools: the timeline refuses what it cannot read, naming what would work", "[music][music-f][timeline]") {
    Rig rig(11);
    std::string m;
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"stem.nobody"}}, {"features", {"rms"}}}, &m) ==
          ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("drums") != std::string::npos);
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"loudness"}}}, &m) ==
          ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("rms") != std::string::npos);
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"start", 30.0}, {"end", 10.0}}) ==
          ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.get_timeline", json{{"sources", json::array()}, {"features", {"rms"}}}) ==
          ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"resolution", "fortnight"}}) ==
          ai::ToolErrorCode::InvalidArguments);
    // Section windows with no sections found yet.
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"resolution", "section"}}, &m) ==
          ai::ToolErrorCode::FailedPrecondition);
    CHECK(m.find("audio.analyze_song") != std::string::npos);
    CHECK(rig.jobCount() == 0);
}

// ---- audio.compare_stems ----------------------------------------------------------------------------------------------

TEST_CASE("music tools: compare_stems shows the share, the chance level and the relation in words, most telling first",
          "[music][music-f][compare]") {
    Rig rig(12);
    const json c = rig.ok("audio.compare_stems").result; // every stem, the whole song
    CHECK(c.at("pairsTotal") == 3);
    REQUIRE(c.at("pairs").size() == 3);
    for (const json& p : c.at("pairs")) {
        CHECK(p.contains("a"));
        CHECK(p.contains("b"));
        CHECK(p.at("relation").is_string());
        CHECK_FALSE(p.at("summary").get<std::string>().empty());
        if (p.contains("together")) {
            CHECK(p.at("together").contains("share"));
            CHECK(p.at("together").contains("expectedByChance"));
        }
    }
    // Most telling first: the first pair's gap over chance is not smaller than the last's.
    const auto gap = [](const json& p) {
        return p.contains("together") ? p.at("together").at("share").get<double>() - p.at("together").at("expectedByChance").get<double>()
                                      : -1.0;
    };
    CHECK(gap(c.at("pairs").front()) >= gap(c.at("pairs").back()));

    const json named = rig.ok("audio.compare_stems", json{{"stems", {"drums", "bass"}}, {"start", 0.0}, {"end", 16.0}}).result;
    CHECK(named.at("pairsTotal") == 1);
    CHECK(named.at("pairs").size() == 1);
}

TEST_CASE("music tools: compare_stems caps its answer and says how many pairs it left out",
          "[music][music-f][compare][limits]") {
    Rig rig(13);
    const json c = rig.ok("audio.compare_stems", json{{"limit", 1}}).result;
    CHECK(c.at("pairs").size() == 1);
    CHECK(c.at("pairsTotal") == 3);
    CHECK(c.at("pairsLeftOut") == 2);
    CHECK(c.contains("note"));
}

TEST_CASE("music tools: compare_stems refuses an unknown stem with the names that exist, and an empty span",
          "[music][music-f][compare]") {
    Rig rig(14);
    std::string m;
    CHECK(rig.refused("audio.compare_stems", json{{"stems", {"drums", "tuba"}}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("bass") != std::string::npos);
    CHECK(m.find("lead") != std::string::npos);
    CHECK(rig.refused("audio.compare_stems", json{{"start", 20.0}, {"end", 10.0}}) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.compare_stems", json{{"stems", {"drums"}}}) == ai::ToolErrorCode::InvalidArguments);

    Rig none(15, "nostems", true, false);
    CHECK(none.refused("audio.compare_stems", json::object(), &m) == ai::ToolErrorCode::FailedPrecondition);
}

// ---- audio.set_feeds --------------------------------------------------------------------------------------------------

TEST_CASE("music tools: set_feeds changes only the feeds named, reports before and after, and is one undoable step",
          "[music][music-f][feeds][undo]") {
    Rig rig(16);
    const json before = rig.engine.projectBlock("feeds");
    const std::size_t entries = rig.edits.history().undoSize();

    const json r = rig.ok("audio.set_feeds", json{{"beat", "drums"}, {"levels", "role.bass"}}).result;
    CHECK(r.at("previous").is_object());
    CHECK(r.at("applied").at("beat") == "stem.drums");
    CHECK(r.at("applied").at("levels") == "role.bass");
    CHECK(rig.engine.feeds().beat == "drums");
    CHECK(rig.engine.feeds().levels == "role.bass");
    REQUIRE(rig.edits.history().undoSize() == entries + 1);

    // A second call keeps what the first set and names only its own.
    const json r2 = rig.ok("audio.set_feeds", json{{"hits", "stem.lead"}}).result;
    CHECK(r2.at("previous").at("beat") == "stem.drums");
    CHECK(r2.at("applied").at("beat") == "stem.drums");
    CHECK(r2.at("applied").at("hits") == "stem.lead");

    REQUIRE(rig.undo());
    CHECK(rig.engine.projectBlock("feeds") == r.at("applied"));
    REQUIRE(rig.undo());
    CHECK(rig.engine.projectBlock("feeds") == before);
    CHECK(rig.engine.feeds().beat.empty());
    REQUIRE(rig.redo());
    CHECK(rig.engine.projectBlock("feeds") == r.at("applied"));

    // "audio" and "" put a feed back on the mix.
    const json back = rig.ok("audio.set_feeds", json{{"beat", "audio"}, {"levels", ""}}).result;
    CHECK_FALSE(back.at("applied").contains("beat"));
    CHECK_FALSE(back.at("applied").contains("levels"));
}

TEST_CASE("music tools: set_feeds refuses an unknown stem or role with the valid names, and changes nothing",
          "[music][music-f][feeds]") {
    Rig rig(17);
    const json before = rig.engine.projectBlock("feeds");
    const std::size_t entries = rig.edits.history().undoSize();
    std::string m;
    CHECK(rig.refused("audio.set_feeds", json{{"beat", "tuba"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("drums") != std::string::npos);
    CHECK(m.find("bass") != std::string::npos);
    CHECK(m.find("lead") != std::string::npos);
    CHECK(rig.refused("audio.set_feeds", json{{"hits", "stem.tuba"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.set_feeds", json{{"hits", "role.cellist"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("drums") != std::string::npos);
    CHECK(rig.refused("audio.set_feeds", json::object()) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.set_feeds", json{{"beat", 7}}) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.set_feeds", json{{"tempo", "drums"}}) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.engine.projectBlock("feeds") == before);
    CHECK(rig.edits.history().undoSize() == entries);
}

// ---- audio.apply_sections ---------------------------------------------------------------------------------------------

TEST_CASE("music tools: apply_sections needs found sections and says which tool finds them", "[music][music-f][apply]") {
    Rig rig(18);
    std::string m;
    CHECK(rig.refused("audio.apply_sections", json::object(), &m) == ai::ToolErrorCode::FailedPrecondition);
    CHECK(m.find("audio.analyze_song") != std::string::npos);
    CHECK(rig.engine.sequence().sectionTimeline.sections.empty());
}

TEST_CASE("music tools: apply_sections writes the sections as one undoable step and the section signals work after it",
          "[music][music-f][apply][undo]") {
    Rig rig(19);
    rig.analyse();
    const json before = rig.engine.projectBlock("sequence");
    const std::size_t entries = rig.edits.history().undoSize();
    const auto sectionIndexAt = [&](double seconds) {
        frame(rig.engine, 0, 30.0);
        rig.engine.seekSeconds(seconds);
        frame(rig.engine, 1, 30.0);
        return rig.engine.signals().value(*rig.engine.signals().find("section.index"));
    };
    CHECK(sectionIndexAt(24.0) < 0.0f); // nothing in the project yet

    const json r = rig.ok("audio.apply_sections").result;
    CHECK(r.at("applied") == true);
    CHECK(r.at("sections").get<int>() >= 2);
    CHECK(r.at("kept").is_array());
    REQUIRE(rig.edits.history().undoSize() == entries + 1);
    CHECK(rig.engine.sequence().sectionTimeline.sections.size() == r.at("sections").get<std::size_t>());
    CHECK(sectionIndexAt(24.0) >= 0.0f);
    CHECK(rig.ok("audio.get_song_overview").result.at("sectionsFrom") == "sectionTimeline");

    REQUIRE(rig.undo());
    CHECK(rig.engine.projectBlock("sequence") == before);
    CHECK(rig.engine.sequence().sectionTimeline.sections.empty());
    CHECK(sectionIndexAt(24.0) < 0.0f);
    REQUIRE(rig.redo());
    CHECK_FALSE(rig.engine.sequence().sectionTimeline.sections.empty());
}

TEST_CASE("music tools: a section a person edited survives apply_sections, and the answer says what was kept",
          "[music][music-f][apply]") {
    Rig rig(20);
    rig.analyse();
    rig.ok("audio.apply_sections");
    auto& timeline = rig.engine.sequence().sectionTimeline;
    REQUIRE(timeline.sections.size() >= 2);
    REQUIRE(song::setSectionLabel(timeline, 1, "My bridge"));
    // A stale section marker the fold rewrites, so the second apply changes something and is a step of its own.
    rig.engine.sequence().markers.push_back(seq::Marker{5.0, "stale", seq::MarkerKind::Section});
    const json before = rig.engine.projectBlock("sequence");
    const std::size_t entries = rig.edits.history().undoSize();

    const json r = rig.ok("audio.apply_sections").result;
    REQUIRE(rig.edits.history().undoSize() == entries + 1);
    CHECK(rig.engine.projectBlock("sequence") != before);
    REQUIRE(rig.engine.sequence().sectionTimeline.sections.size() >= 2);
    CHECK(rig.engine.sequence().sectionTimeline.sections[1].label == "My bridge");
    REQUIRE(r.at("kept").is_array());
    REQUIRE_FALSE(r.at("kept").empty());
    bool named = false;
    for (const json& k : r.at("kept")) {
        named = named || k.get<std::string>().find("My bridge") != std::string::npos;
    }
    CHECK(named);
    // And that step undoes to exactly the edited state.
    REQUIRE(rig.undo());
    CHECK(rig.engine.projectBlock("sequence") == before);

    // Applying the same sections again changes nothing, and records no history step.
    REQUIRE(rig.redo());
    const std::size_t afterRedo = rig.edits.history().undoSize();
    const json again = rig.ok("audio.apply_sections").result;
    CHECK(again.at("applied") == true);
    CHECK(rig.edits.history().undoSize() == afterRedo);
}

// ---- a show -----------------------------------------------------------------------------------------------------------

TEST_CASE("music tools: in a show the section job, the comparison and the two edits are refused, and the reads still answer",
          "[music][music-f][live]") {
    Rig rig(21, "p", true, true, false, api::ClientKind::Mcp, true);
    rig.analyse(); // before the show: the sections are found and cached
    const std::size_t jobs = rig.jobCount();
    rig.show = true;

    CHECK(rig.refused("audio.analyze_song", json::object()) == ai::ToolErrorCode::Busy);
    CHECK(rig.refused("audio.set_feeds", json{{"beat", "drums"}}) == ai::ToolErrorCode::Busy);
    CHECK(rig.refused("audio.apply_sections", json::object()) == ai::ToolErrorCode::Busy);
    CHECK(rig.engine.feeds().beat.empty());
    CHECK(rig.engine.sequence().sectionTimeline.sections.empty());

    CHECK(rig.ok("audio.get_song_overview").result.at("sections").size() >= 2);
    CHECK(rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"step", 8.0}}).success);
    CHECK(rig.refused("audio.compare_stems", json::object()) == ai::ToolErrorCode::Busy); // its work grows with the stems
    CHECK(rig.refused("audio.find_events", json::object()) == ai::ToolErrorCode::Busy); // tens of ms on a long song
    CHECK(rig.refused("audio.compare_sections", json{{"a", "s1"}, {"b", "s2"}}) == ai::ToolErrorCode::Busy);
    CHECK(rig.jobCount() == jobs); // no path started a job

    const ai::Tool* analyse = rig.s->tools().find("audio.analyze_song");
    REQUIRE(analyse != nullptr);
    CHECK(*analyse->definition.annotations.liveShow == ai::LiveShow::Never);
    CHECK_FALSE(analyse->definition.annotations.liveShowWhy.empty());
    for (const char* name : {"audio.get_song_overview", "audio.get_timeline"}) {
        const ai::Tool* t = rig.s->tools().find(name);
        REQUIRE(t != nullptr);
        CHECK(*t->definition.annotations.liveShow == ai::LiveShow::Safe);
        CHECK(t->definition.annotations.readOnly);
    }
    for (const char* name : {"audio.set_feeds", "audio.apply_sections"}) {
        const ai::Tool* t = rig.s->tools().find(name);
        REQUIRE(t != nullptr);
        CHECK(*t->definition.annotations.liveShow == ai::LiveShow::Never);
        CHECK(t->definition.annotations.undoable);
        CHECK(t->definition.annotations.mutatesProject);
    }
}

TEST_CASE("music tools: a new project has none of the last one's stems or feeds", "[music][music-f][project]") {
    Rig rig(31);
    REQUIRE(rig.engine.stems().size() == 3);
    (void)rig.ok("audio.set_feeds", json{{"beat", "drums"}});
    REQUIRE_FALSE(rig.engine.feeds().beat.empty());
    rig.engine.newProject();
    CHECK(rig.engine.stems().empty());
    CHECK(rig.engine.feeds().beat.empty());
    const auto o = rig.ok("audio.get_song_overview").result;
    CHECK(o.at("stems").empty());
}

// ---- safety: playback cannot change ---------------------------------------------------------------------------------

TEST_CASE("music tools: the signals are exactly the same with every new read tool and analyze_song called in between",
          "[music][music-f][safety]") {
    constexpr double fps = 30.0;
    constexpr long long frames = 240; // eight seconds
    std::vector<BusFrame> plain;
    {
        Rig rig(22);
        for (long long k = 0; k < frames; ++k) {
            frame(rig.engine, k, fps);
            plain.push_back(snapshot(rig.engine));
        }
    }
    std::vector<BusFrame> called;
    {
        Rig rig(22);
        for (long long k = 0; k < frames; ++k) {
            switch (k % 40) {
            case 3:
                (void)rig.call("audio.analyze_song");
                break;
            case 9:
                (void)rig.call("audio.get_song_overview");
                break;
            case 15:
                (void)rig.call("audio.get_timeline", json{{"sources", {"mix", "stem.bass"}}, {"features", {"rms", "onsetRate"}}});
                break;
            case 21:
                (void)rig.call("audio.compare_stems");
                break;
            case 27:
                (void)rig.call("audio.analyze_song");
                break;
            case 31:
                (void)rig.call("audio.find_events");
                (void)rig.call("audio.compare_sections", json{{"a", "s1"}, {"b", "s2"}});
                break;
            default:
                break;
            }
            frame(rig.engine, k, fps);
            called.push_back(snapshot(rig.engine));
        }
        // Let the job finish before the rig goes away, so its worker is not racing the destructor.
        for (const auto& job : rig.s->jobs().list()) {
            (void)rig.s->call("job.wait", json{{"id", job.id}, {"timeoutMs", 120000}});
        }
    }
    REQUIRE(plain.size() == called.size());
    REQUIRE_FALSE(plain.front().empty());
    // The recording is not trivially equal: the song's own signals moved during it.
    bool moved = false;
    for (const BusFrame& f : plain) {
        for (std::size_t i = 0; i < f.size(); ++i) {
            moved = moved || f[i].first != plain.front()[i].first;
        }
    }
    CHECK(moved);
    std::size_t differing = 0;
    for (std::size_t k = 0; k < plain.size(); ++k) {
        differing += plain[k] == called[k] ? 0 : 1;
    }
    CHECK(differing == 0);
}

TEST_CASE("music tools: playing a project never starts a music job on its own", "[music][music-f][safety]") {
    Rig rig(23);
    for (long long k = 0; k < 120; ++k) {
        frame(rig.engine, k, 30.0);
    }
    rig.engine.seekSeconds(30.0);
    for (long long k = 0; k < 30; ++k) {
        frame(rig.engine, k, 30.0);
    }
    CHECK(rig.jobCount() == 0);
    CHECK(rig.s->jobs().unfinished() == 0);
}

TEST_CASE("music tools: the reads cost little on a small song, so they are safe between frames in a show",
          "[music][music-f][limits]") {
    Rig rig(24);
    rig.analyse();
    using Clock = std::chrono::steady_clock;
    const auto timed = [&](const std::string& tool, const json& args) {
        const auto t0 = Clock::now();
        rig.ok(tool, args);
        return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    };
    const double overview = timed("audio.get_song_overview", json::object());
    const double timeline = timed("audio.get_timeline", json{{"sources", {"mix", "stem.drums", "stem.bass"}}, {"features", {"rms", "onsetRate"}}});
    const double compare = timed("audio.compare_stems", json::object());
    WARN("48 s song, 3 stems: overview " << overview << " ms, timeline " << timeline << " ms, compare " << compare << " ms");
    // Generous: a read that took a second would stall a live frame, and this song is small.
    CHECK(overview < 1000.0);
    CHECK(timeline < 1000.0);
    CHECK(compare < 1000.0);
}

// ---- package N: the song job's parts, events, section comparison, key and loudness in the overview ----------------------

namespace {

// 10 s of music, 3 s of digital silence, 10 s of music: a mix only, to have a silence to find.
fs::path writeGapProject(int variant) {
    const fs::path dir = testsupport::processTempDir() / ("music-tools-gap-" + std::to_string(variant));
    fs::create_directories(dir);
    const Material a{{220.0f, 277.2f, 329.6f, 1760.0f}, 0.30f, 0.15f};
    std::vector<float> mix;
    appendMix(mix, a, 10.0, 120.0, static_cast<float>(variant) * 1.3f);
    mix.resize(mix.size() + static_cast<std::size_t>(3.0 * kRate), 0.0f);
    appendMix(mix, a, 10.0, 120.0, static_cast<float>(variant) * 1.3f);
    const std::size_t frames = mix.size();
    writeWav(dir / "mix.wav", std::move(mix), frames);
    json p = {{"format", "avgen-project"},
              {"version", 4},
              {"assets", {{"scene", {{"kind", "orb"}}}, {"audio", (dir / "mix.wav").string()}}},
              {"parameters", json::object()},
              {"routes", json::array()}};
    std::ofstream(dir / "project.json") << p.dump(1);
    return dir / "project.json";
}

ai::SongJobInput jobInput(Rig& rig) {
    ai::SongJobInput in;
    in.track = rig.engine.trackShared();
    in.trackKey = rig.engine.trackKey();
    in.audio = rig.engine.audioFile();
    in.harmony = music::HarmonyPlan{};
    return in;
}

const json* eventOf(const json& events, const std::string& type, const std::string& stem = {}) {
    for (const json& e : events) {
        if (e.at("type") == type && (stem.empty() || std::find(e.at("stems").begin(), e.at("stems").end(), stem) != e.at("stems").end())) {
            return &e;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("music tools: the song job keeps the key and the loudness beside the sections, each part on its own",
          "[music][music-n][analyze][parts]") {
    Rig rig(40);
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    const ai::SongJobInput in = jobInput(rig);
    REQUIRE(in.audio != nullptr);
    CHECK_FALSE(music::cachedLoudness(in.trackKey, cache).has_value());
    CHECK_FALSE(music::cachedKeyChroma(in.harmony, in.trackKey, cache).has_value());

    double last = -1.0;
    std::string phases;
    const auto done = ai::runSongJob(in, cache, [] { return false; }, [&](double f, const std::string& phase) {
        CHECK(f >= last - 1e-9); // progress never goes back
        last = f;
        if (phases.find(phase) == std::string::npos) {
            phases += phase + "; ";
        }
    });
    CHECK_FALSE(done.cancelled);
    CHECK(last == Catch::Approx(1.0));
    CHECK(phases.find("key") != std::string::npos);
    CHECK(phases.find("loudness") != std::string::npos);
    const json& parts = done.value.at("parts");
    CHECK(parts.at("sections").at("state") == "done");
    CHECK(parts.at("key").at("state") == "done");
    CHECK(parts.at("loudness").at("state") == "done");
    CHECK(music::cachedLoudness(in.trackKey, cache).has_value());
    const auto chroma = music::cachedKeyChroma(in.harmony, in.trackKey, cache);
    REQUIRE(chroma.has_value());
    CHECK(chroma->frames.size() >= 90); // 48 s at one frame per half second

    // A second run does nothing: every part answers from the cache.
    const auto again = ai::runSongJob(in, cache, [] { return false; }, [](double, const std::string&) {});
    CHECK(again.value.at("parts").at("sections").at("state") == "cached");
    CHECK(again.value.at("parts").at("key").at("state") == "cached");
    CHECK(again.value.at("parts").at("loudness").at("state") == "cached");
}

TEST_CASE("music tools: a part that cannot be done says why, and the others are still kept",
          "[music][music-n][analyze][parts]") {
    Rig rig(41);
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    ai::SongJobInput in = jobInput(rig);
    in.audio = nullptr; // the decoded audio is not there: the key and loudness cannot be read, the sections can
    const auto done = ai::runSongJob(in, cache, [] { return false; }, [](double, const std::string&) {});
    CHECK_FALSE(done.cancelled);
    const json& parts = done.value.at("parts");
    CHECK(done.value.at("found") == true);
    CHECK(parts.at("sections").at("state") == "done");
    CHECK(parts.at("key").at("state") == "unavailable");
    CHECK(parts.at("loudness").at("state") == "unavailable");
    CHECK(parts.at("key").at("reason").get<std::string>().find("audio.analyze_song") != std::string::npos);
    CHECK(music::cachedSections(in.trackKey, cache).has_value());
    CHECK_FALSE(music::cachedLoudness(in.trackKey, cache).has_value());
}

TEST_CASE("music tools: a cancelled song job reports cancelled and stores no half-made part",
          "[music][music-n][analyze][cancel]") {
    Rig rig(42);
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    const ai::SongJobInput in = jobInput(rig);
    int calls = 0;
    // Stop as soon as the key part starts listening.
    const auto result = ai::runSongJob(in, cache, [&] { return calls >= 3; },
                                       [&](double, const std::string&) { ++calls; });
    CHECK(result.cancelled);
    CHECK_FALSE(music::cachedLoudness(in.trackKey, cache).has_value());
    CHECK_FALSE(music::cachedKeyChroma(in.harmony, in.trackKey, cache).has_value());
}

TEST_CASE("music tools: analyze_song is cached only when every part is, and does only what is missing",
          "[music][music-n][analyze]") {
    Rig rig(43);
    analysis::AnalysisCache& cache = analysis::AnalysisCache::shared();
    // The sections alone are in the cache (as an older version left them).
    (void)music::detectSections(rig.engine.trackShared(), rig.engine.trackKey(), cache);
    REQUIRE(music::cachedSections(rig.engine.trackKey(), cache).has_value());

    const auto first = rig.ok("audio.analyze_song");
    CHECK(first.result.at("cached") == false);
    REQUIRE(first.job.has_value());
    const auto done = rig.s->call("job.wait", json{{"id", *first.job}, {"timeoutMs", 120000}});
    REQUIRE(done.success);
    REQUIRE(done.result.at("state") == "succeeded");
    const json& parts = done.result.at("result").at("parts");
    CHECK(parts.at("sections").at("state") == "cached"); // not done twice
    CHECK(parts.at("key").at("state") == "done");
    CHECK(parts.at("loudness").at("state") == "done");

    const std::size_t jobs = rig.jobCount();
    const auto again = rig.ok("audio.analyze_song");
    CHECK(again.result.at("cached") == true);
    CHECK_FALSE(again.job.has_value());
    CHECK(rig.jobCount() == jobs);
    CHECK(again.result.at("parts").at("key").at("state") == "cached");
}

TEST_CASE("music tools: the overview gives the key as a guess to check, the loudness, and the beat as a doubt",
          "[music][music-n][overview][key]") {
    Rig rig(44);
    // Before: nothing worked out, and the answer says how to get it. Nothing starts.
    const json before = rig.ok("audio.get_song_overview").result;
    CHECK_FALSE(before.contains("key"));
    CHECK(mentions(before.at("unavailable"), "key"));
    CHECK(mentions(before.at("unavailable"), "loudness"));
    CHECK(rig.jobCount() == 0);

    rig.analyse();
    const json o = rig.ok("audio.get_song_overview").result;
    REQUIRE(o.contains("key"));
    const json& key = o.at("key");
    CHECK(key.at("kind") == "estimated");
    CHECK(key.contains("source"));
    CHECK(key.contains("confidence"));
    CHECK(key.contains("alternatives"));
    CHECK(key.contains("heardFrom"));
    const std::string note = key.at("note");
    CHECK(note.find("ear") != std::string::npos);
    CHECK(note.find("guess") != std::string::npos);
    // A section is listed only when its key is not the song's.
    REQUIRE(key.at("sections").is_array());
    const json whole = key.at("value");
    for (const json& s : key.at("sections")) {
        CHECK(s.at("id").get<std::string>().starts_with("s"));
        CHECK(s.at("value") != whole);
        CHECK(s.contains("confidence"));
        CHECK(s.contains("kind"));
    }

    REQUIRE(o.contains("loudness"));
    const json& loud = o.at("loudness");
    CHECK(loud.at("kind") == "measured");
    CHECK(loud.at("source").get<std::string>().find("ebur128") != std::string::npos);
    REQUIRE(loud.contains("integratedLufs"));
    CHECK(loud.at("integratedLufs").get<double>() < 0.0);
    CHECK(loud.at("integratedLufs").get<double>() > -60.0);
    CHECK(loud.contains("truePeakDbtp"));

    REQUIRE(o.contains("steadyBeat"));
    const json& beat = o.at("steadyBeat");
    CHECK(beat.at("kind") == "estimated");
    CHECK(beat.contains("confidence"));
    CHECK(beat.at("advice").get<std::string>().find("not") != std::string::npos); // worded as a doubt, never an order
    CHECK(rig.jobCount() == 1);
}

TEST_CASE("music tools: the overview names the silences findEvents found", "[music][music-n][overview][silence]") {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    REQUIRE(engine.loadProject(writeGapProject(1)).has_value());
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.policy = api::HostPolicy::Authoring;
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& session = **made;
    session.pump();
    const auto r = session.call("audio.get_song_overview", json::object());
    INFO((r.error ? r.error->message : std::string{}));
    REQUIRE(r.success);
    REQUIRE(r.result.contains("silences"));
    const json& silences = r.result.at("silences");
    REQUIRE(silences.size() == 1);
    CHECK(silences[0].at("start").get<double>() == Catch::Approx(10.0).margin(0.6));
    CHECK(silences[0].at("end").get<double>() == Catch::Approx(13.0).margin(0.6));
    CHECK(silences[0].contains("basis"));
    CHECK(session.jobs().list().empty());
}

TEST_CASE("music tools: find_events lists what happens, filtered, with a limit and a total", "[music][music-n][events]") {
    Rig rig(45);
    const json all = rig.ok("audio.find_events").result;
    REQUIRE(all.at("events").is_array());
    CHECK(all.at("total").get<int>() == static_cast<int>(all.at("events").size())); // nothing cut
    CHECK_FALSE(all.contains("note"));
    // The lead plays only in the middle: it enters at 16 s and leaves at 32 s.
    const json* enters = eventOf(all.at("events"), "entrance", "lead");
    REQUIRE(enters != nullptr);
    CHECK(enters->at("at").get<double>() == Catch::Approx(16.0).margin(1.0));
    CHECK_FALSE(enters->contains("end"));
    CHECK(enters->at("kind") == "estimated");
    CHECK(enters->contains("confidence"));
    CHECK(enters->at("basis").is_array());
    CHECK(enters->at("basis").size() >= 1);
    const json* leaves = eventOf(all.at("events"), "exit", "lead");
    REQUIRE(leaves != nullptr);
    CHECK(leaves->at("at").get<double>() == Catch::Approx(32.0).margin(1.0));
    CHECK(all.contains("barSeconds"));

    // Filters.
    const json onlyExits = rig.ok("audio.find_events", json{{"types", {"exit"}}}).result;
    for (const json& e : onlyExits.at("events")) {
        CHECK(e.at("type") == "exit");
    }
    CHECK(onlyExits.at("events").size() >= 1);
    // No build in an answer is never told as a song without one; a question that is not about builds says nothing of them.
    CHECK_FALSE(onlyExits.contains("buildsNote"));
    const json builds = rig.ok("audio.find_events", json{{"types", {"build"}}}).result;
    CHECK(builds.contains("buildsNote") == (builds.at("total") == 0));
    const json nothingYet = rig.ok("audio.find_events", json{{"types", {"build"}}, {"start", 0.0}, {"end", 0.1}}).result;
    REQUIRE(nothingYet.at("total") == 0);
    CHECK(nothingYet.at("buildsNote").get<std::string>().find("does not mean there is none") != std::string::npos);
    const json byStem = rig.ok("audio.find_events", json{{"stem", "lead"}}).result;
    CHECK(byStem.at("events").size() >= 2);
    for (const json& e : byStem.at("events")) {
        CHECK(std::find(e.at("stems").begin(), e.at("stems").end(), "lead") != e.at("stems").end());
    }
    const json early = rig.ok("audio.find_events", json{{"start", 0.0}, {"end", 20.0}}).result;
    for (const json& e : early.at("events")) {
        CHECK((e.contains("at") ? e.at("at") : e.at("start")).get<double>() < 20.0);
    }
    CHECK(eventOf(early.at("events"), "exit", "lead") == nullptr);

    // A limit cuts openly: the total and a note say so.
    REQUIRE(all.at("total").get<int>() >= 2);
    const json cut = rig.ok("audio.find_events", json{{"limit", 1}}).result;
    CHECK(cut.at("events").size() == 1);
    CHECK(cut.at("total") == all.at("total"));
    CHECK(cut.at("leftOut").get<int>() == all.at("total").get<int>() - 1);
    CHECK(cut.at("limit") == 1);
    CHECK(cut.contains("note"));
    CHECK(rig.jobCount() == 0);
}

TEST_CASE("music tools: find_events refuses what it cannot answer, and says what to do",
          "[music][music-n][events]") {
    Rig rig(46);
    std::string m;
    CHECK(rig.refused("audio.find_events", json{{"stem", "nobody"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("drums") != std::string::npos);
    CHECK(rig.refused("audio.find_events", json{{"types", {"explosion"}}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.find_events", json{{"start", 30.0}, {"end", 10.0}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.find_events", json{{"limit", 0}}) == ai::ToolErrorCode::OutOfRange);
    Rig none(47, "noaudio", false, false);
    CHECK(none.refused("audio.find_events", json::object(), &m) == ai::ToolErrorCode::FailedPrecondition);
    CHECK(m.find("audio") != std::string::npos);
}

TEST_CASE("music tools: compare_sections says what changed, what did not, and what it could not measure",
          "[music][music-n][sections]") {
    Rig rig(48);
    rig.analyse();
    const json overview = rig.ok("audio.get_song_overview").result;
    REQUIRE(overview.at("sections").size() >= 3);
    const std::string a = overview.at("sections")[0].at("id");
    const std::string b = overview.at("sections")[1].at("id");

    const json c = rig.ok("audio.compare_sections", json{{"a", a}, {"b", b}}).result;
    CHECK(c.at("a").at("id") == a);
    CHECK(c.at("b").at("id") == b);
    CHECK(c.at("a").contains("start"));
    REQUIRE(c.at("changed").is_array());
    REQUIRE(c.at("unchanged").is_array());
    CHECK(c.at("changed").size() >= 1);
    bool leadEnters = false;
    for (const json& ch : c.at("changed")) {
        CHECK(ch.at("text").get<std::string>().size() > 5);
        if (ch.at("what") == "stem" && ch.at("subject") == "lead" && ch.at("change") == "enters") {
            leadEnters = true;
        }
        if (ch.contains("from")) {
            CHECK(ch.contains("unit"));
            CHECK(ch.contains("ordinaryVariation"));
        }
    }
    CHECK(leadEnters);
    CHECK(c.contains("kind"));
    CHECK(c.contains("source"));
    CHECK(c.at("unavailable").is_array());

    // The same song's first and last section play the same music: little should differ, and what did not is listed.
    const std::string last = overview.at("sections").back().at("id");
    const json same = rig.ok("audio.compare_sections", json{{"a", a}, {"b", last}}).result;
    CHECK(same.at("unchanged").size() >= 1);
    CHECK(same.at("changed").size() < c.at("changed").size() + 1);
    CHECK(rig.jobCount() == 1); // the analysis; the comparison started nothing
}

TEST_CASE("music tools: compare_sections refuses bad ids and no sections, saying what to do", "[music][music-n][sections]") {
    Rig rig(49);
    std::string m;
    CHECK(rig.refused("audio.compare_sections", json{{"a", "s1"}, {"b", "s2"}}, &m) == ai::ToolErrorCode::FailedPrecondition);
    CHECK(m.find("audio.analyze_song") != std::string::npos);
    rig.analyse();
    CHECK(rig.refused("audio.compare_sections", json{{"a", "s1"}, {"b", "s99"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(m.find("s1") != std::string::npos); // names the ones that exist
    CHECK(rig.refused("audio.compare_sections", json{{"a", "s1"}, {"b", "s1"}}, &m) == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.refused("audio.compare_sections", json{{"a", "s1"}}) == ai::ToolErrorCode::InvalidArguments);
}

TEST_CASE("music tools: the timeline can give the mean alone, and a four-minute song at a point a second fits",
          "[music][music-n][timeline][limits]") {
    Rig rig(50);
    const json meanOnly = rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"step", 4.0}, {"values", "mean"}}).result;
    CHECK(meanOnly.at("series")[0].contains("mean"));
    CHECK_FALSE(meanOnly.at("series")[0].contains("max"));
    const json both = rig.ok("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"step", 4.0}}).result;
    CHECK(both.at("series")[0].contains("max")); // the default is unchanged
    CHECK(rig.refused("audio.get_timeline", json{{"sources", {"mix"}}, {"features", {"rms"}}, {"values", "median"}}) ==
          ai::ToolErrorCode::InvalidArguments);

    // maxPoints counts per series now: three series at a point every quarter second for 48 s is 192 each, all kept.
    const json fits = rig.ok("audio.get_timeline", json{{"sources", {"mix", "stem.drums", "stem.bass"}}, {"features", {"rms"}}, {"step", 0.25}}).result;
    CHECK(fits.at("joined").get<int>() == 1);
    CHECK(fits.at("starts").size() == 192);
    // As many points as a four-minute song at one a second: 240 windows for each of 8 series, 1920 in all, not joined.
    const json nine = rig.ok("audio.get_timeline",
                             json{{"sources", {"mix", "stem.drums", "stem.bass", "stem.lead"}},
                                  {"features", {"rms", "onsetRate"}}, {"step", 0.2}, {"values", "mean"}})
                          .result;
    CHECK(nine.at("joined").get<int>() == 1); // 240 windows x 8 series = 1920 points
    CHECK(nine.at("starts").size() == 240);
    // The whole answer has an upper limit: asking for far more joins windows and says so.
    const json many = rig.ok("audio.get_timeline", json{{"sources", {"mix", "stem.drums", "stem.bass", "stem.lead"}},
                                                        {"features", {"rms", "onsetRate", "brightness", "level"}},
                                                        {"step", 0.02}, {"maxPoints", 1000}, {"values", "mean"}}).result;
    CHECK(many.at("joined").get<int>() > 1);
    CHECK(many.contains("joinedNote"));
    const std::size_t points = many.at("starts").size() * many.at("series").size();
    CHECK(points <= 4000);
}

TEST_CASE("music tools: the new reads and the job's parts leave the live policy as the table says",
          "[music][music-n][live]") {
    Rig rig(51, "p", true, true, false, api::ClientKind::Mcp, true);
    for (const char* name : {"audio.find_events", "audio.compare_sections"}) {
        const ai::Tool* t = rig.s->tools().find(name);
        REQUIRE(t != nullptr);
        CHECK(t->definition.annotations.readOnly);
        CHECK(t->definition.annotations.deterministic);
        CHECK_FALSE(t->definition.annotations.mutatesProject);
        // Measured at 30 to 45 ms and 13 ms on a five-minute song with 28 stems: over the 5 ms a frame can spare.
        REQUIRE(t->definition.annotations.liveShow.has_value());
        CHECK(*t->definition.annotations.liveShow == ai::LiveShow::Never);
        CHECK_FALSE(t->definition.annotations.liveShowWhy.empty());
    }
}

TEST_CASE("music tools: how big and how slow the new answers are on a long song with many stems (needs a song folder)",
          "[.music-perf]") {
    const char* dirEnv = std::getenv("AVGEN_MUSIC_PERF_SONG");
    if (dirEnv == nullptr) {
        SKIP("AVGEN_MUSIC_PERF_SONG is not set");
    }
    const fs::path dir = dirEnv;
    json assets = {{"scene", {{"kind", "orb"}}}, {"audio", (dir / "mix.wav").string()}, {"stems", json::array()}};
    int n = 0;
    const char* limitEnv = std::getenv("AVGEN_MUSIC_PERF_STEMS"); // use only this many stems
    const int maxStems = limitEnv != nullptr ? std::atoi(limitEnv) : 1000;
    std::vector<fs::path> stemFiles;
    for (const auto& f : fs::directory_iterator(dir / "stems")) {
        stemFiles.push_back(f.path());
    }
    std::sort(stemFiles.begin(), stemFiles.end());
    for (const fs::path& file : stemFiles) {
        if (n >= maxStems) {
            break;
        }
        if (file.extension() == ".wav") {
            assets["stems"].push_back({{"key", "st" + std::to_string(n++)}, {"label", file.stem().string()},
                                       {"file", file.string()}, {"role", n % 4 == 0 ? "drums" : "synth"}});
        }
    }
    const fs::path pdir = testsupport::processTempDir() / "perf-project";
    fs::create_directories(pdir);
    json p = {{"format", "avgen-project"}, {"version", 4}, {"assets", assets}, {"parameters", json::object()}, {"routes", json::array()}};
    std::ofstream(pdir / "project.json") << p.dump(1);
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    REQUIRE(engine.loadProject(pdir / "project.json").has_value());
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.policy = api::HostPolicy::Authoring;
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = **made;
    s.pump();
    using Clock = std::chrono::steady_clock;
    const auto run = [&](const std::string& tool, const json& args, const char* label) {
        const auto t0 = Clock::now();
        const auto r = s.call(tool, args);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        REQUIRE(r.success);
        WARN(label << ": " << ms << " ms, " << r.result.dump().size() << " bytes");
        return r;
    };
    (void)run("audio.get_song_overview", json::object(), "overview before analysis");
    const auto started = s.call("audio.analyze_song", json::object());
    REQUIRE(started.success);
    if (started.job) {
        const auto t0 = Clock::now();
        REQUIRE(s.call("job.wait", json{{"id", *started.job}, {"timeoutMs", 600000}}).success);
        WARN("analyze_song job: " << std::chrono::duration<double>(Clock::now() - t0).count() << " s");
    }
    const auto ov = run("audio.get_song_overview", json::object(), "overview");
    WARN("overview " << engine.stems().size() << " stems, " << ov.result.at("sections").size() << " sections");
    for (int i = 0; i < 3; ++i) {
        (void)run("audio.find_events", json::object(), "find_events (all)");
    }
    (void)run("audio.compare_sections", json{{"a", "s1"}, {"b", "s2"}}, "compare_sections");
    (void)run("audio.compare_sections", json{{"a", "s1"}, {"b", "s2"}}, "compare_sections");
    json srcs = json::array({"mix"});
    for (const auto& st : engine.stems()) {
        srcs.push_back("stem." + st.source.key);
    }
    (void)run("audio.get_timeline", json{{"sources", srcs}, {"features", {"rms"}}, {"step", 1.0}, {"values", "mean"}}, "timeline rms mean, 1 s");
    (void)run("audio.get_timeline", json{{"sources", srcs}, {"features", {"rms"}}, {"step", 1.0}}, "timeline rms both, 1 s");
}
