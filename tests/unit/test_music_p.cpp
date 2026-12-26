// ADR-3204 package P: the default analysis order and the answers a project stores.
//
// Pieces: section starts given from outside; the stored-answers value (JSON, bounds, hostile input); the choice by the
// ADR's order; the stored beat grid; the providers' step with fake providers; and, through the real tools on a generated
// song, audio.analyze_song's parts, audio.use_analysis (one undo step), the engine reading the stored beats, and every
// way a project must stay what it was when the block is absent, belongs to another song, or is hostile.

#include "ai/music_tools.hpp"
#include "ai/tool_api.hpp"
#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"
#include "analysis/structure.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/song_providers.hpp"
#include "music/calibration.hpp"
#include "music/providers/beat_this_model.hpp"
#include "audio/audio_file.hpp"
#include "music/song_answers.hpp"
#include "music/song_job.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <numbers>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using namespace avgen::music;
using nlohmann::json;
namespace fs = std::filesystem;
namespace prov = avgen::music::providers;
namespace bt = avgen::music::providers::beat_this;

namespace {

constexpr std::uint32_t kRate = 48000;

struct Material {
    std::vector<float> partials;
    float level;
    float brightness;
};
const Material kA{{220.0f, 277.2f, 329.6f, 1760.0f}, 0.30f, 0.15f};
const Material kB{{293.7f, 370.0f, 440.0f, 1760.0f}, 0.55f, 0.85f};

void append(std::vector<float>& out, const Material& m, double seconds, double bpm, float shift) {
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

// A B A, sixteen seconds each, at 120 bpm. `variant` shifts the pitches so each test has a song nobody analysed.
std::vector<float> songSamples(int variant) {
    std::vector<float> mix;
    const float shift = static_cast<float>(variant) * 1.3f;
    append(mix, kA, 16.0, 120.0, shift);
    append(mix, kB, 16.0, 120.0, shift);
    append(mix, kA, 16.0, 120.0, shift);
    return mix;
}

fs::path songFile(int variant) {
    static std::map<int, fs::path> made;
    if (const auto it = made.find(variant); it != made.end()) {
        return it->second;
    }
    const fs::path dir = testsupport::processTempDir() / ("music-p-" + std::to_string(variant));
    fs::create_directories(dir);
    auto file = audio::AudioFile::fromInterleaved(songSamples(variant), 1, kRate);
    REQUIRE(file.writeWav(dir / "mix.wav").has_value());
    return made[variant] = dir / "mix.wav";
}

fs::path writeProject(int variant, const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("music-p-proj-" + name);
    fs::create_directories(dir);
    json p = {{"format", "avgen-project"},
              {"version", 4},
              {"assets", {{"scene", {{"kind", "orb"}}}, {"audio", songFile(variant).string()}}},
              {"parameters", json::object()},
              {"routes", json::array()}};
    std::ofstream(dir / "project.json") << p.dump(1);
    return dir / "project.json";
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// ---- fake providers ----------------------------------------------------------------------------------------------------

struct Counters {
    std::atomic<int> beatThis{0};
    std::atomic<int> apple{0};
};

enum class Mode { Answer, Fail, Timeout, Missing, Cancel };

// Beats every half second, shifted by a quarter second from the engine's, bar lines on every fourth from beat 2.
prov::beat_this::BeatThisResult fakeBeats(double seconds) {
    prov::beat_this::BeatThisResult r;
    for (double t = 0.25; t < seconds - 0.1; t += 0.5) {
        r.beats.push_back(t);
    }
    for (std::size_t i = 2; i < r.beats.size(); i += 4) {
        r.downbeats.push_back(r.beats[i]);
    }
    r.beatsPerBar.value = 4;
    r.beatsPerBar.note = "four bars in five agree";
    r.confidence = 0.9;
    r.model = {"final0", "32", "fake beat_this 1", std::string(64, 'a')};
    return r;
}

prov::apple::AppleAnalysis fakeApple() {
    prov::apple::AppleAnalysis a;
    a.sections = {{0.0, 16.3}, {16.3, 31.7}, {31.7, 48.0}};
    a.keys = {{0.0, 48.0, "A", "minor"}};
    return a;
}

SongProviders makeProviders(Counters& n, Mode beat, Mode apple, std::string version = "v1") {
    SongProviders p;
    const auto outcome = [](Mode m) -> std::optional<prov::Unavailable> {
        switch (m) {
        case Mode::Fail: return prov::Unavailable{"the model crashed", false};
        case Mode::Timeout: return prov::Unavailable{"the Apple music helper timed out after 120 s", false};
        case Mode::Cancel: return prov::Unavailable{"cancelled", true};
        default: return std::nullopt;
        }
    };
    p.beatThis.version = [beat, version]() -> prov::Outcome<std::string> {
        if (beat == Mode::Missing) {
            return prov::unavailable("the Beat This! model is not installed");
        }
        return "bt-" + version;
    };
    p.beatThis.run = [&n, beat, outcome](const audio::AudioFile& f, const prov::RunControl&) -> prov::Outcome<prov::beat_this::BeatThisResult> {
        ++n.beatThis;
        if (const auto bad = outcome(beat)) {
            return std::unexpected(*bad);
        }
        return fakeBeats(f.durationSeconds());
    };
    p.apple.version = [apple, version]() -> prov::Outcome<std::string> {
        if (apple == Mode::Missing) {
            return prov::unavailable("Apple's music analysis needs macOS 27 or later");
        }
        return "ap-" + version;
    };
    p.apple.run = [&n, apple, outcome](const audio::AudioFile&, const prov::RunControl&) -> prov::Outcome<prov::apple::AppleAnalysis> {
        ++n.apple;
        if (const auto bad = outcome(apple)) {
            return std::unexpected(*bad);
        }
        return fakeApple();
    };
    return p;
}

SongAnswers sampleAnswers() {
    SongAnswers a;
    a.song = std::string(32, 'c');
    a.durationSeconds = 48.0;
    StoredBeats b;
    b.from = {"beat-this", "v", 0.9, "basis"};
    for (double t = 0.25; t < 47.0; t += 0.5) {
        b.times.push_back(t);
    }
    for (std::size_t i = 2; i < b.times.size(); i += 4) {
        b.downbeats.push_back(b.times[i]);
    }
    b.bpm = 120.0;
    b.beatsPerBar = 4;
    b.beatsPerBarNote = "ok";
    a.beats.value = b;
    StoredSections s;
    s.from = {"apple", "v", 0.5, "basis"};
    s.list = {{"intro", "", 0.0, 16.3, 0.5, 1.0, -1, 0, 0.3, 0.2}, {"chorus", "Big", 16.3, 48.0, 0.4, 0.8, 0, 0, 0.9, 0.7}};
    a.sections.value = s;
    StoredKey k;
    k.from = {"apple", "v", 0.85, "basis"};
    k.ranges = {{0.0, 20.0, 9, true}, {20.0, 48.0, 0, false}};
    k.alternatives = {{0, false, "relative"}};
    a.key.value = k;
    return a;
}

// A session as Studio has it, with fake providers installed on the engine.
struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    Counters counters;
    fs::path project;

    Rig(int variant, const std::string& name, Mode beat = Mode::Answer, Mode apple = Mode::Answer, bool open = true) {
        engine.setSongProviders(makeProviders(counters, beat, apple));
        project = writeProject(variant, name);
        if (open) {
            REQUIRE(engine.loadProject(project).has_value());
        }
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.policy = api::HostPolicy::Authoring;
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
    json ok(const std::string& tool, const json& args = json::object()) {
        auto r = call(tool, args);
        INFO(tool << " " << (r.error ? r.error->message : std::string()));
        REQUIRE(r.success);
        return r.result;
    }
    json analyse() {
        auto r = call("audio.analyze_song");
        REQUIRE(r.success);
        if (r.job.has_value()) {
            const auto done = s->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 240000}});
            REQUIRE(done.success);
            REQUIRE(done.result.at("state") == "succeeded");
            return done.result.at("result");
        }
        return r.result;
    }
    std::string code(const api::CallResult& r) { return r.error ? ai::toolErrorCodeName(r.error->code) : "none"; }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
};

} // namespace

