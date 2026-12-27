#include "graph/detail.hpp"
#include "app/contact_scan.hpp"

#include "app/engine.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"

#include <algorithm>
#include <chrono>

namespace avgen::app {

ContactScanKey contactScanKey(const Engine& engine) {
    ContactScanKey key;
    key.project = engine.revisions().project;
    key.audio = engine.audioRevision();
    key.stems = engine.stemsRevision();
    key.fps = engine.renderSettings().fps > 0.0 ? engine.renderSettings().fps : 60.0;
    return key;
}

double pieceSeconds(const Engine& engine) { return std::max(engine.durationSeconds(), engine.sequence().duration()); }

void ContactScans::put(std::shared_ptr<const ContactScan> scan) {
    const std::lock_guard lock(mutex_);
    latest_ = std::move(scan);
}

std::shared_ptr<const ContactScan> ContactScans::latest() const {
    const std::lock_guard lock(mutex_);
    return latest_;
}

void ContactScans::start(Running running) {
    const std::lock_guard lock(mutex_);
    running_ = std::move(running);
}

void ContactScans::finish(const std::string& job) {
    const std::lock_guard lock(mutex_);
    if (running_.job == job) {
        running_ = {};
    }
}

ContactScans::Running ContactScans::running() const {
    const std::lock_guard lock(mutex_);
    return running_;
}

std::vector<contact::Answer> ContactScan::answers(double from, double to) const {
    std::vector<contact::Answer> out;
    if (responder.idle()) {
        return out;
    }
    // Those after `to` can take an answer's place, so they are asked about too; and those before `from` a sound's.
    const double first = responder.wants(contact::Do::Sound) ? 0.0 : from;
    const double last = responder.wants(contact::Do::Mark) ? seconds : to + responder.longest();
    std::vector<contact::Cause> causes;
    for (std::uint32_t i = 0; i < log.records().size(); ++i) {
        const contact::Record& r = log.records()[i];
        if (r.state == contact::State::Touched && r.begin >= first && r.begin <= last) {
            causes.push_back(contact::causeOf(log, i, responder.rules()));
        }
    }
    for (const crowd::Footfall& f : crowd.feet) {
        if (f.at >= first && f.at <= last) {
            causes.push_back(contact::causeOf(f, crowdGroups[f.agent], crowdSurfaces[f.surface]));
        }
    }
    if (responder.wants(contact::Do::Mark)) {
        contact::Cause cause;
        for (std::uint32_t i = 0; i < log.path().size(); ++i) {
            if (contact::causeOf(log, i, responder.rules(), cause) && cause.at >= first && cause.at <= last) {
                causes.push_back(cause);
            }
        }
    }
    responder.all(causes, out);
    std::erase_if(out, [&](const contact::Answer& a) { return a.cause.at < from || a.cause.at > to; });
    return out;
}

Result<std::shared_ptr<const ContactScan>> scanContacts(const std::filesystem::path& project, const ContactScanKey& key,
                                                        double seconds, const ContactScanProgress& progress) {
    const auto started = std::chrono::steady_clock::now();
    const auto proceed = [&](double fraction) { return !progress || progress(fraction); };
    if (!proceed(0.0)) {
        return std::shared_ptr<const ContactScan>{};
    }
    Engine engine(EngineMode::Offline);
    graph::detail::PrivateSourceDirectory ownGraphFolder; // ADR-3356: what this load sets is this thread's, not the open project's
    engine.setLiveControl(false);
    engine.setOffMainThread(true);
    if (auto r = engine.loadProject(project); !r) {
        return std::unexpected(r.error());
    }
    auto scan = std::make_shared<ContactScan>();
    scan->key = key;
    scan->seconds = std::max(seconds, 0.0);
    scene::Composition* const composition = engine.composition();
    if (composition != nullptr) {
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
        engine.setSeekFrameRate(key.fps);
        composition->setContactRecording(true);
        composition->setContactResponses(false); // nothing here is drawn
        composition->setContactMeasuring(true);
        FrameTime first;
        engine.update(first); // the first frame, which finishes setting the piece up
        // In stretches, each going on from the checkpoints of the one before: somewhere to stop, and to say how far.
        const double stretch = std::max(5.0, scan->seconds / 25.0);
        for (double to = std::min(stretch, scan->seconds);; to = std::min(to + stretch, scan->seconds)) {
            engine.seekSeconds(to);
            scan->exact = scan->exact && composition->entityWorld().lastSeekWork().exact;
            if (!proceed(0.1 + 0.8 * (scan->seconds > 0.0 ? to / scan->seconds : 1.0))) {
                return std::shared_ptr<const ContactScan>{};
            }
            if (to >= scan->seconds) {
                break;
            }
        }
        bool stopped = false;
        scan->crowd = composition->tallyCrowd(scan->seconds, [&] {
            stopped = !proceed(0.95);
            return stopped;
        });
        if (stopped) {
            return std::shared_ptr<const ContactScan>{};
        }
        for (const auto& person : composition->navigatedCrowd().agents()) {
            scan->crowdGroups.push_back(composition->crowdDesc().groups[static_cast<std::size_t>(person.group)].name);
        }
        scan->crowdSurfaces = composition->crowdSurfaces();
        scan->responder = composition->contactResponder();
        scan->carries = composition->carryReports();
        const contact::Recorder& recorder = *composition->contacts();
        scan->log = recorder.log();
        for (const auto& entity : composition->entityWorld().entities()) {
            const auto& does = entity->behaviors();
            scan->steers = scan->steers || entity->desc().motionMatching.enabled ||
                           std::any_of(does.begin(), does.end(), [](const auto& b) { return b->historySteps() < 0; });
        }
        scan->drawn = composition->drawnFeet();
        scan->plants = recorder.plants();
        for (std::size_t i = 0; i < recorder.bodies().size(); ++i) {
            const contact::Body& body = recorder.bodies()[i];
            scan->bodies.push_back({body.name, body.skeleton != nullptr, recorder.parts(i)});
        }
    }
    scan->tookSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return std::shared_ptr<const ContactScan>(std::move(scan));
}

} // namespace avgen::app
