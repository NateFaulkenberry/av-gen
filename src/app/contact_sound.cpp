#include "app/contact_sound.hpp"

#include "app/engine.hpp"
#include "audio/under_track.hpp"
#include "contact/sounds.hpp"
#include "core/log.hpp"
#include "scene/composition.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fmt/format.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unistd.h>

namespace avgen::app {

namespace {

constexpr double kSettles = 1.0;        // seconds without an edit before a track is made again
constexpr double kWithoutLength = 120.0; // seconds of a piece with no song, shots or keys, which plays on for ever
constexpr std::uint32_t kAloneRate = 48000;
constexpr float kLightest = -4.0f;      // dB the lightest contact is under the hardest; an ordinary step is a light one

std::uint64_t mixIn(std::uint64_t hash, std::string_view text) {
    for (const char c : text) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    }
    return hash;
}

// Which one of a sound's many takes this contact gets: always the same for the same contact.
std::uint32_t seedOf(const contact::Answer& a) {
    std::uint64_t h = mixIn(14695981039346656037ull, a.cause.entity);
    h = mixIn(h, a.cause.other);
    h = mixIn(h, fmt::format("{}|{}|{}", std::llround(a.cause.at * 1000.0), a.rule, a.response));
    return static_cast<std::uint32_t>(h ^ (h >> 32));
}

void withoutTheSwitch(nlohmann::json& j) {
    if (j.is_object()) {
        if (auto it = j.find("contacts"); it != j.end() && it->is_object()) {
            it->erase("sound");
        }
    }
    if (j.is_structured()) {
        for (auto& child : j) {
            withoutTheSwitch(child);
        }
    }
}

// What the track is a function of, but for the audio: the project, the switch and level left out.
std::uint64_t printOf(const ContactSoundSource& source) {
    std::ifstream in(source.project);
    nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    withoutTheSwitch(doc);
    return mixIn(14695981039346656037ull, fmt::format("{}|{}|{}", source.key.fps, source.key.audio, doc.dump()));
}

} // namespace

bool contactsSound(const Engine& engine) {
    const scene::Composition* const composition = engine.composition();
    return composition != nullptr && composition->contactRules().sound.on && contact::playsSounds(composition->contactRules());
}

float contactSoundGain(const Engine& engine) {
    return contactsSound(engine) ? std::pow(10.0f, engine.composition()->contactRules().sound.level / 20.0f) : 0.0f;
}

ContactSoundSource::~ContactSoundSource() {
    if (!project.empty()) {
        std::error_code ec;
        std::filesystem::remove(project, ec);
    }
}

Result<std::shared_ptr<const ContactSoundSource>> contactSoundSource(Engine& engine, double fps, double seconds) {
    static std::atomic<unsigned> serial{0};
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return fail("no folder for the contact sounds: {}", ec.message());
    }
    auto source = std::make_shared<ContactSoundSource>();
    source->project = folder / fmt::format("avgen-contact-sound-{}-{}.json", ::getpid(), serial++);
    source->key = contactScanKey(engine);
    source->key.fps = fps;
    source->seconds = seconds;
    source->song = engine.audioFile();
    if (auto r = engine.writeProjectCopy(source->project); !r) {
        return std::unexpected(r.error());
    }
    return std::shared_ptr<const ContactSoundSource>(std::move(source));
}

ContactSounds contactSoundsOf(std::shared_ptr<const ContactScan> scan, const audio::AudioFile* song) {
    ContactSounds out;
    out.sampleRate = song != nullptr ? song->sampleRate() : kAloneRate;
    const auto frames = std::max<std::uint64_t>(song != nullptr ? song->frameCount() : 0,
                                                static_cast<std::uint64_t>(std::llround(scan->seconds * out.sampleRate)));
    audio::UnderTrack track(out.sampleRate, frames, song != nullptr ? audio::SongLevel(*song) : audio::SongLevel{});
    for (const contact::Answer& a : scan->answers(0.0, scan->seconds)) { // oldest first, as `add` wants them
        if (a.what.kind != contact::Do::Sound || a.held != contact::Held::No) {
            continue;
        }
        contact::SoundShape shape;
        shape.sound = static_cast<contact::Sound>(static_cast<std::size_t>(a.what.number("play")));
        shape.hardness = a.what.number("hardness");
        shape.pitch = a.what.number("pitch");
        shape.force = std::clamp(a.cause.intensity, 0.0f, 1.0f);
        shape.seed = seedOf(a);
        track.add(a.cause.at, contact::makeSound(shape, out.sampleRate), a.what.number("level") + kLightest * (1.0f - std::sqrt(shape.force)), 0.0,
                  a.cause.crowd ? 1 : 0); // a crowd does not make a lead's steps quieter
        ++out.played;
    }
    out.under = std::make_shared<const std::vector<float>>(std::move(track).take());
    out.scan = std::move(scan);
    return out;
}

Result<std::shared_ptr<const ContactSounds>> makeContactSounds(const ContactSoundSource& source, const ContactScanProgress& progress) {
    auto scan = scanContacts(source.project, source.key, source.seconds, progress);
    if (!scan) {
        return std::unexpected(scan.error());
    }
    if (*scan == nullptr) {
        return std::shared_ptr<const ContactSounds>{};
    }
    return std::make_shared<const ContactSounds>(contactSoundsOf(std::move(*scan), source.song.get()));
}

ContactSoundWork::~ContactSoundWork() {
    stop_ = true; // the future waits for it as it goes
}