// ---- 1. section starts given from outside ----------------------------------------------------------------------------------

TEST_CASE("sections over given starts keep the given times and drop the unusable ones", "[music-p][structure]") {
    auto file = audio::AudioFile::fromInterleaved(songSamples(41), 1, kRate);
    const auto track = analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{});
    analysis::StructureConfig config;
    // Under a second from 0, a repeat, a time outside the song and one that is not a number are all dropped.
    config.boundaries = {31.7, 0.4, 16.3, 16.3, 900.0, std::numeric_limits<double>::quiet_NaN()};
    auto s = analysis::detectStructure(track, config);
    REQUIRE(s.has_value());
    REQUIRE(s->sections.size() == 3);
    CHECK(s->sections[0].startSeconds == 0.0);
    CHECK(s->sections[1].startSeconds == 16.3); // exact, not snapped to a beat
    CHECK(s->sections[2].startSeconds == 31.7);
    CHECK(s->sections[1].endSeconds == 31.7);
    CHECK(s->validate().has_value());
    // The start's confidence is the novelty at the nearest beat.
    const auto& beats = s->beatTimes;
    const auto nearest = [&](double t) {
        std::size_t best = 0;
        for (std::size_t i = 0; i < beats.size(); ++i) {
            if (std::fabs(beats[i] - t) < std::fabs(beats[best] - t)) {
                best = i;
            }
        }
        return best;
    };
    CHECK(s->sections[1].startConfidence == std::clamp(s->novelty[nearest(16.3)], 0.0f, 1.0f));
    CHECK(s->sections[2].startConfidence == std::clamp(s->novelty[nearest(31.7)], 0.0f, 1.0f));
    // Features are still the engine's: energy is measured per section.
    CHECK(s->sections[1].energy != s->sections[0].energy);
}

TEST_CASE("with no starts given the detector's answer is exactly what it was", "[music-p][structure]") {
    auto file = audio::AudioFile::fromInterleaved(songSamples(42), 1, kRate);
    const auto track = analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{});
    analysis::StructureConfig empty;
    empty.boundaries = {};
    auto a = analysis::detectStructure(track);
    auto b = analysis::detectStructure(track, empty);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    REQUIRE(a->sections.size() == b->sections.size());
    for (std::size_t i = 0; i < a->sections.size(); ++i) {
        const auto& x = a->sections[i];
        const auto& y = b->sections[i];
        CHECK(std::memcmp(&x.startSeconds, &y.startSeconds, sizeof(double)) == 0);
        CHECK(std::memcmp(&x.endSeconds, &y.endSeconds, sizeof(double)) == 0);
        CHECK(x.startConfidence == y.startConfidence);
        CHECK(x.endConfidence == y.endConfidence);
        CHECK(x.energy == y.energy);
        CHECK(x.density == y.density);
        CHECK(x.repetitionGroup == y.repetitionGroup);
        CHECK(x.function == y.function);
    }
    CHECK(a->novelty == b->novelty);
}

TEST_CASE("the starts are part of the sections' cache key, and an empty list leaves the old key", "[music-p][structure]") {
    const fs::path dir = testsupport::processTempDir() / "music-p-cache-key";
    fs::remove_all(dir);
    analysis::AnalysisCache cache(dir);
    auto file = audio::AudioFile::fromInterleaved(songSamples(43), 1, kRate);
    auto track = std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{}));
    const Hash128 key = analysis::mixKey(file, analysis::AnalyzerConfig{}, analysis::BeatTrackerConfig{});
    analysis::StructureConfig given;
    given.boundaries = {16.3, 31.7};
    CHECK_FALSE(cachedSections(key, cache, given).has_value());
    const auto plain = detectSections(track, key, cache);
    CHECK_FALSE(cachedSections(key, cache, given).has_value()); // the plain answer is not the given one
    const auto over = detectSections(track, key, cache, {}, given);
    REQUIRE(over.structure.has_value());
    CHECK(over.structure->sections.size() == 3);
    const auto stored = cachedSections(key, cache, given);
    REQUIRE(stored.has_value());
    CHECK(stored->structure->sections[1].startSeconds == 16.3);
    // And the plain one is still the plain one.
    const auto again = cachedSections(key, cache);
    REQUIRE(again.has_value());
    CHECK(again->structure->sections.size() == plain.structure->sections.size());
}

// ---- 2. the stored answers --------------------------------------------------------------------------------------------------

TEST_CASE("the stored block reads back exactly what it writes, text and numbers", "[music-p][answers]") {
    const SongAnswers a = sampleAnswers();
    const json j = a.toJson();
    auto strict = SongAnswers::fromJson(j);
    INFO((strict ? std::string() : strict.error().message));
    REQUIRE(strict.has_value());
    CHECK(*strict == a);
    // Through text, as a save and a reload do.
    const json reparsed = json::parse(j.dump());
    auto again = SongAnswers::fromJson(reparsed);
    REQUIRE(again.has_value());
    CHECK(*again == a);
    CHECK(again->toJson().dump() == j.dump());
    std::vector<std::string> problems;
    auto lenient = SongAnswers::fromJsonLenient(reparsed, problems);
    REQUIRE(lenient.has_value());
    CHECK(*lenient == a);
    CHECK(problems.empty());
}

TEST_CASE("an answer with no value keeps its reason", "[music-p][answers]") {
    SongAnswers a = sampleAnswers();
    a.key = {};
    a.key.reason = "the engine found no clear key";
    a.sections = {};
    a.sections.reason = "too few beats";
    auto back = SongAnswers::fromJson(json::parse(a.toJson().dump()));
    REQUIRE(back.has_value());
    CHECK(*back == a);
}

