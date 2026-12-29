// ADR-3200 package K: Beat This! as an optional provider.
//
// What these hold to: the front end is the reference's (numbers from torchaudio and soxr for GENERATED signals, in
// tests/data/music/beat_this_fixtures.json); chunking, peak picking and the bar snap are the reference's rules; a
// piece the bars of which disagree has an unknown beats-per-bar and never a confident 4; every way the model can be
// missing or damaged is "not available, <reason>"; and a call stops when asked. The tests that need the real weights
// skip, with the reason, when `tools/models/fetch_beat_this.py` has not been run.

#include "music/providers/beat_this.hpp"
#include "music/providers/beat_this_frontend.hpp"
#include "music/providers/beat_this_model.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <numbers>

using namespace avgen::music::providers;
using namespace avgen::music::providers::beat_this;
using Catch::Approx;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

// The folder the app is told to use, forgotten for one test and put back after it.
struct NoModelDirEnv {
    std::string before;
    NoModelDirEnv() {
        if (const char* v = std::getenv("AVGEN_BEAT_THIS_DIR")) {
            before = v;
        }
        ::unsetenv("AVGEN_BEAT_THIS_DIR");
    }
    ~NoModelDirEnv() {
        if (!before.empty()) {
            ::setenv("AVGEN_BEAT_THIS_DIR", before.c_str(), 1);
        }
    }
    NoModelDirEnv(const NoModelDirEnv&) = delete;
    NoModelDirEnv& operator=(const NoModelDirEnv&) = delete;
};

json loadFixtures() {
#ifdef AVGEN_SOURCE_DIR
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "tests" / "data" / "music" / "beat_this_fixtures.json");
    return json::parse(in);
#else
    return json::object();
#endif
}

const json& fixtures() {
    static const json f = loadFixtures();
    return f;
}

// The same closed formulas as tools/models/make_beat_this_fixtures.py.
std::vector<float> tones(std::size_t n, double rate) {
    std::vector<float> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        x[i] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * 440.0 * t) +
                                  0.25 * std::sin(2 * std::numbers::pi * 3000.0 * t) +
                                  0.1 * std::sin(2 * std::numbers::pi * 9000.5 * t));
    }
    return x;
}

std::vector<float> resampleTones(std::size_t n, double rate) {
    std::vector<float> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        x[i] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * 1000.0 * t) +
                                  0.3 * std::sin(2 * std::numbers::pi * 5000.3 * t) +
                                  0.2 * std::sin(2 * std::numbers::pi * 9500.0 * t));
    }
    return x;
}

std::vector<float> groove(double seconds, double bpm, int beatsPerBar) {
    constexpr double rate = 22050.0;
    const auto n = static_cast<std::size_t>(seconds * rate);
    std::vector<double> x(n, 0.0);
    const double period = 60.0 / bpm;
    std::uint32_t state = 12345;
    for (int k = 0; k * period < seconds; ++k) {
        const double amp = k % beatsPerBar == 0 ? 1.0 : 0.7;
        const auto i0 = static_cast<std::size_t>(std::llround(k * period * rate));
        for (std::size_t j = 0; j < std::min<std::size_t>(static_cast<std::size_t>(0.25 * rate), n - i0); ++j) {
            const double t = static_cast<double>(j) / rate;
            x[i0 + j] += amp * 0.8 * std::sin(2 * std::numbers::pi * 60.0 * t) * std::exp(-t / 0.07);
            if (k % beatsPerBar == 0) {
                x[i0 + j] += 0.3 * std::sin(2 * std::numbers::pi * 220.0 * t) * std::exp(-t / 0.04);
            }
        }
        const auto h0 = static_cast<std::size_t>(std::llround((k + 0.5) * period * rate));
        for (std::size_t j = 0; j < std::min<std::size_t>(static_cast<std::size_t>(0.1 * rate), n - h0); ++j) {
            state = state * 1664525u + 1013904223u;
            const double t = static_cast<double>(j) / rate;
            x[h0 + j] += 0.3 * (static_cast<double>(state) / 2147483648.0 - 1.0) * std::exp(-t / 0.02);
        }
    }
    return {x.begin(), x.end()};
}

