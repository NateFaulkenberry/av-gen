// The sounds of a piece's contacts (ADR-3241), from the scene's rules to a video's audio and to what Studio plays: the
// same samples however the piece was reached, and nothing at all changed for a piece without them.

#include "app/contact_sound.hpp"
#include "app/engine.hpp"
#include "app/render_audio.hpp"
#include "app/trace_sequence.hpp"
#include "assets/video_writer.hpp"
#include "audio/audio_file.hpp"
#include "audio/under_track.hpp"
#include "contact/sounds.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 16000;

json steps(json sound = {{"play", "step"}}) {
    return {{"rules", {{{"name", "steps"}, {"when", {{"kind", "foot"}}}, {"do", {{{"sound", std::move(sound)}}}}}}}};
}
fs::path sceneWith(const char* name, const json& contacts) {
    json scene = test::contacts::clearing();
    if (contacts.is_null()) {
        scene.erase("contacts");
    } else {
        scene["contacts"] = contacts;
    }
    const fs::path file = test::contacts::scratch() / (std::string(name) + ".scene.json");
    std::ofstream(file) << scene.dump(1);
    return file;
}
// A chord that swells, made here.
fs::path bed(double seconds) {
    std::vector<float> out;
    for (std::size_t i = 0; i < static_cast<std::size_t>(seconds * kRate); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double swell = 0.08 + 0.12 * (0.5 - 0.5 * std::cos(t));
        const auto s = static_cast<float>(swell * (std::sin(1382.3 * t) + std::sin(2073.5 * t)));
        out.insert(out.end(), {s, 0.8f * s});
    }
    const fs::path file = test::contacts::scratch() / "bed.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(out), 2, kRate).writeWav(file).has_value());
    return file;
}
struct Piece {
    app::Engine engine{app::EngineMode::Offline};
    explicit Piece(const fs::path& scene, bool song = true) {
        REQUIRE(engine.loadFile(scene).has_value());
        if (song) {
            static const fs::path file = bed(8.0);
            REQUIRE(engine.loadAudio(file).has_value());
        }
    }
    void play(double from, double to) {
        for (int f = static_cast<int>(std::lround(from * 60.0)); f <= static_cast<int>(std::lround(to * 60.0)); ++f) {
            FrameTime t;
            t.renderTime = f / 60.0;
            t.deltaTime = f == 0 ? 0.0 : 1.0 / 60.0;
            t.frameIndex = static_cast<std::uint64_t>(f);
            engine.update(t);
        }
    }
    std::shared_ptr<const app::ContactSounds> sounds(double seconds = 8.0, double fps = 60.0) {
        app::ContactSoundWork work;
        const auto began = work.begin(engine, fps, seconds);
        INFO((began ? std::string{} : began.error().message));
        REQUIRE(began.has_value());
        auto made = work.take();
        INFO((made ? std::string{} : made.error().message));
        REQUIRE(made.has_value());
        return *made;
    }
    void setRules(contact::RuleSet rules) { // as a tool does
        const auto before = engine.markScene();
        engine.composition()->setContactRules(std::move(rules));
        engine.noteSceneChanges(before);
        engine.bumpProjectRevision();
    }
    void setSwitch(bool on, float level = 0.0f) {
        contact::RuleSet rules = engine.composition()->contactRules();
        rules.sound = {on, level};
        setRules(std::move(rules));
    }
};
std::vector<float> samples(const fs::path& file) {
    const auto read = audio::AudioFile::load(file);
    REQUIRE(read.has_value());
    return {read->interleaved().begin(), read->interleaved().end()};
}

} // namespace

TEST_CASE("contact sounds are the same samples after a play, a scrub and for part of the piece",
          "[integration][contact][audio][determinism][adr3241]") {
    const fs::path scene = sceneWith("sound_steps", steps());
    Piece fresh(scene);
    const auto whole = fresh.sounds();
    REQUIRE(whole != nullptr);
    CHECK(whole->played > 12);
    CHECK(whole->scan->exact);
    CHECK(whole->sampleRate == kRate);
    REQUIRE(whole->under->size() >= 8 * kRate);

    Piece played(scene);
    played.play(0.0, 5.0);
    CHECK(*played.sounds()->under == *whole->under);
    played.engine.seekSeconds(2.0);
    played.play(2.0, 2.5);
    CHECK(*played.sounds()->under == *whole->under);

    const auto part = fresh.sounds(4.0); // a render that ends there
    const auto end = static_cast<std::ptrdiff_t>(4 * kRate);
    CHECK(std::equal(part->under->begin(), part->under->begin() + end, whole->under->begin()));

    // Each is where its contact is.
    for (const contact::Answer& a : whole->scan->answers(0.0, 7.5)) {
        if (a.held == contact::Held::No) {
            const auto from = whole->under->begin() + std::llround(a.cause.at * kRate);
            CHECK(std::any_of(from, from + kRate / 20, [](float s) { return std::abs(s) > 1e-4f; }));
        }
    }
}