TEST_CASE("hostile blocks are refused strictly, and never crash or throw in the lenient load", "[music-p][answers][security]") {
    const json good = sampleAnswers().toJson();
    const auto mutate = [&](const std::function<void(json&)>& f) {
        json j = good;
        f(j);
        return j;
    };
    std::vector<json> bad;
    bad.push_back(json(5));
    bad.push_back(json::array());
    bad.push_back(mutate([](json& j) { j["song"] = "xyz"; }));
    bad.push_back(mutate([](json& j) { j["song"] = std::string(32, 'G'); }));
    bad.push_back(mutate([](json& j) { j["durationSeconds"] = -1; }));
    bad.push_back(mutate([](json& j) { j["durationSeconds"] = "long"; }));
    bad.push_back(mutate([](json& j) { j["beats"]["times"][3] = 1.0; }));                              // not ascending
    bad.push_back(mutate([](json& j) { j["beats"]["times"][3] = 99999.0; }));                          // outside the song
    bad.push_back(mutate([](json& j) { j["beats"]["times"][3] = std::numeric_limits<double>::infinity(); }));
    bad.push_back(mutate([](json& j) { j["beats"]["times"][3] = "x"; }));
    bad.push_back(mutate([](json& j) { j["beats"]["times"] = 7; }));
    bad.push_back(mutate([](json& j) { j["beats"]["bpm"] = 0; }));
    bad.push_back(mutate([](json& j) { j["beats"]["beatsPerBar"] = 400; }));
    bad.push_back(mutate([](json& j) { j["beats"]["confidence"] = 7; }));
    bad.push_back(mutate([](json& j) { j["beats"]["source"] = std::string(5000, 'x'); }));
    bad.push_back(mutate([](json& j) { j["beats"]["downbeats"][1] = -3.0; }));
    bad.push_back(mutate([](json& j) { j["sections"]["list"][0]["function"] = "nonsense"; }));
    bad.push_back(mutate([](json& j) { j["sections"]["list"][1]["start"] = 5.0; }));                 // overlaps
    bad.push_back(mutate([](json& j) { j["sections"]["list"][0]["energy"] = 3; }));
    bad.push_back(mutate([](json& j) { j["sections"]["list"] = json::array(); }));
    bad.push_back(mutate([](json& j) { j["key"]["ranges"][0]["tonic"] = "H"; }));
    bad.push_back(mutate([](json& j) { j["key"]["ranges"][0]["mode"] = "dorian"; }));
    bad.push_back(mutate([](json& j) { j["key"]["ranges"][1]["end"] = 1e9; }));
    bad.push_back(mutate([](json& j) { j["key"] = json::array(); }));
    // The lenient load ignores a key it does not know, and a part that is simply absent; strict refuses both.
    std::vector<json> strictOnly;
    strictOnly.push_back(mutate([](json& j) { j["extra"] = 1; }));
    strictOnly.push_back(mutate([](json& j) { j.erase("beats"); }));
    // Far more beats than a block may hold.
    bad.push_back(mutate([](json& j) {
        json many = json::array();
        for (int i = 0; i < 150000; ++i) {
            many.push_back(i * 0.0003);
        }
        j["beats"]["times"] = many;
        j["durationSeconds"] = 100000.0;
    }));
    for (const json& j : bad) {
        INFO(j.dump().substr(0, 200));
        CHECK_FALSE(SongAnswers::fromJson(j).has_value());
        std::vector<std::string> problems;
        std::optional<SongAnswers> got;
        REQUIRE_NOTHROW(got = SongAnswers::fromJsonLenient(j, problems));
        // Whatever it kept is valid, and whatever it dropped is said.
        if (got) {
            CHECK(SongAnswers::fromJson(got->toJson()).has_value());
        }
        CHECK_FALSE(problems.empty());
    }
    for (const json& j : strictOnly) {
        CHECK_FALSE(SongAnswers::fromJson(j).has_value());
        std::vector<std::string> problems;
        REQUIRE_NOTHROW((void)SongAnswers::fromJsonLenient(j, problems));
    }
    // A bad part leaves the other two standing.
    std::vector<std::string> problems;
    const auto got = SongAnswers::fromJsonLenient(mutate([](json& j) { j["beats"]["times"][3] = 1.0; }), problems);
    REQUIRE(got.has_value());
    CHECK_FALSE(got->beats.value.has_value());
    CHECK_FALSE(got->beats.reason.empty());
    INFO((problems.empty() ? std::string("no problems") : problems.front()));
    CHECK(got->sections.value.has_value());
    CHECK(got->key.value.has_value());
}

// ---- the choice -------------------------------------------------------------------------------------------------------------

namespace {

ChooseInputs baseInputs() {
    ChooseInputs in;
    in.song = std::string(32, 'd');
    in.durationSeconds = 48.0;
    in.engine.version = "engine test";
    in.engine.beats.tempoBpm = 120.0f;
    in.engine.beats.confidence = 0.7f;
    for (double t = 0.5; t < 47.0; t += 0.5) {
        in.engine.beats.beatTimes.push_back(t);
    }
    analysis::SongStructure st;
    st.durationSeconds = 48.0;
    analysis::SongSection a;
    a.startSeconds = 0.0;
    a.endSeconds = 20.0;
    a.startConfidence = 1.0f;
    analysis::SongSection b;
    b.startSeconds = 20.0;
    b.endSeconds = 48.0;
    b.startConfidence = 0.6f;
    st.sections = {a, b};
    in.engine.sections = st;
    StoredKey k;
    k.from = {"engine", "engine test", 0.4, "the pitches"};
    k.ranges = {{0.0, 48.0, 9, true}};
    in.engine.key = k;
    return in;
}

} // namespace

TEST_CASE("the choice follows the ADR's order: Beat This! then the engine for beats, Apple then the engine for the rest",
          "[music-p][choose]") {
    auto in = baseInputs();
    in.beatThis = fakeBeats(48.0);
    in.beatThisVersion = "bt";
    in.apple = fakeApple();
    in.appleVersion = "ap";
    analysis::SongStructure over = *in.engine.sections;
    over.sections[1].startSeconds = 16.3;
    over.sections[0].endSeconds = 16.3;
    in.sectionsOverApple = over;
    const Chosen c = chooseAnswers(in);
    REQUIRE(c.answers.beats.value.has_value());
    CHECK(c.answers.beats.value->from.source == "beat-this");
    CHECK(c.answers.beats.value->beatsPerBar == 4);
    CHECK(c.answers.beats.value->from.confidence == 0.9);
    REQUIRE(c.answers.sections.value.has_value());
    CHECK(c.answers.sections.value->from.source == "apple");
    CHECK(c.answers.sections.value->list[1].start == 16.3);
    REQUIRE(c.answers.key.value.has_value());
    CHECK(c.answers.key.value->from.source == "apple");
    CHECK(c.answers.key.value->from.confidence == music::kAppleKeyAgreed); // the engine's reading agrees (A minor)
    // Apple's beats are never used, and the answer says so.
    const bool saidSo = std::any_of(c.passedOver.begin(), c.passedOver.end(),
                                    [](const PassedOver& p) { return p.part == "beats" && p.source == "apple"; });
    CHECK(saidSo);
    // The value is storable as it is.
    CHECK(SongAnswers::fromJson(c.answers.toJson()).has_value());
}