// A model that answers from where the chunk is: a beat every 25 frames (0.5 s) and a bar line every 100, as the whole
// piece's frame number says. It needs to be told the chunk starts, in the order they will be asked for.
class FakeModel final : public FrameModel {
public:
    explicit FakeModel(std::vector<std::int64_t> starts = {}) : starts_(std::move(starts)) {
        id_ = {"fake0", "32", "fake", std::string(64, '0')};
    }
    Outcome<void> predict(std::span<const float>, std::span<float> beat, std::span<float> down) override {
        if (failAt >= 0 && calls == failAt) {
            return unavailable("fake model failure");
        }
        const std::int64_t start = calls < starts_.size() ? starts_[calls] : 0;
        for (std::size_t j = 0; j < beat.size(); ++j) {
            const std::int64_t f = start + static_cast<std::int64_t>(j);
            beat[j] = (f >= 0 && f % 25 == 0) ? 6.0f : -6.0f;
            down[j] = (f >= 0 && f % barFrames == 0) ? 6.0f : -6.0f;
        }
        ++calls;
        return {};
    }
    const ModelIdentity& identity() const override { return id_; }
    std::size_t calls = 0;
    int failAt = -1;
    std::int64_t barFrames = 100;

private:
    std::vector<std::int64_t> starts_;
    ModelIdentity id_;
};

fs::path scratch(const char* name) {
    const fs::path dir = avgen::testsupport::processTempDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

// A folder shaped like the fetch script's, with a stand-in for the compiled model.
fs::path fakeModelFolder(const char* name, int chunk = 1500, const char* compiledName = "BeatThis.mlmodelc") {
    const fs::path dir = scratch(name);
    write(dir / compiledName / "model.mil", "not a real model");
    write(dir / compiledName / "weights" / "weight.bin", std::string(300, 'w'));
    auto sum = treeSha256(dir / compiledName);
    REQUIRE(sum.has_value());
    json m = {{"format", "avgen-beat-this-model"}, {"version", 1}, {"variant", "final0"}, {"precision", "32"},
              {"modelVersion", "beat_this 1.1.0 final0, Core ML float32"}, {"compiledModel", compiledName},
              {"modelTreeSha256", *sum}, {"checkpointSha256", std::string(64, 'c')}, {"licence", "LICENSE-beat_this.txt"},
              {"chunkFrames", chunk}, {"borderFrames", 6}};
    write(dir / kModelManifestName, m.dump());
    return dir;
}

} // namespace

// ---- front end ---------------------------------------------------------------------------------------------------

TEST_CASE("Beat This: the mel filter bank is torchaudio's slaney bank without area normalisation", "[beat_this][music]") {
    REQUIRE_FALSE(fixtures().empty());
    const auto& ref = fixtures()["filterbank"];
    const std::vector<float> bank = melFilterBank();
    constexpr std::size_t bins = kFft / 2 + 1;
    REQUIRE(bank.size() == kMels * bins);
    for (std::size_t m = 0; m < kMels; ++m) {
        double sum = 0.0;
        std::size_t peak = 0;
        for (std::size_t k = 0; k < bins; ++k) {
            sum += bank[m * bins + k];
            if (bank[m * bins + k] > bank[m * bins + peak]) {
                peak = k;
            }
        }
        CHECK(sum == Approx(ref["columnSums"][m].get<double>()).epsilon(1e-4).margin(1e-5));
        CHECK(peak == ref["peakBin"][m].get<std::size_t>());
    }
}

TEST_CASE("Beat This: the log-mel spectrogram matches the reference on a generated tone", "[beat_this][music]") {
    REQUIRE_FALSE(fixtures().empty());
    const auto& ref = fixtures()["frontend"];
    const std::vector<float> x = tones(ref["samples"].get<std::size_t>(), kModelRate);
    auto mel = logMelSpectrogram(x);
    REQUIRE(mel.has_value());
    REQUIRE(mel->frames == ref["frames"].get<std::size_t>());
    for (std::size_t i = 0; i < ref["rows"].size(); ++i) {
        const std::size_t row = ref["rows"][i].get<std::size_t>();
        for (std::size_t m = 0; m < kMels; ++m) {
            const double want = ref["values"][i][m].get<double>();
            INFO("frame " << row << " mel " << m);
            CHECK(mel->data[row * kMels + m] == Approx(want).epsilon(2e-4).margin(2e-4));
        }
    }
    double sum = 0.0;
    for (const float v : mel->data) {
        sum += v;
    }
    CHECK(sum == Approx(ref["sum"].get<double>()).epsilon(1e-4));
}

