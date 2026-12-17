#include "ui/draft/draft_model.hpp"

#include "core/log.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <algorithm>

namespace avgen::ui::draft {

using nlohmann::json;
namespace tool = session::tool;

DraftModel::DraftModel(session::SessionClient& client, studio::StudioStore& store)
    : client_(&client), store_(&store) {}

SwitchFacts DraftModel::switchFacts() const {
    SwitchFacts f;
    f.workspaceHasSwitch = store_->workspace.current != shell::WorkspaceId::Perform;
    f.projectOpen = store_->session.projectOpen();
    f.setModeGate = store_->availability.gate(tool::view_set_mode);
    f.showActive = store_->show.active;
    f.showReasons = store_->show.reasons;
    f.draft = report_.draft;
    return f;
}

CaptureFacts DraftModel::captureFacts() const {
    CaptureFacts cf;
    cf.projectOpen = store_->session.projectOpen();
    cf.folderKnown = host.projectFolder && !host.projectFolder().empty();
    cf.captureGate = store_->availability.gate(tool::render_capture);
    cf.showActive = store_->show.active;
    cf.running = capture_.busy();
    return cf;
}

void DraftModel::toast(const std::string& title, const std::string& body, studio::Severity severity) {
    studio::Notification n;
    n.severity = severity;
    n.title = title;
    n.body = body;
    n.source = "Draft view";
    (void)store_->notify(std::move(n), now_);
}

void DraftModel::update(Clock::time_point now, double dt) {
    now_ = now;
    if (store_->session.generation != generation_) {
        generation_ = store_->session.generation;
        report_ = {};
        forced_.clear();
        capture_.reset();
        particles_.clear();
        sessionOverrides_.clear();
        sessionClock_.clear();
        hidden_.clear();
        read_ = {};
    }
    if (!store_->session.projectOpen()) {
        return;
    }
    // The one read per frame: a cheap struct copy on the engine's side (A3 4.6 rule 1). Skipped on a host with no
    // viewport (the gate says why) and while a read is still in flight.
    if (!read_.pending() && store_->availability.gate(tool::view_get_state).visible()) {
        session::CallSpec spec;
        spec.onDone = [this](const api::CallResult& r) {
            if (r.success) {
                report_ = parseReport(r.result);
                hidden_ = report_.hidden;
                store_->setView(report_.draft ? studio::ViewChoice::Draft : studio::ViewChoice::Full);
            }
        };
        read_ = client_->call(tool::view_get_state, json::object(), std::move(spec));
    }
    forced_.update(report_, store_->show.active, now);
    const bool playing = host.playing && host.playing();
    particles_.update(playing, dt);
    if (host.key) {
        const StillKey key = host.key();
        capture_.update(store_->jobs.jobs, key, generation_, now);
        if (capture_.takeDropped()) {
            log::info("draft: the full frame was dropped, the view moved on; it stays in Results");
        }
    }
    if (const std::string note = capture_.takeNote(); !note.empty()) {
        log::info("draft: full frame: {}", note);
        toast("Full frame", note, capture_.phase() == ViewCapture::Phase::Failed ? studio::Severity::Error
                                                                                  : studio::Severity::Info);
    }
}

void DraftModel::setMode(bool draft) {
    json args{{"mode", draft ? "draft" : "full"}};
    if (draft && !sessionOverrides_.empty()) {
        json features = json::object();
        for (const auto& [f, t] : sessionOverrides_) {
            features[f] = t;
        }
        args["features"] = std::move(features);
    }
    if (draft && !sessionClock_.empty()) {
        args["clock"] = sessionClock_;
    }
    // The Layers panel's switches ride along in either view: a Full | Draft switch never turns a layer back on.
    if (!hidden_.empty()) {
        args["hidden"] = hidden_;
    }
    session::CallSpec spec;
    spec.route = session::Route::Inline; // cheap and ordered: the next frame draws what was asked
    spec.onDone = [this](const api::CallResult& r) {
        if (r.success) {
            report_ = parseReport(r.result);
            hidden_ = report_.hidden;
            store_->setView(report_.draft ? studio::ViewChoice::Draft : studio::ViewChoice::Full);
            switchNote_.clear();
            forced_.clear();
            return;
        }
        // A refusal shows its own recovery text and is not retried or queued.
        std::string why = r.error ? r.error->message : std::string("The view could not be switched.");
        if (r.error && !r.error->recovery.empty()) {
            why += " " + r.error->recovery;
        }
        switchNote_ = why;
        toast("Draft view", why, studio::Severity::Warning);
    };
    (void)client_->call(tool::view_set_mode, std::move(args), std::move(spec));
}

void DraftModel::setOverride(const std::string& feature, const std::string& treatment) {
    auto it = std::find_if(sessionOverrides_.begin(), sessionOverrides_.end(),
                           [&](const auto& p) { return p.first == feature; });
    if (it == sessionOverrides_.end()) {
        sessionOverrides_.emplace_back(feature, treatment);
    } else {
        it->second = treatment;
    }
    setMode(true);
}

void DraftModel::setLayerHidden(const std::string& feature, bool hidden) {
    const auto it = std::find(hidden_.begin(), hidden_.end(), feature);
    if (hidden && it == hidden_.end()) {
        hidden_.push_back(feature);
    } else if (!hidden && it != hidden_.end()) {
        hidden_.erase(it);
    }
    setMode(report_.draft);
}

void DraftModel::showAllLayers() {
    hidden_.clear();
    setMode(report_.draft);
}

void DraftModel::setClock(const std::string& clock) {
    sessionClock_ = clock;
    setMode(true);
}

void DraftModel::resetOverrides() {
    sessionOverrides_.clear();
    sessionClock_.clear();
    // The engine applies the project's editor.draft block and its default clock when a request carries no overrides.
    setMode(true);
}

void DraftModel::renderThisView() {
    if (!host.key || !host.projectFolder) {
        return;
    }
    const std::filesystem::path folder = host.projectFolder();
    if (folder.empty()) {
        return;
    }
    (void)capture_.request(*client_, host.key(), folder, generation_);
}

} // namespace avgen::ui::draft