TEST_CASE("a key Apple names that the engine does not is 0.6 and carries the engine's reading as an alternative",
          "[music-p][choose]") {
    auto in = baseInputs();
    in.apple = fakeApple();
    (*in.apple)->keys = {{0.0, 48.0, "C", "major"}};
    in.appleVersion = "ap";
    const Chosen c = chooseAnswers(in);
    REQUIRE(c.answers.key.value.has_value());
    CHECK(c.answers.key.value->from.confidence == music::kAppleKeyAlone);
    REQUIRE_FALSE(c.answers.key.value->alternatives.empty());
    CHECK(c.answers.key.value->alternatives[0].tonic == 9);
}

TEST_CASE("a provider that is missing, failed, timed out, cancelled or found nothing is passed over with its reason",
          "[music-p][choose]") {
    struct Case {
        const char* name;
        prov::Unavailable why;
    };
    for (const Case& c : {Case{"missing", {"the Beat This! model is not installed", false}},
                          Case{"failed", {"the model crashed", false}},
                          Case{"timed out", {"the Apple music helper timed out after 120 s", false}},
                          Case{"cancelled", {"cancelled", true}}}) {
        INFO(c.name);
        auto in = baseInputs();
        in.beatThis = std::unexpected(c.why);
        in.apple = std::unexpected(c.why);
        const Chosen chosen = chooseAnswers(in);
        // The engine answers every part.
        CHECK(chosen.answers.beats.value->from.source == "engine");
        CHECK(chosen.answers.sections.value->from.source == "engine");
        CHECK(chosen.answers.key.value->from.source == "engine");
        CHECK(chosen.answers.beats.value->beatsPerBar == std::nullopt);
        CHECK_FALSE(chosen.answers.beats.value->beatsPerBarNote.empty());
        for (const char* part : {"beats", "sections", "key"}) {
            const bool said = std::any_of(chosen.passedOver.begin(), chosen.passedOver.end(), [&](const PassedOver& p) {
                return p.part == part && !p.reason.empty() && (p.source == "beat-this" || p.source == "apple");
            });
            CHECK(said);
        }
    }
    // Found nothing: a model with too few beats, an Apple with one section and no key.
    auto in = baseInputs();
    prov::beat_this::BeatThisResult few;
    few.beats = {1.0, 1.5, 2.0};
    in.beatThis = few;
    prov::apple::AppleAnalysis empty;
    empty.sections = {{0.0, 48.0}};
    in.apple = empty;
    const Chosen chosen = chooseAnswers(in);
    CHECK(chosen.answers.beats.value->from.source == "engine");
    CHECK(chosen.answers.sections.value->from.source == "engine");
    CHECK(chosen.answers.key.value->from.source == "engine");
}

TEST_CASE("the stored tempo is not rounded to the model's 20 ms frames", "[music-p][choose]") {
    for (const double bpm : {124.0, 210.0, 72.0}) {
        auto in = baseInputs();
        in.durationSeconds = 120.0;
        prov::beat_this::BeatThisResult r;
        for (int i = 0; i * 60.0 / bpm < 119.0; ++i) {
            if (i % 31 != 30) { // a missed beat now and then
                r.beats.push_back(std::round(i * 60.0 / bpm * 50.0) / 50.0);
            }
        }
        r.confidence = 0.9;
        in.beatThis = r;
        const auto chosen = chooseAnswers(in);
        REQUIRE(chosen.answers.beats.value.has_value());
        CHECK(std::fabs(chosen.answers.beats.value->bpm - bpm) < 0.3);
    }
}

TEST_CASE("a bar count of 2 is not used, and a count of 3 or more is", "[music-p][choose]") {
    auto in = baseInputs();
    in.beatThis = fakeBeats(48.0);
    in.beatThis->value().beatsPerBar.value = 2;
    CHECK(chooseAnswers(in).answers.beats.value->beatsPerBar == std::nullopt);
    in.beatThis->value().beatsPerBar.value = 3;
    CHECK(chooseAnswers(in).answers.beats.value->beatsPerBar == 3);
    in.beatThis->value().beatsPerBar.value = std::nullopt;
    const auto b = chooseAnswers(in).answers.beats;
    CHECK(b.value->beatsPerBar == std::nullopt);
    CHECK(b.value->beatsPerBarNote.find("4 is assumed") != std::string::npos);
}

TEST_CASE("with nothing to say an answer is a reason, not a made-up value", "[music-p][choose]") {
    ChooseInputs in;
    in.song = std::string(32, 'e');
    in.durationSeconds = 48.0;
    in.engine.sectionsReason = "too few beats";
    in.engine.keyReason = "no pitched sound";
    const Chosen c = chooseAnswers(in);
    CHECK_FALSE(c.answers.beats.value.has_value());
    CHECK_FALSE(c.answers.sections.value.has_value());
    CHECK(c.answers.sections.reason == "too few beats");
    CHECK(c.answers.key.reason == "no pitched sound");
    CHECK(SongAnswers::fromJson(c.answers.toJson()).has_value());
}

// ---- the stored grid --------------------------------------------------------------------------------------------------------

TEST_CASE("the stored grid's downbeat is the commonest bar-line phase, with its share as the confidence", "[music-p][grid]") {
    auto file = audio::AudioFile::fromInterleaved(songSamples(44), 1, kRate);
    const auto track = analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{});
    const auto& cfg = track.config();
    const float binHz = static_cast<float>(cfg.sampleRate) / static_cast<float>(cfg.windowSize);
    StoredBeats b = sampleAnswers().beats.value.value();
    b.beatsPerBar = 4;
    // Bar lines on beats 2, 6, 10, ... except one stray at phase 1: 1 in N disagrees.
    b.downbeats.clear();
    for (std::size_t i = 2; i < b.times.size(); i += 4) {
        b.downbeats.push_back(b.times[i]);
    }
    const std::size_t n = b.downbeats.size();
    b.downbeats[3] = b.times[13];
    const StoredGrid g = gridFromStoredBeats(b, track.frames(), binHz);
    CHECK(g.beats.beatTimes == b.times);
    CHECK(g.beatsPerBar == 4);
    CHECK(g.meter.valid);
    CHECK(g.meter.downbeat == 2);
    CHECK(g.meter.downbeatConfidence == static_cast<float>(n - 1) / static_cast<float>(n));
    // Three beats a bar: phases are mod 3.
    b.beatsPerBar = 3;
    b.downbeats.clear();
    for (std::size_t i = 1; i < b.times.size(); i += 3) {
        b.downbeats.push_back(b.times[i]);
    }
    const StoredGrid g3 = gridFromStoredBeats(b, track.frames(), binHz);
    CHECK(g3.beatsPerBar == 3);
    CHECK(g3.meter.downbeat == 1);
    // Beats per bar unknown: the engine's estimate stands and no count is claimed.
    b.beatsPerBar.reset();
    const StoredGrid gu = gridFromStoredBeats(b, track.frames(), binHz);
    CHECK(gu.beatsPerBar == 0);
    CHECK(gu.meter == analysis::estimateMeter(track.frames(), b.times, binHz, 4));
}