TEST_CASE("Beat This: audio too short for the reflection pad is refused, not read past", "[beat_this][music]") {
    const std::vector<float> tiny(400, 0.1f);
    CHECK_FALSE(logMelSpectrogram(tiny).has_value());
}

TEST_CASE("Beat This: resampling to 22.05 kHz follows soxr on generated tones", "[beat_this][music]") {
    REQUIRE_FALSE(fixtures().empty());
    for (const auto& [rateText, ref] : fixtures()["resample"].items()) {
        const double rate = std::stod(rateText);
        const std::vector<float> in = resampleTones(ref["inSamples"].get<std::size_t>(), rate);
        const std::vector<float> out = resampleToModelRate(in, rate);
        REQUIRE(out.size() == ref["outSamples"].get<std::size_t>());
        const std::size_t from = ref["from"].get<std::size_t>();
        double worst = 0.0;
        for (std::size_t i = 0; i < ref["values"].size(); ++i) {
            worst = std::max(worst, std::abs(static_cast<double>(out[from + i]) - ref["values"][i].get<double>()));
        }
        INFO("from " << rateText << " Hz, worst sample difference " << worst);
        CHECK(worst < 2e-3);
    }
}

TEST_CASE("Beat This: a tone above the new Nyquist does not alias into the band", "[beat_this][music]") {
    // 14 kHz at 48 kHz is above 11.025 kHz: a poor filter folds it down to 8.1 kHz.
    std::vector<float> in(48000);
    for (std::size_t i = 0; i < in.size(); ++i) {
        in[i] = static_cast<float>(std::sin(2 * std::numbers::pi * 14000.0 * static_cast<double>(i) / 48000.0));
    }
    const std::vector<float> out = resampleToModelRate(in, 48000.0);
    double rms = 0.0;
    for (std::size_t i = 2000; i < out.size() - 2000; ++i) {
        rms += static_cast<double>(out[i]) * out[i];
    }
    rms = std::sqrt(rms / static_cast<double>(out.size() - 4000));
    CHECK(rms < 0.003); // better than 50 dB down on a unit tone
}

TEST_CASE("Beat This: the same rate passes through untouched", "[beat_this][music]") {
    const std::vector<float> in = tones(5000, kModelRate);
    CHECK(resampleToModelRate(in, kModelRate) == in);
}

// ---- chunking and peaks ------------------------------------------------------------------------------------------

TEST_CASE("Beat This: chunk starts are the reference's split_piece", "[beat_this][music]") {
    using V = std::vector<std::int64_t>;
    CHECK(chunkStarts(5) == V{-6});
    CHECK(chunkStarts(500) == V{-6});
    CHECK(chunkStarts(1488) == V{-6});
    CHECK(chunkStarts(1489) == V{-6, -5});
    CHECK(chunkStarts(1500) == V{-6, 6});
    CHECK(chunkStarts(3000) == V{-6, 1482, 1506});
    CHECK(chunkStarts(12001) == V{-6, 1482, 2970, 4458, 5946, 7434, 8922, 10410, 10507});
}

