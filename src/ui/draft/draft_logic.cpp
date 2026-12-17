#include "ui/draft/draft_logic.hpp"

#include "ui/session/tool_ids.gen.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::draft {

using nlohmann::json;
namespace tool = session::tool;

namespace {

std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

float dot(const std::array<float, 3>& a, const std::array<float, 3>& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

std::array<float, 3> direction(const StillKey& k) {
    std::array<float, 3> d{k.aim[0] - k.eye[0], k.aim[1] - k.eye[1], k.aim[2] - k.eye[2]};
    const float n = std::sqrt(dot(d, d));
    if (n > 1e-9f) {
        for (float& v : d) {
            v /= n;
        }
    }
    return d;
}

float distance(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    const std::array<float, 3> d{a[0] - b[0], a[1] - b[1], a[2] - b[2]};
    return std::sqrt(dot(d, d));
}

} // namespace

// ---- the state report ---------------------------------------------------------------------------------------------

std::string treatmentWord(const std::string& treatment) {
    if (treatment == "standin") {
        return "stand-in";
    }
    return treatment;
}

std::string Row::segment() const {
    if (treatment == "standin" && !standIn.empty()) {
        return label + ": " + standIn;
    }
    return label + ": " + treatmentWord(treatment);
}

const Row* Report::row(const std::string& feature) const {
    for (const Row& r : rows) {
        if (r.feature == feature) {
            return &r;
        }
    }
    return nullptr;
}

std::string Report::treatmentOf(const std::string& feature) const {
    if (const Row* r = row(feature)) {
        return r->treatment;
    }
    return "full";
}

Report parseReport(const json& j) {
    Report r;
    if (!j.is_object()) {
        return r;
    }
    r.known = true;
    r.draft = str(j, "mode") == "draft";
    if (const auto it = j.find("reason"); it != j.end() && it->is_string()) {
        r.reason = it->get<std::string>();
    }
    if (const auto it = j.find("clock"); it != j.end() && it->is_string()) {
        r.clock = it->get<std::string>();
    }
    if (const auto it = j.find("features"); it != j.end() && it->is_array()) {
        for (const json& f : *it) {
            if (!f.is_object()) {
                continue;
            }
            Row row;
            row.feature = str(f, "feature");
            row.label = str(f, "label");
            row.treatment = str(f, "treatment");
            row.standIn = str(f, "standIn");
            row.detail = str(f, "detail");
            if (!row.feature.empty()) {
                r.rows.push_back(std::move(row));
            }
        }
    }
    for (const char* key : {"present", "hidden"}) {
        if (const auto it = j.find(key); it != j.end() && it->is_array()) {
            std::vector<std::string>& into = std::string_view(key) == "present" ? r.present : r.hidden;
            for (const json& id : *it) {
                if (id.is_string()) {
                    into.push_back(id.get<std::string>());
                }
            }
        }
    }
    if (const auto it = j.find("declared"); it != j.end() && it->is_array()) {
        for (const json& d : *it) {
            if (!d.is_object()) {
                continue;
            }
            Declared decl;
            decl.feature = str(d, "feature");
            decl.label = str(d, "label");
            decl.defaultTreatment = str(d, "defaultTreatment");
            if (const auto s = d.find("supported"); s != d.end() && s->is_array()) {
                for (const json& t : *s) {
                    if (t.is_string()) {
                        decl.supported.push_back(t.get<std::string>());
                    }
                }
            }
            if (!decl.feature.empty()) {
                r.declared.push_back(std::move(decl));
            }
        }
    }
    return r;
}

std::vector<Layer> layerList(const Report& report) {
    std::vector<Layer> out;
    for (const Declared& d : report.declared) {
        const bool hideable = std::find(d.supported.begin(), d.supported.end(), "hidden") != d.supported.end();
        const bool has = std::find(report.present.begin(), report.present.end(), d.feature) != report.present.end();
        if (!hideable || !has) {
            continue;
        }
        const bool off = std::find(report.hidden.begin(), report.hidden.end(), d.feature) != report.hidden.end();
        out.push_back({d.feature, d.feature == "volume" ? std::string("Fog") : d.label, !off});
    }
    return out;
}

std::string layersTitle(const Report& report) {
    const std::vector<Layer> layers = layerList(report);
    const auto off = std::count_if(layers.begin(), layers.end(), [](const Layer& l) { return !l.on; });
    return off > 0 ? fmt::format("Layers ({} off)", off) : std::string("Layers");
}

std::vector<std::string> badgeSegments(const Report& report) {
    std::vector<std::string> out;
    if (!report.draft) {
        return out;
    }
    out.emplace_back("DRAFT");
    for (const Row& row : report.rows) {
        out.push_back(row.segment());
    }
    out.push_back("Clock: " + report.clock);
    return out;
}

std::string badgeText(const Report& report) {
    std::string text;
    for (const std::string& s : badgeSegments(report)) {
        text += text.empty() ? s : " \xC2\xB7 " + s;
    }
    return text;
}

std::string rowTooltip(const Row& row) { return row.detail; }

// ---- the switch ---------------------------------------------------------------------------------------------------

SwitchView switchView(const SwitchFacts& f) {
    SwitchView v;
    if (!f.workspaceHasSwitch || !f.setModeGate.visible()) {
        return v; // Absent
    }
    if (!f.projectOpen) {
        v.state = SwitchState::Disabled;
        v.reason = "Open a project to use the Draft view.";
        return v;
    }
    if (f.showActive && !f.draft) {
        std::string why;
        for (const std::string& r : f.showReasons) {
            why += why.empty() ? r : ", " + r;
        }
        v.state = SwitchState::Disabled;
        v.reason = why.empty() ? "An audience is watching: the final picture is shown."
                               : fmt::format("An audience is watching ({}): the final picture is shown.", why);
        return v;
    }
    if (!f.setModeGate.enabled() && f.setModeGate.state != session::GateState::Busy) {
        v.state = SwitchState::Disabled;
        v.reason = f.setModeGate.reason;
        v.canLeaveDraft = f.draft;
        return v;
    }
    v.state = SwitchState::Enabled;
    v.canLeaveDraft = true;
    return v;
}

void ForcedChip::update(const Report& report, bool showActive, Clock::time_point now) {
    const bool forced = !report.draft && report.reason && *report.reason != "requested" &&
                        (*report.reason == "output open" || *report.reason == "share open" ||
                         *report.reason == "performance mode");
    if (forced) {
        if (showActive) {
            expired_ = false;
        }
        if (expired_) {
            return; // the five seconds are over and the engine still names a reason it no longer holds
        }
        if (reason_ != *report.reason || showActive) {
            goneAt_.reset();
        }
        reason_ = *report.reason;
        if (!showActive) { // the engine still reports it, but nothing forces it now: the 5 s clock starts
            if (!goneAt_) {
                goneAt_ = now;
            }
            if (now - *goneAt_ >= kFor) {
                reason_.clear();
                goneAt_.reset();
                expired_ = true;
            }
        }
        return;
    }
    expired_ = false;
    if (reason_.empty()) {
        return;
    }
    if (report.draft) {
        reason_.clear(); // back in Draft
        goneAt_.reset();
        return;
    }
    if (!goneAt_) {
        goneAt_ = now;
    }
    if (now - *goneAt_ >= kFor) {
        reason_.clear();
        goneAt_.reset();
    }
}

std::optional<std::string> ForcedChip::text() const {
    if (reason_.empty()) {
        return std::nullopt;
    }
    return "FULL \xC2\xB7 " + reason_;
}

// ---- the still's key ----------------------------------------------------------------------------------------------

std::string keyDifference(const StillKey& a, const StillKey& b) {
    if (a.draft != b.draft) {
        return "view mode";
    }
    if (a.projectRevision != b.projectRevision) {
        return "project";
    }
    if (a.sceneRevision != b.sceneRevision) {
        return "scene";
    }
    if (std::fabs(a.time - b.time) > 1e-9) {
        return "time";
    }
    if (a.canvasWidth != b.canvasWidth || a.canvasHeight != b.canvasHeight) {
        return "canvas size";
    }
    if (distance(a.eye, b.eye) > 1e-4f || distance(a.aim, b.aim) > 1e-4f) {
        return "camera";
    }
    const std::array<float, 3> da = direction(a);
    const std::array<float, 3> db = direction(b);
    const std::array<float, 3> cross{da[1] * db[2] - da[2] * db[1], da[2] * db[0] - da[0] * db[2],
                                     da[0] * db[1] - da[1] * db[0]};
    const float degrees = std::atan2(std::sqrt(dot(cross, cross)), dot(da, db)) * 57.2957795f;
    if (degrees > 0.01f || std::fabs(a.fovDegrees - b.fovDegrees) > 0.01f) {
        return "camera";
    }
    return {};
}

// ---- Render this view ---------------------------------------------------------------------------------------------

session::Gate captureGate(const CaptureFacts& f) {
    if (!f.captureGate.visible()) {
        return f.captureGate; // Hidden: not in this build
    }
    if (!f.projectOpen) {
        return {session::GateState::Disabled, "Open a project first.", {}};
    }
    if (!f.folderKnown) {
        return {session::GateState::Disabled, "Save the project first: the full frame is written beside it.", {}};
    }
    if (f.running) {
        return {session::GateState::Busy, "A full frame is already rendering.", {}};
    }
    if (f.showActive) {
        return {session::GateState::Busy, "A show is running: nothing renders on top of it.", "when the show ends"};
    }
    return f.captureGate;
}

std::pair<int, int> stillSize(int w, int h, int maxLong) {
    if (w <= 0 || h <= 0) {
        return {maxLong, maxLong * 9 / 16};
    }
    const int lng = std::max(w, h);
    if (lng <= maxLong) {
        return {w, h};
    }
    const double s = static_cast<double>(maxLong) / lng;
    return {std::max(1, static_cast<int>(std::lround(w * s))), std::max(1, static_cast<int>(std::lround(h * s)))};
}

json captureArgs(const StillKey& key, const std::string& relativePath, int width, int height) {
    return json{{"camera", "viewport"}, {"view", "full"},   {"history", "seek"}, {"time", key.time},
                {"width", width},       {"height", height}, {"path", relativePath}};
}

std::string capturePath(std::uint64_t serial) { return fmt::format("renders/view/view-{:04}.png", serial); }

std::string agoText(std::chrono::seconds age) {
    const long s = static_cast<long>(std::max<std::int64_t>(0, age.count()));
    if (s < 60) {
        return fmt::format("{} s ago", s);
    }
    if (s < 3600) {
        return fmt::format("{} min ago", s / 60);
    }
    return fmt::format("{} h ago", s / 3600);
}

std::string stillChipText(std::chrono::seconds age) {
    return fmt::format("FULL \xC2\xB7 offline path \xC2\xB7 {}", agoText(age));
}

std::string ViewCapture::takeNote() {
    std::string n = std::move(note_);
    note_.clear();
    return n;
}

std::string ViewCapture::progressText() const {
    if (phase_ == Phase::Submitting) {
        return "Rendering full frame \xC2\xB7 starting";
    }
    if (phase_ != Phase::Running) {
        return {};
    }
    if (view_.heldOrWaiting()) {
        return "Full frame: " + view_.phase;
    }
    std::string text = "Rendering full frame";
    if (!view_.phase.empty() && view_.phase != "queued") {
        text += " \xC2\xB7 " + view_.phase;
    } else if (view_.phase == "queued") {
        text += " \xC2\xB7 queued";
    }
    if (progress_ > 0.0 && progress_ < 1.0) {
        text += fmt::format(" {:.0f}%", progress_ * 100.0);
    }
    if (cancelAsked_) {
        text += " \xC2\xB7 cancelling";
    }
    return text;
}

std::optional<json> ViewCapture::begin(const StillKey& key, const std::filesystem::path& projectFolder,
                                       std::uint64_t generation) {
    if (busy()) {
        return std::nullopt;
    }
    phase_ = Phase::Submitting;
    asked_ = key;
    generation_ = generation;
    job_.clear();
    error_.clear();
    note_.clear();
    changedWhileRunning_ = false;
    cancelAsked_ = false;
    view_ = {};
    progress_ = 0.0;
    const auto [w, h] = stillSize(key.canvasWidth, key.canvasHeight);
    const std::string rel = capturePath(++serial_);
    file_ = projectFolder / rel;
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    return captureArgs(key, rel, w, h);
}

void ViewCapture::submitted(const api::CallResult& r) {
    if (phase_ != Phase::Submitting) {
        return; // reset, or another request since
    }
    if (r.success && r.result.is_object() && r.result.contains("job") && r.result["job"].is_string()) {
        job_ = r.result["job"].get<std::string>();
        phase_ = Phase::Running;
        if (const auto p = r.result.find("path"); p != r.result.end() && p->is_string()) {
            file_ = p->get<std::string>(); // the engine's absolute path
        }
        return;
    }
    phase_ = Phase::Failed;
    error_ = r.error ? r.error->message : std::string("The full frame could not be started.");
    if (r.error && !r.error->recovery.empty()) {
        error_ += " " + r.error->recovery;
    }
    note_ = error_;
}

bool ViewCapture::request(session::SessionClient& client, const StillKey& key,
                          const std::filesystem::path& projectFolder, std::uint64_t generation) {
    const std::optional<json> args = begin(key, projectFolder, generation);
    if (!args) {
        return false;
    }
    session::CallSpec spec;
    const std::uint64_t serial = serial_;
    spec.onDone = [this, serial, generation](const api::CallResult& r) {
        if (serial == serial_ && generation == generation_) {
            submitted(r);
        }
    };
    (void)client.call(tool::render_capture, *args, std::move(spec));
    return true;
}

void ViewCapture::cancel(session::SessionClient& client) {
    if (phase_ != Phase::Running || job_.empty() || cancelAsked_) {
        return;
    }
    cancelAsked_ = true;
    (void)client.call(tool::job_cancel, json{{"job", job_}});
}

void ViewCapture::update(const std::vector<session::JobEntry>& jobs, const StillKey& now, std::uint64_t generation,
                         Clock::time_point at) {
    if (generation != generation_ && phase_ != Phase::Idle) {
        reset();
        return;
    }
    switch (phase_) {
    case Phase::Submitting:
    case Phase::Running: {
        if (stillStale(asked_, now)) {
            changedWhileRunning_ = true; // the answer will not be overlaid
        }
        if (phase_ != Phase::Running) {
            return;
        }
        const session::JobEntry* mine = nullptr;
        for (const session::JobEntry& e : jobs) {
            if (e.job.id == job_) {
                mine = &e;
                break;
            }
        }
        if (mine == nullptr) {
            return;
        }
        view_ = mine->job;
        progress_ = mine->job.progress;
        if (!mine->job.finished()) {
            return;
        }
        if (mine->job.state == api::JobState::Succeeded) {
            last_ = file_;
            still_.file = file_;
            still_.key = asked_;
            still_.finished = at;
            if (changedWhileRunning_) {
                phase_ = Phase::Late;
                note_ = "Full frame ready (the view has changed since). It is in Results.";
            } else {
                phase_ = Phase::Ready;
            }
        } else if (mine->job.state == api::JobState::Cancelled) {
            phase_ = Phase::Idle;
        } else {
            phase_ = Phase::Failed;
            error_ = mine->job.errorMessage.empty() ? std::string("The full frame failed.") : mine->job.errorMessage;
            note_ = error_;
        }
        return;
    }
    case Phase::Ready:
        if (stillStale(still_.key, now)) {
            phase_ = Phase::Idle; // dropped, not dimmed; the file stays an output with its manifest
            dropped_ = true;
        }
        return;
    case Phase::Late:
    case Phase::Failed:
    case Phase::Idle:
        return;
    }
}

void ViewCapture::reset() {
    phase_ = Phase::Idle;
    job_.clear();
    last_.reset();
    note_.clear();
    error_.clear();
    dropped_ = false;
    changedWhileRunning_ = false;
    cancelAsked_ = false;
    view_ = {};
    progress_ = 0.0;
}

void ViewCapture::dismiss() {
    if (phase_ == Phase::Ready || phase_ == Phase::Late || phase_ == Phase::Failed) {
        phase_ = Phase::Idle;
    }
}

// ---- the particle pre-roll badge ----------------------------------------------------------------------------------

void ParticleSettle::scrubbed(double time, double prerollSeconds) {
    (void)time;
    needed_ = std::max(0.0, prerollSeconds);
    played_ = 0.0;
}

void ParticleSettle::update(bool playing, double dt) {
    if (needed_ <= 0.0) {
        return;
    }
    // Playback is what refills the pools; a parked transport adds nothing.
    if (playing) {
        played_ += std::max(0.0, dt);
    }
}

std::string ParticleSettle::text(bool playing) const {
    return playing ? "Particles settling" : "Particles may differ from the render";
}

std::string ParticleSettle::tooltip() {
    return "The viewport has not played the particles in since you moved the playhead, so emitters that were already "
           "running can look different here. \"Render this view\" draws the exact frame.";
}

// ---- the held frame -----------------------------------------------------------------------------------------------

bool HeldFrame::hold(const HeldFrameFacts& facts) {
    if (!facts.eligible()) {
        last_ = facts;
        same_ = 0;
        holding_ = false;
        ++drawn_;
        return false;
    }
    if (last_ && *last_ == facts) {
        ++same_;
    } else {
        same_ = 0;
    }
    last_ = facts;
    holding_ = same_ >= kSettle;
    if (holding_) {
        ++held_;
    } else {
        ++drawn_;
    }
    return holding_;
}

} // namespace avgen::ui::draft