// ---- 3. the providers' step -------------------------------------------------------------------------------------------------

namespace {

struct JobRig {
    fs::path dir;
    analysis::AnalysisCache cache;
    audio::AudioFile fileHolder = audio::AudioFile::fromInterleaved(std::vector<float>{0.0f}, 1, kRate);
    std::shared_ptr<const audio::AudioFile> audio;
    std::shared_ptr<const analysis::AnalysisTrack> track;
    Hash128 key;
    Hash128 songHash;
    explicit JobRig(int variant, const std::string& name)
        : dir(testsupport::processTempDir() / ("music-p-job-" + name)), cache((fs::remove_all(dir), dir)) {
        fileHolder = audio::AudioFile::fromInterleaved(songSamples(variant), 1, kRate);
        audio = std::make_shared<audio::AudioFile>(audio::AudioFile::fromInterleaved(songSamples(variant), 1, kRate));
        track = std::make_shared<const analysis::AnalysisTrack>(analysis::AnalysisTrack::analyze(*audio, analysis::AnalyzerConfig{}));
        key = analysis::mixKey(*audio, analysis::AnalyzerConfig{}, analysis::BeatTrackerConfig{});
        songHash = analysis::songContentHash(*audio);
    }
    ai::SongJobInput input(const SongProviders& p) const {
        ai::SongJobInput in;
        in.track = track;
        in.trackKey = key;
        in.audio = audio;
        in.songHash = songHash;
        in.providers = p;
        in.engineVersion = "engine test";
        return in;
    }
};

json partOf(const ai::SectionsJobResult& r, const char* part) { return r.value.at("parts").at(part); }

} // namespace

TEST_CASE("a provider's answer is kept by the song's hash and version: the second job asks nobody", "[music-p][providers]") {
    JobRig rig(51, "kept");
    Counters n;
    const SongProviders p = makeProviders(n, Mode::Answer, Mode::Answer);
    const auto first = ai::runSongJob(rig.input(p), rig.cache, [] { return false; }, {});
    CHECK(n.beatThis == 1);
    CHECK(n.apple == 1);
    CHECK(partOf(first, "beats").at("source") == "beat-this");
    CHECK(partOf(first, "beats").at("state") == "done");
    CHECK(partOf(first, "sections").at("source") == "apple");
    CHECK(partOf(first, "key").at("source") == "apple");
    const auto second = ai::runSongJob(rig.input(p), rig.cache, [] { return false; }, {});
    CHECK(n.beatThis == 1);
    CHECK(n.apple == 1);
    CHECK(partOf(second, "beats").at("state") == "cached");
    CHECK(partOf(second, "sections").at("state") == "cached");
    CHECK(partOf(second, "beats").at("source") == "beat-this");
    // Another version of a provider is another answer.
    const SongProviders newer = makeProviders(n, Mode::Answer, Mode::Answer, "v2");
    (void)ai::runSongJob(rig.input(newer), rig.cache, [] { return false; }, {});
    CHECK(n.beatThis == 2);
    CHECK(n.apple == 2);
}

TEST_CASE("a failure, a timeout or a cancel is never kept, and the next job asks again", "[music-p][providers]") {
    JobRig rig(52, "failures");
    for (const Mode bad : {Mode::Fail, Mode::Timeout}) {
        Counters n;
        const SongProviders p = makeProviders(n, bad, bad);
        const auto r = ai::runSongJob(rig.input(p), rig.cache, [] { return false; }, {});
        CHECK(n.beatThis == 1);
        CHECK(n.apple == 1);
        CHECK(partOf(r, "beats").at("source") == "engine");
        CHECK(partOf(r, "sections").at("source") == "engine");
        const json passed = partOf(r, "beats").at("passedOver");
        REQUIRE_FALSE(passed.empty());
        const bool reasoned = std::any_of(passed.begin(), passed.end(), [](const json& x) {
            return x.at("source") == "beat-this" && !x.at("reason").get<std::string>().empty();
        });
        CHECK(reasoned);
        // Asking again runs them again: nothing was kept.
        (void)ai::runSongJob(rig.input(p), rig.cache, [] { return false; }, {});
        CHECK(n.beatThis == 2);
        CHECK(n.apple == 2);
    }
    // A provider that cannot answer here is not run, and says why.
    Counters n;
    const SongProviders missing = makeProviders(n, Mode::Missing, Mode::Missing);
    const auto r = ai::runSongJob(rig.input(missing), rig.cache, [] { return false; }, {});
    CHECK(n.beatThis == 0);
    CHECK(n.apple == 0);
    const json passed = partOf(r, "key").at("passedOver");
    REQUIRE_FALSE(passed.empty());
    CHECK(passed[0].at("reason").get<std::string>().find("macOS 27") != std::string::npos);
}

TEST_CASE("a cancelled job stops, stores no provider answer and reports cancelled", "[music-p][providers]") {
    JobRig rig(53, "cancel");
    Counters n;
    const SongProviders p = makeProviders(n, Mode::Cancel, Mode::Answer);
    const auto r = ai::runSongJob(rig.input(p), rig.cache, [] { return false; }, {});
    CHECK(r.cancelled);
    CHECK(n.apple == 0); // stopped before the next provider
    // A job whose own flag is set before it starts runs no provider.
    Counters m;
    const SongProviders q = makeProviders(m, Mode::Answer, Mode::Answer);
    const auto r2 = ai::runSongJob(rig.input(q), rig.cache, [] { return true; }, {});
    CHECK(r2.cancelled);
    CHECK(m.beatThis == 0);
    CHECK(m.apple == 0);
}

// ---- 4 and 5: the tools and the engine --------------------------------------------------------------------------------------

TEST_CASE("analyze_song says which source answered each part and why another did not, and is cached only when nothing is left to try",
          "[music-p][tools]") {
    Rig rig(61, "parts");
    const json first = rig.analyse();
    const json parts = first.at("parts");
    CHECK(parts.at("beats").at("source") == "beat-this");
    CHECK(parts.at("sections").at("source") == "apple");
    CHECK(parts.at("key").at("source") == "apple");
    CHECK(rig.counters.beatThis == 1);
    CHECK(rig.counters.apple == 1);
    // Nothing is left to try: cached, and nobody is asked again.
    const auto again = rig.call("audio.analyze_song");
    REQUIRE(again.success);
    CHECK_FALSE(again.job.has_value());
    CHECK(again.result.at("cached") == true);
    CHECK(rig.counters.beatThis == 1);
    CHECK(rig.counters.apple == 1);
    // The project is unchanged by all of it.
    CHECK_FALSE(rig.engine.songAnalysis().has_value());

    // A provider that failed has something left to try: not cached, a job starts, the reason is told.
    Rig failing(62, "failing", Mode::Fail, Mode::Timeout);
    const json r = failing.analyse();
    CHECK(r.at("parts").at("beats").at("source") == "engine");
    const auto next = failing.call("audio.analyze_song");
    REQUIRE(next.success);
    CHECK(next.job.has_value());
    CHECK(next.result.at("cached") == false);

    // A provider that cannot answer here leaves nothing to try: cached.
    Rig absent(63, "absent", Mode::Missing, Mode::Missing);
    (void)absent.analyse();
    const auto done = absent.call("audio.analyze_song");
    REQUIRE(done.success);
    CHECK_FALSE(done.job.has_value());
    CHECK(done.result.at("cached") == true);
}