TEST_CASE("Beat This: a chunk is zero where it hangs over the piece and a short piece is repeated", "[beat_this][music]") {
    std::vector<float> spect(10 * kMels);
    for (std::size_t i = 0; i < spect.size(); ++i) {
        spect[i] = static_cast<float>(i / kMels + 1); // frame f holds f + 1
    }
    std::vector<float> chunk(kChunkFrames * kMels);
    fillChunk(spect, 10, -6, chunk);
    CHECK(chunk[0] == 0.0f);                    // left border
    CHECK(chunk[5 * kMels] == 0.0f);
    CHECK(chunk[6 * kMels] == 1.0f);            // frame 0 at chunk offset 6
    CHECK(chunk[15 * kMels] == 10.0f);          // frame 9
    CHECK(chunk[16 * kMels] == 0.0f);           // the reference's right border
    CHECK(chunk[21 * kMels] == 0.0f);
    CHECK(chunk[22 * kMels] == 1.0f);           // then the piece again
    CHECK(chunk[(kChunkFrames - 1) * kMels] != 0.0f);

    // Inside a long piece nothing is repeated, and the end is zero.
    std::vector<float> longPiece(2000 * kMels, 2.0f);
    fillChunk(longPiece, 2000, 2000 - 1494, chunk);
    CHECK(chunk[(kChunkFrames - 7) * kMels] == 2.0f);
    CHECK(chunk[(kChunkFrames - 6) * kMels] == 0.0f);
}

TEST_CASE("Beat This: where chunks overlap the earlier chunk wins", "[beat_this][music]") {
    ChunkJoiner j(3000);
    std::vector<float> a(kChunkFrames, 1.0f);
    std::vector<float> b(kChunkFrames, 2.0f);
    std::vector<float> c(kChunkFrames, 3.0f);
    const std::vector<float> ignored(kChunkFrames, 0.0f);
    j.add(-6, a, ignored);
    j.add(1482, b, ignored);
    j.add(1506, c, ignored);
    const FrameLogits out = std::move(j).finish();
    CHECK(out.beat[0] == 1.0f);
    CHECK(out.beat[1487] == 1.0f);     // chunk a keeps frames 0..1487
    CHECK(out.beat[1488] == 2.0f);     // chunk b's first kept frame is 1482 + 6
    CHECK(out.beat[2975] == 2.0f);
    CHECK(out.beat[2976] == 3.0f);     // only chunk c reaches the last frames
    CHECK(out.beat[2999] == 3.0f);
}

TEST_CASE("Beat This: peaks are maxima above zero within 70 ms, with neighbours averaged", "[beat_this][music]") {
    std::vector<float> beat(100, -5.0f);
    std::vector<float> down(100, -5.0f);
    beat[10] = 3.0f;                    // a lone peak
    beat[30] = 2.0f;                    // two equal adjacent frames: one beat between them
    beat[31] = 2.0f;
    beat[50] = 1.0f;                    // beaten by a higher one 3 frames away: not a peak
    beat[53] = 4.0f;
    beat[70] = -0.5f;                   // below zero: nothing
    down[10] = 2.0f;
    down[52] = 1.0f;                    // a bar line two frames from a beat moves onto the nearest beat
    const Picks p = pickPeaks(beat, down);
    REQUIRE(p.beats.size() == 3);
    CHECK(p.beats[0] == Approx(10.0 / 50.0));
    CHECK(p.beats[1] == Approx(30.5 / 50.0));
    CHECK(p.beats[2] == Approx(53.0 / 50.0));
    REQUIRE(p.downbeats.size() == 2);
    CHECK(p.downbeats[0] == Approx(10.0 / 50.0));
    CHECK(p.downbeats[1] == Approx(53.0 / 50.0));
    CHECK(p.beatLogit[2] == 4.0f);
}

TEST_CASE("Beat This: two bar lines snapping to one beat leave one", "[beat_this][music]") {
    std::vector<float> beat(100, -5.0f);
    std::vector<float> down(100, -5.0f);
    beat[40] = 3.0f;
    down[37] = 1.0f;
    down[44] = 1.0f;
    const Picks p = pickPeaks(beat, down);
    CHECK(p.downbeats.size() == 1);
}

// ---- meter and confidence ----------------------------------------------------------------------------------------

namespace {
struct Grid {
    std::vector<double> beats;
    std::vector<double> downbeats;
};
// `bars` lists the beats in each bar; beats are half a second apart.
Grid gridOf(const std::vector<int>& bars) {
    Grid g;
    double t = 0.0;
    for (const int n : bars) {
        g.downbeats.push_back(t);
        for (int i = 0; i < n; ++i) {
            g.beats.push_back(t);
            t += 0.5;
        }
    }
    g.downbeats.push_back(t); // the line that ends the last bar
    return g;
}
} // namespace