TEST_CASE("a video of one song has the song and the contact sounds, and the song's own file without them",
          "[integration][contact][audio][arrangement][adr3241]") {
    const fs::path scene = sceneWith("sound_steps", steps());
    Piece piece(scene);
    const fs::path song = piece.engine.audioClips().front().file;
    const std::vector<float> before = samples(song);
    const auto sounds = piece.sounds();
    REQUIRE(sounds != nullptr);

    const auto check = [&](float gain) {
        const auto both = app::RenderAudio::of(piece.engine, sounds.get());
        REQUIRE(both.has_value());
        CHECK(both->made());
        CHECK(both->file() != song);
        const std::vector<float> got = samples(both->file());
        REQUIRE(got.size() >= before.size());
        std::vector<float> want(got.size(), 0.0f);
        std::copy(before.begin(), before.end(), want.begin());
        for (std::size_t f = 0; f < sounds->under->size(); ++f) {
            for (std::size_t c = 0; c < 2; ++c) {
                want[2 * f + c] = audio::addUnder(want[2 * f + c], (*sounds->under)[f] * gain);
            }
        }
        CHECK(got == want);
        CHECK(!std::equal(before.begin(), before.end(), got.begin()));
    };
    check(1.0f);
    piece.setSwitch(true, -20.0f);
    check(0.1f);

    piece.setSwitch(false);
    CHECK(piece.sounds() == nullptr); // nothing is even worked out
    for (const app::ContactSounds* given : {static_cast<const app::ContactSounds*>(nullptr), sounds.get()}) {
        const auto off = app::RenderAudio::of(piece.engine, given);
        REQUIRE(off.has_value());
        CHECK(off->file() == song);
        CHECK_FALSE(off->made());
    }
    Piece none(sceneWith("sound_none", nullptr)); // as every scene there is
    CHECK(none.sounds() == nullptr);
    CHECK(app::RenderAudio::of(none.engine)->file() == song);
    CHECK(samples(song) == before);
    CHECK(std::ranges::equal(piece.engine.audioFile()->interleaved(), none.engine.audioFile()->interleaved())); // what is analysed
}

TEST_CASE("a video of a piece with contact sounds and no song has them", "[integration][contact][audio][pathtrace][adr3241]") {
    if (!assets::hasNativeVideo()) {
        SKIP("no video encoder here");
    }
    const auto hasAudio = [&](const char* name, const json& contacts) {
        Piece piece(sceneWith(name, contacts), false);
        const fs::path project = test::contacts::scratch() / (std::string(name) + ".json");
        REQUIRE(piece.engine.saveProject(project).has_value());
        app::TraceSequenceRequest r;
        r.project = project;
        r.width = 64;
        r.height = 64;
        r.output = test::contacts::scratch() / (std::string(name) + ".mov");
        r.kind = app::RenderOutput::Video;
        r.codec = "h264";
        r.trace.seconds = 0.0;
        r.trace.endSeconds = 2.0;
        r.trace.fps = 5.0;
        r.trace.samplesPerPixel = 1;
        r.trace.maxDepth = 1;
        r.trace.writeAovs = false;
        r.trace.denoise = false;
        app::TraceSequence sequence(r);
        const auto ran = sequence.run();
        INFO((ran ? std::string("ok") : ran.error().message));
        REQUIRE(ran.has_value());
        const auto info = assets::probeVideo(r.output);
        REQUIRE(info.has_value());
        return info->hasAudio;
    };
    CHECK(hasAudio("sound_alone", steps()));
    CHECK_FALSE(hasAudio("sound_silent", nullptr));
}

TEST_CASE("Studio makes the contact sounds again after an edit and keeps them through the level",
          "[integration][contact][audio][adr3241]") {
    using State = app::ContactSoundPreview::State;
    Piece piece(sceneWith("sound_steps", steps()));
    app::ContactSoundPreview preview;
    double now = 0.0;
    const auto settle = [&] {
        preview.update(piece.engine, now); // sees the edit
        now += 2.0;
        preview.update(piece.engine, now);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        while ((preview.working() || preview.state() == State::Making) && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            preview.update(piece.engine, now);
        }
    };
    preview.update(piece.engine, now);
    CHECK(preview.state() == State::Making); // and says so
    CHECK(preview.sounds() == nullptr);
    settle();
    REQUIRE(preview.state() == State::Ready);
    const auto first = preview.sounds();
    // What a video at the project's frame rate has.
    const auto video = piece.sounds(app::pieceSeconds(piece.engine), app::contactScanKey(piece.engine).fps)->under;
    REQUIRE(video->size() >= first->under->size());
    CHECK(std::equal(first->under->begin(), first->under->end(), video->begin()));
    CHECK(piece.engine.contactScans()->latest() == first->scan);

    // The scene goes from its file into the project with the first edit; from then on a level is only a level.
    piece.setSwitch(true, -3.0f);
    settle();
    const auto second = preview.sounds();
    REQUIRE(second != nullptr);
    CHECK(*second->under == *first->under);
    piece.setSwitch(true, -9.0f);
    preview.update(piece.engine, now);
    CHECK_FALSE(preview.working()); // not while somebody may still be dragging
    now += 2.0;
    preview.update(piece.engine, now);
    CHECK(preview.working()); // it looks, and is not silent meanwhile
    CHECK(preview.state() == State::Ready);
    settle();
    CHECK(preview.state() == State::Ready);
    CHECK(preview.sounds() == second); // the very same
    piece.setSwitch(false);
    preview.update(piece.engine, now);
    CHECK(preview.state() == State::Off);
    piece.setSwitch(true);
    preview.update(piece.engine, now);
    CHECK(preview.state() == State::Ready);

    // Another rule is another track.
    piece.setRules(*contact::rulesFromJson(steps({{"play", "chime"}})));
    settle();
    REQUIRE(preview.state() == State::Ready);
    CHECK(*preview.sounds()->under != *second->under);

    piece.setRules({});
    preview.update(piece.engine, now);
    CHECK(preview.state() == State::None);
    CHECK(preview.sounds() == nullptr);
}