TEST_CASE("use_analysis refuses plainly before analyze_song, then stores the choice as one undo step", "[music-p][tools][undo]") {
    Rig rig(64, "use");
    const auto early = rig.call("audio.use_analysis");
    CHECK_FALSE(early.success);
    CHECK(rig.code(early) == "FAILED_PRECONDITION");
    REQUIRE(early.error.has_value());
    CHECK(early.error->message.find("audio.analyze_song") != std::string::npos);
    CHECK_FALSE(rig.engine.songAnalysis().has_value());

    (void)rig.analyse();
    const json oldGrid = json(rig.engine.beatGrid().beats.beatTimes);
    const float oldTempo = rig.engine.beatGrid().beats.tempoBpm;
    const analysis::Meter oldMeter = rig.engine.meter();
    const json r = rig.ok("audio.use_analysis");
    CHECK(r.at("applied") == true);
    CHECK(r.at("sources").at("beats") == "beat-this");
    CHECK(r.at("before").at("beatsFrom").get<std::string>().find("not stored") != std::string::npos);
    CHECK(r.at("now").at("beatsFrom") == "stored (beat-this)");
    REQUIRE(rig.engine.songAnalysis().has_value());
    CHECK(rig.engine.beatGrid().stored == "beat-this");
    CHECK(rig.engine.beatGrid().beats.beatTimes != rig.engine.track()->beats().beatTimes);
    CHECK(rig.engine.meter().beatsPerBar == 4);
    CHECK(rig.engine.beatGrid().beatsPerBar == 4);

    // Calling it again changes nothing and makes no second step.
    const json again = rig.ok("audio.use_analysis");
    CHECK(again.at("applied") == false);

    // One undo puts the old grid back exactly.
    REQUIRE(rig.undo());
    CHECK_FALSE(rig.engine.songAnalysis().has_value());
    CHECK(json(rig.engine.beatGrid().beats.beatTimes) == oldGrid);
    CHECK(rig.engine.beatGrid().beats.tempoBpm == oldTempo);
    CHECK(rig.engine.meter() == oldMeter);
    CHECK(rig.engine.beatGrid().stored.empty());
}

TEST_CASE("play, seek and offline evaluation read the same beats from a stored grid", "[music-p][engine]") {
    Rig rig(65, "same");
    (void)rig.analyse();
    (void)rig.ok("audio.use_analysis");
    app::Engine& e = rig.engine;
    const auto frame = [&](long long k, double fps) {
        e.update(FrameTime{static_cast<double>(k) / fps, k == 0 ? 0.0 : 1.0 / fps, static_cast<std::uint64_t>(k)});
    };
    std::vector<double> played;
    for (long long k = 0; k < 300; ++k) {
        frame(k, 30.0);
        played.push_back(static_cast<double>(e.signals().value(*e.signals().find("audio.beatPhase"))));
    }
    // A second engine over the same project jumps straight to frame 250: the same value, because the clock is a pure
    // function of the stored grid.
    app::Engine other{app::EngineMode::Offline};
    other.setSongProviders({});
    // Save and reopen the stored block into it.
    const fs::path out = testsupport::processTempDir() / "music-p-same.json";
    REQUIRE(e.saveProject(out).has_value());
    REQUIRE(other.loadProject(out).has_value());
    REQUIRE(other.songAnalysisForLoadedSong() != nullptr);
    CHECK(other.beatGrid().beats.beatTimes == e.beatGrid().beats.beatTimes);
    CHECK(other.meter() == e.meter());
    other.update(FrameTime{250.0 / 30.0, 1.0 / 30.0, 250});
    CHECK(static_cast<double>(other.signals().value(*other.signals().find("audio.beatPhase"))) == played[250]);
}

TEST_CASE("a project with no block saves identically and has the identical grid and meter", "[music-p][engine]") {
    Rig rig(66, "plain");
    const fs::path a = testsupport::processTempDir() / "music-p-plain-a.json";
    const fs::path b = testsupport::processTempDir() / "music-p-plain-b.json";
    REQUIRE(rig.engine.saveProject(a).has_value());
    CHECK(readFile(a).find("songAnalysis") == std::string::npos);
    CHECK(rig.engine.beatGrid().stored.empty());
    CHECK(rig.engine.beatGrid().beats == rig.engine.track()->beats());
    CHECK(rig.engine.beatGrid().meter == rig.engine.track()->meterEstimate());
    CHECK(rig.engine.meter().beatsPerBar == 4);
    (void)rig.analyse(); // analysing alone changes nothing in the project
    REQUIRE(rig.engine.saveProject(b).has_value());
    CHECK(readFile(a) == readFile(b));
    // A new project forgets any block.
    (void)rig.ok("audio.use_analysis");
    REQUIRE(rig.engine.songAnalysis().has_value());
    rig.engine.newProject();
    CHECK_FALSE(rig.engine.songAnalysis().has_value());
}

TEST_CASE("a project opened with the block where neither provider exists reads the same grid, meter, sections and key",
          "[music-p][engine]") {
    Rig rig(67, "nodeps");
    (void)rig.analyse();
    (void)rig.ok("audio.use_analysis");
    const fs::path saved = testsupport::processTempDir() / "music-p-nodeps.json";
    REQUIRE(rig.engine.saveProject(saved).has_value());
    const json sectionsBefore = rig.ok("audio.get_song_overview").at("sections");
    const json keyBefore = rig.ok("audio.get_song_overview").at("key");

    app::Engine bare{app::EngineMode::Offline}; // no providers, an empty cache is not needed: the answers are in the file
    api::LocalHost host(bare);
    REQUIRE(bare.loadProject(saved).has_value());
    CHECK(bare.beatGrid().beats == rig.engine.beatGrid().beats);
    CHECK(bare.beatGrid().meter == rig.engine.beatGrid().meter);
    CHECK(bare.meter() == rig.engine.meter());
    CHECK(bare.beatGrid().stored == "beat-this");
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    (*made)->pump();
    const auto overview = (*made)->call("audio.get_song_overview");
    INFO((overview.error ? overview.error->message : std::string()));
    REQUIRE(overview.success);
    CHECK(overview.result.at("sections") == sectionsBefore);
    CHECK(overview.result.at("key").at("value") == keyBefore.at("value"));
    CHECK(overview.result.at("storedAnalysis").at("forThisSong") == true);
    CHECK(overview.result.at("sectionsFrom") == "stored");
    CHECK(overview.result.at("beatsPerBar").at("assumed") == false);
}