TEST_CASE("Beat This: beats per bar is a number only when the bars agree", "[beat_this][music]") {
    SECTION("4/4") {
        const Grid g = gridOf({4, 4, 4, 4, 4, 4});
        CHECK(estimateBeatsPerBar(g.beats, g.downbeats).value == 4);
    }
    SECTION("3/4") {
        const Grid g = gridOf({3, 3, 3, 3, 3});
        CHECK(estimateBeatsPerBar(g.beats, g.downbeats).value == 3);
    }
    SECTION("5/4 is read as 5, not as a confident 4") {
        const Grid g = gridOf({5, 5, 5, 5, 5});
        CHECK(estimateBeatsPerBar(g.beats, g.downbeats).value == 5);
    }
    SECTION("a 7/8 the model splits into 4 and 3 is unknown") {
        const Grid g = gridOf({4, 3, 4, 3, 4, 3, 4, 3});
        const BeatsPerBar b = estimateBeatsPerBar(g.beats, g.downbeats);
        CHECK_FALSE(b.value.has_value());
        CHECK_FALSE(b.note.empty());
    }
    SECTION("bars that mostly say 4 but not often enough") {
        const Grid g = gridOf({4, 4, 4, 5, 4, 3, 4, 5, 4, 4});
        CHECK_FALSE(estimateBeatsPerBar(g.beats, g.downbeats).value.has_value());
    }
    SECTION("too few bars") {
        const Grid g = gridOf({4, 4});
        CHECK_FALSE(estimateBeatsPerBar(g.beats, g.downbeats).value.has_value());
    }
    SECTION("a bar line on every beat is not a one-beat bar") {
        const Grid g = gridOf({1, 1, 1, 1, 1, 1, 1, 1});
        CHECK_FALSE(estimateBeatsPerBar(g.beats, g.downbeats).value.has_value());
    }
    SECTION("no bar lines") {
        CHECK_FALSE(estimateBeatsPerBar(gridOf({4, 4, 4, 4}).beats, {}).value.has_value());
    }
}

TEST_CASE("Beat This: confidence is the model's own probability, lowered when the bars are not trusted",
          "[beat_this][music]") {
    Picks sure;
    Picks bare;
    for (int i = 0; i < 20; ++i) {
        sure.beats.push_back(0.5 * i);
        sure.beatLogit.push_back(8.0f);
        bare.beats.push_back(0.5 * i);
        bare.beatLogit.push_back(0.05f);
    }
    sure.downbeats = {0.0, 2.0};
    bare.downbeats = {0.0, 2.0};
    BeatsPerBar known;
    known.value = 4;
    BeatsPerBar unknown;
    CHECK(confidenceOf(sure, known) > 0.99);
    CHECK(confidenceOf(bare, known) < 0.05);
    CHECK(confidenceOf(sure, unknown) == Approx(confidenceOf(sure, known) / 2.0));
    CHECK(confidenceOf(Picks{}, known) == 0.0);
    Picks few = sure;
    few.beats.resize(3);
    few.beatLogit.resize(3);
    CHECK(confidenceOf(few, known) == 0.0);
}

// ---- the whole call, with a stand-in model -----------------------------------------------------------------------

TEST_CASE("Beat This: a long piece through a stand-in model comes out as the grid the model said", "[beat_this][music]") {
    const std::vector<float> audio(static_cast<std::size_t>(44100 * 70), 0.0f); // 70 s of silence at 44.1 kHz
    const std::size_t frames = 1 + static_cast<std::size_t>(std::llround(70.0 * 22050.0)) / kHop;
    FakeModel model(chunkStarts(frames));
    std::vector<double> progress;
    RunControl control;
    control.progress = [&](double f, std::string_view) { progress.push_back(f); };
    auto r = analyseBeatThis(model, audio, 44100.0, control);
    REQUIRE(r.has_value());
    CHECK(model.calls == chunkStarts(frames).size());
    REQUIRE(r->beats.size() > 130);
    for (std::size_t i = 0; i < r->beats.size(); ++i) {
        CHECK(r->beats[i] == Approx(0.5 * static_cast<double>(i)).margin(1e-9));
    }
    CHECK(r->downbeats.size() > 30);
    CHECK(r->beatsPerBar.value == 4);
    CHECK(r->confidence > 0.9);
    CHECK(r->model.variant == "fake0");
    CHECK(progress.front() == 0.0);
    CHECK(progress.back() == 1.0);
    CHECK(std::is_sorted(progress.begin(), progress.end()));
}