Result<void> ContactSoundWork::begin(Engine& engine, double fps, double seconds) {
    if (!contactsSound(engine)) {
        return {};
    }
    // A little past the end: a contact that begins in the last frames is only known once it is under way.
    auto source = contactSoundSource(engine, fps, seconds + 0.5);
    if (!source) {
        return fail("the contact sounds could not be made: {}", source.error().message);
    }
    made_ = std::async(std::launch::async, [this, source = std::move(*source)] {
        return makeContactSounds(*source, [this](double) { return !stop_.load(); });
    });
    return {};
}

bool ContactSoundWork::ready() const {
    return !made_.valid() || made_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

Result<std::shared_ptr<const ContactSounds>> ContactSoundWork::take() {
    if (!made_.valid()) {
        return std::shared_ptr<const ContactSounds>{};
    }
    auto made = made_.get();
    if (!made) {
        return fail("the contact sounds could not be made: {}", made.error().message);
    }
    if (*made != nullptr) {
        log::info("render: {} contact sound(s) under the music, worked out in {:.1f} s{}", (*made)->played,
                  (*made)->scan->tookSeconds, (*made)->scan->exact ? "" : "; the piece was too heavy to follow from its start");
    }
    return made;
}

// ---- Studio's ----------------------------------------------------------------------------------

ContactSoundPreview::~ContactSoundPreview() {
    if (job_ != nullptr) {
        job_->stop = true; // the future waits for it as it goes
    }
}

void ContactSoundPreview::drop(Engine& engine) {
    sounds_.reset();
    print_ = 0;
    alone_.reset();
    if (engine.player() != nullptr) {
        engine.player()->setUnder(nullptr);
    }
}

void ContactSoundPreview::start(Engine& engine) {
    madeFor_ = seen_;
    any_ = true;
    error_.clear();
    const double length = std::max(pieceSeconds(engine), engine.durationSeconds());
    auto source = contactSoundSource(engine, seen_.fps, length > 0.0 ? length : kWithoutLength);
    if (!source) {
        drop(engine);
        error_ = source.error().message;
        return;
    }
    job_ = std::make_unique<Job>();
    job_->key = seen_;
    job_->made = std::async(std::launch::async, [source = std::move(*source), was = sounds_ != nullptr ? print_ : 0, job = job_.get()] {
        Made out;
        out.print = printOf(*source);
        if (was != 0 && out.print == was) {
            out.same = true;
            return out;
        }
        job->differs = true;
        auto made = makeContactSounds(*source, [job](double) { return !job->stop.load(); });
        if (!made) {
            out.error = made.error().message;
        } else {
            out.sounds = std::move(*made);
        }
        return out;
    });
}

void ContactSoundPreview::finish(Engine& engine) {
    const ContactScanKey key = job_->key;
    Made made = job_->made.get();
    job_.reset();
    if (made.same || key != seen_) {
        return; // the one there is still fits, or an edit has overtaken this
    }
    if (!made.error.empty()) {
        error_ = std::move(made.error);
        log::warn("contact sounds: {}", error_);
        return;
    }
    if (made.sounds == nullptr) {
        any_ = false; // stopped: make it again
        return;
    }
    sounds_ = std::move(made.sounds);
    print_ = made.print;
    engine.contactScans()->put(sounds_->scan);
    if (engine.player() != nullptr && engine.hasAudio()) {
        engine.player()->setUnder(sounds_->under);
    }
}

void ContactSoundPreview::playAlone(Engine& engine, float gain) {
    if (engine.player() == nullptr || sounds_ == nullptr || sounds_->played == 0 || engine.hasAudio() || engine.hasLiveInput()) {
        alone_.reset();
        return;
    }
    if (alone_ == nullptr) {
        alone_ = makeAlone_();
        if (auto r = alone_->setSource(std::make_shared<const audio::AudioFile>(
                audio::withUnder(nullptr, *sounds_->under, sounds_->sampleRate)));
            !r) {
            log::warn("contact sounds: {}", r.error().message);
        }
    }
    if (!alone_->hasSource()) {
        return;
    }
    alone_->followDefaultOutput();
    alone_->setVolume(engine.volume() * gain);
    const double at = engine.positionSeconds();
    const bool wants = engine.isPlaying() && engine.transport().rate() == 1.0 && at < alone_->durationSeconds();
    if (!wants) {
        alone_->pause();
    } else if (!alone_->isPlaying() || std::abs(alone_->positionSeconds() - at) > 0.08) {
        alone_->seekSeconds(at);
        static_cast<void>(alone_->play());
    }
}

void ContactSoundPreview::update(Engine& engine, double now) {
    const scene::Composition* const composition = engine.composition();
    const bool any = composition != nullptr && contact::playsSounds(composition->contactRules());
    const ContactScanKey key = any ? contactScanKey(engine) : ContactScanKey{};
    if (job_ != nullptr && (!any || key != job_->key)) {
        job_->stop = true;
    }
    if (job_ != nullptr && job_->made.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        finish(engine);
    }
    if (!any) {
        if (sounds_ != nullptr) {
            drop(engine);
        }
        any_ = false;
        state_ = State::None;
        return;
    }
    if (key != seen_) {
        if (key.audio != seen_.audio) {
            drop(engine); // it lay under another song
        }
        seen_ = key;
        changedAt_ = now;
    }
    if (job_ != nullptr && job_->differs && sounds_ != nullptr) {
        drop(engine);
    }
    const float gain = contactSoundGain(engine);
    if (engine.player() != nullptr) {
        engine.player()->setUnderGain(gain);
    }
    if (gain > 0.0f && job_ == nullptr && !(any_ && madeFor_ == seen_) && now - changedAt_ >= kSettles) {
        start(engine);
    }
    playAlone(engine, gain);
    state_ = gain <= 0.0f ? State::Off : !error_.empty() ? State::Failed : sounds_ != nullptr ? State::Ready : State::Making;
}

} // namespace avgen::app