TEST_CASE("a block for another song is ignored", "[music-p][engine]") {
    Rig rig(68, "mine");
    (void)rig.analyse();
    (void)rig.ok("audio.use_analysis");
    const fs::path saved = testsupport::processTempDir() / "music-p-other.json";
    REQUIRE(rig.engine.saveProject(saved).has_value());
    json doc = json::parse(readFile(saved));
    // Point the project at a different song and keep the block.
    doc["assets"]["audio"] = songFile(69).string();
    std::ofstream(saved) << doc.dump(1);
    Rig other(69, "theirs", Mode::Answer, Mode::Answer, false);
    REQUIRE(other.engine.loadProject(saved).has_value());
    REQUIRE(other.engine.songAnalysis().has_value());
    CHECK(other.engine.songAnalysisForLoadedSong() == nullptr);
    CHECK(other.engine.beatGrid().stored.empty());
    CHECK(other.engine.beatGrid().beats == other.engine.track()->beats());
}

TEST_CASE("a hostile block in a project file never fails the load and leaves the analysed grid", "[music-p][engine][security]") {
    Rig rig(70, "hostile");
    (void)rig.analyse();
    (void)rig.ok("audio.use_analysis");
    const fs::path saved = testsupport::processTempDir() / "music-p-hostile.json";
    REQUIRE(rig.engine.saveProject(saved).has_value());
    const json good = json::parse(readFile(saved));
    for (const json& bad : {json("x"), json(7), json::array({1, 2}), json::object({{"song", 5}}),
                            json::object({{"song", std::string(32, 'a')}, {"durationSeconds", 1e300}})}) {
        json doc = good;
        doc["songAnalysis"] = bad;
        std::ofstream(saved) << doc.dump(1);
        app::Engine e{app::EngineMode::Offline};
        REQUIRE(e.loadProject(saved).has_value());
        CHECK(e.songAnalysisForLoadedSong() == nullptr);
        CHECK(e.beatGrid().beats == e.track()->beats());
    }
    // One bad part: the grid is the analysed one, the rest stand.
    json doc = good;
    doc["songAnalysis"]["beats"]["times"][4] = 0.0;
    std::ofstream(saved) << doc.dump(1);
    app::Engine e{app::EngineMode::Offline};
    REQUIRE(e.loadProject(saved).has_value());
    REQUIRE(e.songAnalysis().has_value());
    CHECK_FALSE(e.songAnalysis()->beats.value.has_value());
    CHECK(e.songAnalysis()->sections.value.has_value());
    CHECK(e.beatGrid().beats == e.track()->beats());
}

TEST_CASE("document.patch refuses the block and names audio.use_analysis", "[music-p][engine][security]") {
    Rig rig(71, "patch");
    (void)rig.analyse();
    const auto r = rig.call("document.patch",
                            json{{"document", "project"},
                                 {"patch", json::array({{{"op", "add"}, {"path", "/songAnalysis"}, {"value", sampleAnswers().toJson()}}})}});
    CHECK_FALSE(r.success);
    REQUIRE(r.error.has_value());
    CHECK((r.error->message + r.error->recovery).find("audio.use_analysis") != std::string::npos);
    CHECK_FALSE(rig.engine.songAnalysis().has_value());
    const auto patchable = app::Engine::patchableProjectBlocks();
    CHECK(std::find(patchable.begin(), patchable.end(), "songAnalysis") == patchable.end());
    const auto only = app::Engine::snapshotOnlyProjectBlocks();
    CHECK(std::find(only.begin(), only.end(), "songAnalysis") != only.end());
}

TEST_CASE("the readers use the stored answers first: sections, beats, key and bars", "[music-p][tools]") {
    Rig rig(72, "readers");
    (void)rig.analyse();
    const json before = rig.ok("audio.get_song_overview");
    CHECK(before.at("storedAnalysis").at("inProject") == false);
    CHECK(before.at("beatsPerBar").at("assumed") == true);
    (void)rig.ok("audio.use_analysis");
    const json after = rig.ok("audio.get_song_overview");
    CHECK(after.at("storedAnalysis").at("inProject") == true);
    CHECK(after.at("storedAnalysis").at("beats").at("source") == "beat-this");
    CHECK(after.at("sectionsFrom") == "stored");
    CHECK(after.at("sections").size() == 3);
    CHECK(after.at("sections")[1].at("start") == 16.3);
    CHECK(after.at("beatsPerBar").at("assumed") == false);
    CHECK(after.at("key").at("source") == "apple");
    CHECK(after.at("key").at("storedInProject") == true);
    CHECK(after.at("tempo").at("source").get<std::string>().find("stored") != std::string::npos);
    // apply_sections writes the stored sections.
    const json applied = rig.ok("audio.apply_sections");
    CHECK(applied.at("from").get<std::string>().find("stored") != std::string::npos);
    // The timeline's bars follow the stored grid.
    const json bars = rig.ok("audio.get_timeline", json{{"sources", json::array({"mix"})},
                                                        {"features", json::array({"rms"})},
                                                        {"resolution", "bar"}});
    CHECK(bars.at("starts").size() > 5);
    CHECK(bars.contains("barNote") == false);
}

TEST_CASE("when the model's bars disagree the overview says the bar length is assumed, and why", "[music-p][tools]") {
    Rig rig(74, "odd-metre");
    auto providers = makeProviders(rig.counters, Mode::Answer, Mode::Answer);
    providers.beatThis.run = [](const audio::AudioFile& f, const prov::RunControl&) -> prov::Outcome<prov::beat_this::BeatThisResult> {
        auto r = fakeBeats(f.durationSeconds());
        r.beatsPerBar.value = std::nullopt;
        r.beatsPerBar.note = "the bars disagree: 33% hold 1 beats";
        return r;
    };
    rig.engine.setSongProviders(providers);
    (void)rig.analyse();
    (void)rig.ok("audio.use_analysis");
    const json bars = rig.ok("audio.get_song_overview").at("beatsPerBar");
    CHECK(bars.at("assumed") == true);
    CHECK(bars.at("value") == 4);
    CHECK_THAT(bars.at("basis").dump(), Catch::Matchers::ContainsSubstring("the bars disagree"));
    CHECK_THAT(bars.at("note").get<std::string>(), Catch::Matchers::ContainsSubstring("7/8"));
}