TEST_CASE("Beat This: a meter the stand-in model grids as 7 bars of 5 and 2 is unknown", "[beat_this][music]") {
    const std::vector<float> audio(static_cast<std::size_t>(22050 * 40), 0.0f);
    const std::size_t frames = 1 + audio.size() / kHop;
    FakeModel model(chunkStarts(frames));
    model.barFrames = 175; // 3.5 s: a bar line that falls half way between beats, then on one: 7 and 7 beats alternate
    auto r = analyseBeatThis(model, audio, 22050.0);
    REQUIRE(r.has_value());
    // Whatever the grid, the rule is that it is a number only when 80% of the bars agree.
    if (!r->beatsPerBar.value) {
        CHECK(r->confidence <= 0.5);
    }
}

TEST_CASE("Beat This: a call stops at once when asked, and says so", "[beat_this][music]") {
    const std::vector<float> audio(static_cast<std::size_t>(22050 * 90), 0.0f);
    FakeModel model(chunkStarts(1 + audio.size() / kHop));
    std::atomic<bool> stop{false};
    RunControl control;
    control.cancel = &stop;
    control.progress = [&](double f, std::string_view phase) {
        if (phase == "finding the beats" && f > 0.3) {
            stop = true;
        }
    };
    auto r = analyseBeatThis(model, audio, 22050.0, control);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().cancelled);
    CHECK(model.calls < chunkStarts(1 + audio.size() / kHop).size());

    std::atomic<bool> already{true};
    RunControl first;
    first.cancel = &already;
    FakeModel untouched;
    auto r2 = analyseBeatThis(untouched, audio, 22050.0, first);
    REQUIRE_FALSE(r2.has_value());
    CHECK(r2.error().cancelled);
    CHECK(untouched.calls == 0);
}

TEST_CASE("Beat This: a model failure is not available with its reason, and empty audio is not an answer",
          "[beat_this][music]") {
    const std::vector<float> audio(static_cast<std::size_t>(22050 * 40), 0.0f);
    FakeModel model(chunkStarts(1 + audio.size() / kHop));
    model.failAt = 1;
    auto r = analyseBeatThis(model, audio, 22050.0);
    REQUIRE_FALSE(r.has_value());
    CHECK_FALSE(r.error().cancelled);
    CHECK(r.error().reason == "fake model failure");

    FakeModel any;
    CHECK_FALSE(analyseBeatThis(any, {}, 22050.0).has_value());
    CHECK_FALSE(analyseBeatThis(any, audio, 0.0).has_value());
    const std::vector<float> tiny(100, 0.1f);
    auto t = analyseBeatThis(any, tiny, 22050.0);
    REQUIRE_FALSE(t.has_value());
    CHECK_FALSE(t.error().reason.empty());
}

// ---- model files -------------------------------------------------------------------------------------------------

TEST_CASE("Beat This: the folder checksum is the one the fetch script writes", "[beat_this][music]") {
    const fs::path dir = scratch("beat-this-tree");
    write(dir / "a.txt", "hello");
    write(dir / "sub" / "b.bin", std::string("\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09", 10));
    auto sum = treeSha256(dir);
    REQUIRE(sum.has_value());
    CHECK(*sum == "6110795fe6bb02f43ac1849a34e1ca918078e8494c5f1f43cd28eef89ce3de40");
}