TEST_CASE("without a song Studio plays the contact sounds by themselves, where the piece is", "[integration][contact][audio][adr3241]") {
    // A live engine with nothing to play opens no device, and the sounds' own player here has none either.
    app::Engine engine{app::EngineMode::Live};
    REQUIRE(engine.loadFile(sceneWith("sound_steps", steps())).has_value());
    REQUIRE_FALSE(engine.hasAudio());
    app::ContactSoundPreview preview([] { return std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled); });
    FixedStepClock clock{60.0};
    double now = 0.0;
    std::vector<float> block;
    // One frame of Studio, and the sound that comes out meanwhile, as one channel.
    const auto frame = [&]() -> std::vector<float> {
        engine.update(engine.tick(clock));
        now += 1.0 / 60.0;
        preview.update(engine, now);
        std::vector<float> heard(preview.sounds() ? preview.sounds()->sampleRate / 60 : 800, 0.0f);
        if (preview.alone() != nullptr) {
            block.assign(2 * heard.size(), 0.0f);
            preview.alone()->pull(block);
            for (std::size_t i = 0; i < heard.size(); ++i) {
                heard[i] = block[2 * i];
                CHECK(block[2 * i + 1] == block[2 * i]);
            }
        }
        return heard;
    };
    const auto silent = [](const std::vector<float>& v) { return std::ranges::all_of(v, [](float s) { return s == 0.0f; }); };
    // Plays for a while and says how far what is heard lies from the transport, in seconds.
    const auto follow = [&](int frames) {
        const auto& under = *preview.sounds()->under;
        const double rate = preview.sounds()->sampleRate;
        std::size_t loud = 0;
        for (int f = 0; f < frames; ++f) {
            const std::vector<float> heard = frame();
            const auto end = static_cast<std::int64_t>(preview.alone()->positionFrames());
            const auto begin = end - static_cast<std::int64_t>(heard.size());
            CHECK(std::abs(static_cast<double>(begin) / rate - engine.positionSeconds()) < 0.081);
            const float gain = preview.alone()->volume();
            for (std::size_t i = 0; i < heard.size(); ++i) {
                REQUIRE(heard[i] == under[static_cast<std::size_t>(begin) + i] * gain);
                loud += heard[i] != 0.0f ? 1 : 0;
            }
        }
        return loud;
    };

    for (int i = 0; i < 12000 && preview.state() != app::ContactSoundPreview::State::Ready; ++i) {
        CHECK(silent(frame()));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(preview.state() == app::ContactSoundPreview::State::Ready);
    REQUIRE(preview.sounds()->played > 12);
    CHECK(silent(frame())); // nothing plays yet

    REQUIRE(engine.play().has_value());
    CHECK(follow(240) > 1000);
    const double paused = engine.positionSeconds();
    CHECK(paused > 3.5);
    engine.pause();
    for (int i = 0; i < 30; ++i) {
        CHECK(silent(frame()));
    }
    REQUIRE(engine.play().has_value());
    CHECK(follow(60) > 100); // from where it stopped
    CHECK(engine.positionSeconds() < paused + 1.1);

    engine.seekSeconds(6.0);
    CHECK(follow(60) > 100);
    CHECK(engine.positionSeconds() > 6.0);
    engine.pause();
    engine.seekSeconds(2.0); // a scrub makes no sound
    CHECK(silent(frame()));
    REQUIRE(engine.play().has_value());
    CHECK(follow(60) > 100);

    // Down, then off, then on again, with the piece going on.
    const auto set = [&](bool on, float level) {
        contact::RuleSet rules = engine.composition()->contactRules();
        rules.sound = {on, level};
        engine.composition()->setContactRules(rules);
        engine.bumpProjectRevision();
    };
    set(true, -20.0f);
    static_cast<void>(frame());
    CHECK_THAT(preview.alone()->volume(), WithinAbs(0.1 * engine.volume(), 1e-6));
    set(false, 0.0f);
    for (int i = 0; i < 90; ++i) {
        CHECK(silent(frame()));
    }
    set(true, 0.0f);
    CHECK(follow(30) > 0);
    REQUIRE(engine.transport().setRate(2.0)); // as a song is, they are silent at any speed but the ordinary one
    CHECK(silent(frame()));
}