TEST_CASE("the music tools are never in a show, and nothing in the engine or the tools starts a provider by itself",
          "[music-p][security]") {
    Rig rig(73, "never");
    for (const char* tool : {"audio.analyze_song", "audio.use_analysis"}) {
        const ai::Tool* t = rig.s->tools().find(tool);
        REQUIRE(t != nullptr);
        CHECK(t->definition.annotations.liveShow == ai::LiveShow::Never);
    }
    // Opening a project (with or without the block) asks no provider.
    CHECK(rig.counters.beatThis == 0);
    CHECK(rig.counters.apple == 0);
    (void)rig.ok("audio.get_song_overview");
    CHECK(rig.counters.beatThis == 0);
    CHECK(rig.counters.apple == 0);
    // Source-level: only the job's own code names the provider slots, and the engine's frame and load paths do not.
    const fs::path src = fs::path(AVGEN_SOURCE_DIR) / "src";
    const std::set<std::string> allowed{"src/music/song_job.cpp", "src/music/song_job.hpp", "src/ai/music_tools.cpp",
                                        "src/ai/music_tools.hpp", "src/app/song_providers.cpp",
                                        "src/app/song_providers.hpp", "src/app/engine.hpp",
                                        "src/app/application.cpp"};
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        const auto ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp")) {
            continue;
        }
        const std::string text = readFile(entry.path());
        const std::string rel = fs::relative(entry.path(), src.parent_path()).generic_string();
        const bool runsOne = text.find("askBeatThis(") != std::string::npos || text.find("askApple(") != std::string::npos ||
                             text.find("songProviders()") != std::string::npos || text.find("beatThis.run") != std::string::npos ||
                             text.find("apple.run") != std::string::npos;
        if (runsOne) {
            INFO(rel);
            CHECK(allowed.contains(rel));
        }
    }
    // The engine's own sources never call a provider: it only stores and hands them over.
    for (const char* f : {"src/app/engine.cpp", "src/app/engine_project.cpp"}) {
        const std::string text = readFile(fs::path(AVGEN_SOURCE_DIR) / f);
        INFO(f);
        CHECK(text.find("askBeatThis") == std::string::npos);
        CHECK(text.find("askApple") == std::string::npos);
        CHECK(text.find("songProviders_") == std::string::npos);
    }
}

// ---- the real Beat This! provider, every way it can fail ---------------------------------------------------------------

namespace {

// AVGEN_BEAT_THIS_DIR for one test, put back after it.
struct ModelDirEnv {
    std::string before;
    bool had = false;
    explicit ModelDirEnv(const fs::path& dir) {
        if (const char* v = std::getenv("AVGEN_BEAT_THIS_DIR")) {
            had = true;
            before = v;
        }
        ::setenv("AVGEN_BEAT_THIS_DIR", dir.string().c_str(), 1);
    }
    ~ModelDirEnv() {
        if (had) {
            ::setenv("AVGEN_BEAT_THIS_DIR", before.c_str(), 1);
        } else {
            ::unsetenv("AVGEN_BEAT_THIS_DIR");
        }
    }
};

fs::path modelFolder(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("music-p-model-" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void writeText(const fs::path& file, const std::string& text) {
    std::ofstream(file) << text;
}

json goodManifest(const std::string& checksum) {
    return json{{"format", "avgen-beat-this-model"}, {"variant", "final0"}, {"precision", "16"},
                {"modelVersion", "beat_this test"}, {"modelTreeSha256", checksum}, {"compiledModel", "BeatThis.mlmodelc"},
                {"chunkFrames", 1500}, {"borderFrames", 6}};
}

} // namespace

TEST_CASE("Core ML refusing a model is a reason, never an exception", "[music-p][providers][real]") {
    const fs::path dir = modelFolder("coreml-refuses");
    fs::create_directories(dir / "BeatThis.mlmodelc");
    writeText(dir / "BeatThis.mlmodelc" / "model.mil", "not a model");
    bt::ModelFolder folder;
    folder.dir = dir;
    folder.compiled = dir / "BeatThis.mlmodelc";
    folder.identity.precision = "16";
    const auto model = bt::loadCoreMlModel(folder, bt::ComputeChoice::CpuOnly);
    REQUIRE_FALSE(model.has_value());
    CHECK_THAT(model.error().reason, Catch::Matchers::ContainsSubstring("Core ML could not load"));
}

TEST_CASE("every way the real Beat This! provider can fail leaves the engine's beats, with the reason", "[music-p][providers][real]") {
    struct Case {
        const char* name;
        std::function<void(const fs::path&)> make;
        const char* reason; // part of what the answer says
    };
    const std::vector<Case> cases = {
        {"none", [](const fs::path&) {}, "not installed"},
        {"notjson", [](const fs::path& d) { writeText(d / bt::kModelManifestName, "{ not json"); }, "not readable"},
        {"wrongtype", [](const fs::path& d) { writeText(d / bt::kModelManifestName, R"({"format":"avgen-beat-this-model","modelTreeSha256":5,"variant":7})"); },
         "not readable"},
        {"missingmodel", [](const fs::path& d) { writeText(d / bt::kModelManifestName, goodManifest(std::string(64, 'a')).dump()); },
         "no BeatThis.mlmodelc"},
        {"changedmodel", [](const fs::path& d) {
             fs::create_directories(d / "BeatThis.mlmodelc");
             writeText(d / "BeatThis.mlmodelc" / "weights.bin", "changed");
             writeText(d / bt::kModelManifestName, goodManifest(std::string(64, 'a')).dump());
         }, "checksum"},
        {"refused", [](const fs::path& d) {
             fs::create_directories(d / "BeatThis.mlmodelc");
             writeText(d / "BeatThis.mlmodelc" / "weights.bin", "not a model");
             const auto sum = bt::treeSha256(d / "BeatThis.mlmodelc");
             REQUIRE(sum.has_value());
             writeText(d / bt::kModelManifestName, goodManifest(*sum).dump());
         }, "not the version this app uses"}, // intact by its own manifest, but not the pinned weights
        {"float32", [](const fs::path& d) {
             fs::create_directories(d / "BeatThis.mlmodelc");
             writeText(d / "BeatThis.mlmodelc" / "weights.bin", "the float32 model");
             const auto sum = bt::treeSha256(d / "BeatThis.mlmodelc");
             REQUIRE(sum.has_value());
             json m = goodManifest(*sum);
             m["precision"] = "32";
             writeText(d / bt::kModelManifestName, m.dump());
         }, "not the version this app uses"},
    };
    int index = 0;
    for (const Case& c : cases) {
        INFO(c.name);
        const fs::path dir = modelFolder(c.name);
        c.make(dir);
        const ModelDirEnv env(dir);
        Rig rig(80 + index++, std::string("real-") + c.name);
        rig.engine.setSongProviders(app::makeSongProviders());
        json r;
        REQUIRE_NOTHROW(r = rig.analyse()); // the job itself succeeds
        const json beats = r.at("parts").at("beats");
        CHECK(beats.at("source") == "engine");
        REQUIRE(beats.contains("passedOver"));
        const std::string said = beats.at("passedOver").dump();
        INFO(said);
        CHECK_THAT(said, Catch::Matchers::ContainsSubstring("Beat This!"));
        if (std::string(c.reason).size() > 0) {
            CHECK_THAT(said, Catch::Matchers::ContainsSubstring(c.reason));
        }
        // It is the engine's answer that gets stored, and the overview agrees.
        (void)rig.ok("audio.use_analysis");
        REQUIRE(rig.engine.songAnalysis().has_value());
        REQUIRE(rig.engine.songAnalysis()->beats.value.has_value());
        CHECK(rig.engine.songAnalysis()->beats.value->from.source == "engine");
        const json overview = rig.ok("audio.get_song_overview");
        CHECK(overview.dump().find("engine") != std::string::npos);
    }
}