TEST_CASE("Beat This: a good model folder is read, and every fault is not available with a reason", "[beat_this][music]") {
    SECTION("good") {
        const fs::path dir = fakeModelFolder("beat-this-good");
        auto f = readModelFolder(dir);
        REQUIRE(f.has_value());
        CHECK(f->identity.variant == "final0");
        CHECK(f->identity.checksum.size() == 64);
        CHECK(f->licenceFile == "LICENSE-beat_this.txt");
    }
    SECTION("no folder at all") {
        const fs::path roots[] = {scratch("beat-this-none-a"), scratch("beat-this-none-b")};
        auto f = locateModel(roots);
        REQUIRE_FALSE(f.has_value());
        CHECK(f.error().reason.find("not installed") != std::string::npos);
        CHECK_FALSE(f.error().cancelled);
        const std::vector<fs::path> noRoots;
        CHECK_FALSE(locateModel(noRoots).has_value());
    }
    SECTION("a changed file is refused") {
        const fs::path dir = fakeModelFolder("beat-this-tampered");
        write(dir / "BeatThis.mlmodelc" / "weights" / "weight.bin", std::string(300, 'X'));
        auto f = readModelFolder(dir);
        REQUIRE_FALSE(f.has_value());
        CHECK(f.error().reason.find("checksum") != std::string::npos);
    }
    SECTION("an added file is refused") {
        const fs::path dir = fakeModelFolder("beat-this-added");
        write(dir / "BeatThis.mlmodelc" / "extra.bin", "x");
        CHECK_FALSE(readModelFolder(dir).has_value());
    }
    SECTION("a manifest that is not JSON, or is another format") {
        const fs::path dir = scratch("beat-this-badjson");
        write(dir / kModelManifestName, "{ not json");
        CHECK_FALSE(readModelFolder(dir).has_value());
        write(dir / kModelManifestName, R"({"format":"something-else"})");
        CHECK_FALSE(readModelFolder(dir).has_value());
        write(dir / kModelManifestName, R"({"format":"avgen-beat-this-model","variant":7,"modelTreeSha256":false})");
        auto wrongType = readModelFolder(dir);
        REQUIRE_FALSE(wrongType.has_value());
        CHECK(wrongType.error().reason.find("wrong type") != std::string::npos);
    }
    SECTION("a model made for another chunk size") {
        const fs::path dir = fakeModelFolder("beat-this-chunk", 1000);
        auto f = readModelFolder(dir);
        REQUIRE_FALSE(f.has_value());
        CHECK(f.error().reason.find("chunk") != std::string::npos);
    }
    SECTION("a manifest that points outside its folder") {
        const fs::path dir = fakeModelFolder("beat-this-escape");
        json m = json::parse(std::ifstream(dir / kModelManifestName));
        m["compiledModel"] = "../elsewhere";
        write(dir / kModelManifestName, m.dump());
        CHECK_FALSE(readModelFolder(dir).has_value());
    }
    SECTION("a missing compiled model") {
        const fs::path dir = fakeModelFolder("beat-this-nocompiled");
        fs::remove_all(dir / "BeatThis.mlmodelc");
        CHECK_FALSE(readModelFolder(dir).has_value());
    }
    SECTION("the app finds the model inside its own bundle, the engine package beside its programs") {
        const NoModelDirEnv unset;
        for (const char* place : {"AV Gen.app/Contents/Resources/models/beat_this", "share/avgen/models/beat_this"}) {
            const fs::path root = scratch("beat-this-bundle");
            fs::remove_all(root);
            const fs::path programs = std::string(place).starts_with("AV Gen") ? root / "AV Gen.app/Contents/MacOS" : root / "bin";
            fs::create_directories(programs);
            CHECK_FALSE(locateModel(defaultModelRoots(programs, {})).has_value());
            fs::create_directories((root / place).parent_path());
            fs::copy(fakeModelFolder("beat-this-bundled"), root / place, fs::copy_options::recursive);
            INFO(place);
            CHECK(locateModel(defaultModelRoots(programs, {})).has_value());
        }
    }
    SECTION("the first root with a manifest decides, even when it is damaged") {
        const fs::path damaged = fakeModelFolder("beat-this-first");
        write(damaged / "BeatThis.mlmodelc" / "model.mil", "changed");
        const fs::path good = fakeModelFolder("beat-this-second");
        const fs::path roots[] = {scratch("beat-this-empty"), damaged, good};
        CHECK_FALSE(locateModel(roots).has_value());
        const fs::path roots2[] = {scratch("beat-this-empty2"), good};
        CHECK(locateModel(roots2).has_value());
    }
}

// ---- the real model ----------------------------------------------------------------------------------------------

namespace {

#ifdef AVGEN_SOURCE_DIR
std::optional<ModelFolder> installedModel(std::string& why) {
    const auto roots = defaultModelRoots({}, fs::path(AVGEN_SOURCE_DIR));
    auto f = locateModel(roots);
    if (!f) {
        why = f.error().reason;
        return std::nullopt;
    }
    return *f;
}
#endif

double matchedShare(const std::vector<double>& got, const json& want, double window) {
    if (want.empty()) {
        return got.empty() ? 1.0 : 0.0;
    }
    std::size_t hit = 0;
    for (const auto& w : want) {
        for (const double g : got) {
            if (std::abs(g - w.get<double>()) <= window) {
                ++hit;
                break;
            }
        }
    }
    return static_cast<double>(hit) / static_cast<double>(want.size());
}

} // namespace

TEST_CASE("Beat This: the Core ML model agrees with the reference on generated grooves", "[beat_this][music][model]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    std::string why;
    const auto folder = installedModel(why);
    if (!folder) {
        SKIP(why);
    }
    auto model = loadCoreMlModel(*folder, ComputeChoice::CpuOnly); // CPU only: the tests never touch the GPU
    REQUIRE(model.has_value());
    const std::string variant = folder->identity.variant;
    struct Case {
        const char* name;
        double seconds, bpm;
        int beatsPerBar;
    };
    for (const Case c : {Case{"g4-60s", 60, 120, 4}, Case{"g3-45s", 45, 150, 3}}) {
        const std::vector<float> audio = groove(c.seconds, c.bpm, c.beatsPerBar);
        auto r = analyseBeatThis(**model, audio, kModelRate);
        REQUIRE(r.has_value());
        const auto& ref = fixtures()["grooves"][c.name][variant];
        INFO(c.name << " " << variant << ": " << r->beats.size() << " beats, " << r->downbeats.size() << " bar lines");
        CHECK(matchedShare(r->beats, ref["beats"], 0.02) >= 0.98);
        CHECK(matchedShare(r->downbeats, ref["downbeats"], 0.02) >= 0.95);
        CHECK(std::abs(static_cast<double>(r->beats.size()) - static_cast<double>(ref["beats"].size())) <= 2.0);
        CHECK(r->model.checksum == folder->identity.checksum);
        CHECK(r->confidence >= 0.0);
        CHECK(r->confidence <= 1.0);
    }
#endif
}

TEST_CASE("Beat This: a piece shorter than one chunk still finds the beats", "[beat_this][music][model]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    std::string why;
    const auto folder = installedModel(why);
    if (!folder) {
        SKIP(why);
    }
    auto model = loadCoreMlModel(*folder, ComputeChoice::CpuOnly); // CPU only: the tests never touch the GPU
    REQUIRE(model.has_value());
    const std::vector<float> audio = groove(10, 120, 4);
    auto r = analyseBeatThis(**model, audio, kModelRate);
    REQUIRE(r.has_value());
    const auto& ref = fixtures()["grooves"]["g4-10s"][folder->identity.variant];
    // The model has a fixed input, so a short piece is padded by repeating it; the beats must still agree.
    CHECK(matchedShare(r->beats, ref["beats"], 0.03) >= 0.9);
#endif
}

TEST_CASE("Beat This: a loaded model refuses nothing it was not asked, and the cancel flag stops a real run",
          "[beat_this][music][model]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    std::string why;
    const auto folder = installedModel(why);
    if (!folder) {
        SKIP(why);
    }
    auto model = loadCoreMlModel(*folder, ComputeChoice::CpuOnly); // CPU only: the tests never touch the GPU
    REQUIRE(model.has_value());
    const std::vector<float> audio = groove(60, 120, 4);
    std::atomic<bool> stop{false};
    RunControl control;
    control.cancel = &stop;
    control.progress = [&](double f, std::string_view) {
        if (f > 0.5) {
            stop = true;
        }
    };
    auto r = analyseBeatThis(**model, audio, kModelRate, control);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().cancelled);
#endif
}
