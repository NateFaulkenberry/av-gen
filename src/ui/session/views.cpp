#include "ui/session/views.hpp"

#include <array>

namespace avgen::ui::session {

using nlohmann::json;

namespace {

// Tolerant readers: a missing key keeps the default; a present key of the wrong type is a problem.
struct Reader {
    const json& j;
    std::string where;
    std::vector<std::string>* problems;

    void note(std::string_view key, std::string_view want) const {
        if (problems != nullptr) {
            problems->push_back(where + "." + std::string(key) + ": expected " + std::string(want));
        }
    }
    [[nodiscard]] const json* find(std::string_view key) const {
        if (!j.is_object()) {
            return nullptr;
        }
        const auto it = j.find(key);
        return it == j.end() || it->is_null() ? nullptr : &*it;
    }
    void str(std::string_view key, std::string& out) const {
        if (const json* v = find(key)) {
            v->is_string() ? void(out = v->get<std::string>()) : note(key, "a string");
        }
    }
    void boolean(std::string_view key, bool& out) const {
        if (const json* v = find(key)) {
            v->is_boolean() ? void(out = v->get<bool>()) : note(key, "a boolean");
        }
    }
    template <typename T>
    void integer(std::string_view key, T& out) const {
        if (const json* v = find(key)) {
            v->is_number_integer() ? void(out = v->get<T>()) : note(key, "an integer");
        }
    }
    void number(std::string_view key, double& out) const {
        if (const json* v = find(key)) {
            v->is_number() ? void(out = v->get<double>()) : note(key, "a number");
        }
    }
    [[nodiscard]] Reader child(std::string_view key) const {
        static const json kNull;
        const json* v = find(key);
        if (v != nullptr && !v->is_object()) {
            note(key, "an object");
            v = nullptr;
        }
        return Reader{v != nullptr ? *v : kNull, where + "." + std::string(key), problems};
    }
};

std::vector<ToolReason> reasons(const json* list) {
    std::vector<ToolReason> out;
    if (list == nullptr || !list->is_array()) {
        return out;
    }
    for (const json& e : *list) {
        if (e.is_object() && e.contains("name") && e["name"].is_string()) {
            out.push_back({e["name"].get<std::string>(), e.value("reason", std::string{})});
        }
    }
    return out;
}

} // namespace

RevisionsView parseRevisions(const json& j, std::vector<std::string>* problems) {
    RevisionsView v;
    const Reader r{j, "revisions", problems};
    r.integer("project", v.project);
    r.integer("scene", v.scene);
    r.integer("savedAt", v.savedAt);
    r.boolean("dirty", v.dirty);
    return v;
}

TransactionView parseTransaction(const json& j, std::vector<std::string>* problems) {
    TransactionView v;
    const Reader r{j, "transaction", problems};
    r.str("id", v.id);
    r.str("label", v.label);
    r.str("state", v.state);
    r.boolean("partial", v.partial);
    r.integer("calls", v.calls);
    r.integer("editState", v.editState);
    if (const json* rev = r.find("revisions"); rev != nullptr && rev->is_object()) {
        v.revisions = parseRevisions(*rev, problems);
    }
    return v;
}

json assetReportOf(const json& source) {
    static constexpr const char* kKeys[] = {"projectFolder",  "assetRoot",      "assetRootState", "degraded",
                                            "unresolvedCount", "unresolved",     "externalCount",  "external",
                                            "unmanagedCount",  "unmanaged"};
    json out = nullptr;
    if (!source.is_object()) {
        return out;
    }
    for (const char* key : kKeys) {
        if (const auto it = source.find(key); it != source.end()) {
            if (out.is_null()) {
                out = json::object();
            }
            out[key] = *it;
        }
    }
    return out;
}

SessionInfoView parseSessionInfo(const json& j, std::vector<std::string>* problems) {
    SessionInfoView v;
    const Reader r{j, "session.info", problems};
    r.integer("session", v.session);
    r.str("state", v.state);
    r.str("policy", v.policy);
    r.str("transactionSink", v.transactionSink);
    const Reader client = r.child("client");
    client.str("kind", v.clientKind);
    client.str("name", v.clientName);
    const Reader version = r.child("version");
    version.integer("api", v.apiLevel);
    version.str("engine", v.engineVersion);
    const Reader project = r.child("project");
    project.str("state", v.project.state);
    project.str("file", v.project.file);
    project.str("folder", v.project.folder);
    project.boolean("writable", v.project.writable);
    project.boolean("hasComposition", v.project.hasComposition);
    v.project.assets = assetReportOf(j.contains("project") ? j.at("project") : json());
    if (const json* rev = r.find("revisions")) {
        v.revisions = parseRevisions(*rev, problems);
    }
    const Reader show = r.child("show");
    show.boolean("active", v.show.active);
    if (const json* list = show.find("reasons"); list != nullptr && list->is_array()) {
        for (const json& e : *list) {
            if (e.is_string()) {
                v.show.reasons.push_back(e.get<std::string>());
            }
        }
    }
    if (const json* left = show.find("remainingSeconds"); left != nullptr && left->is_number()) {
        v.show.remainingSeconds = left->get<double>();
    }
    if (const json* lock = show.find("gpuLock"); lock != nullptr && lock->is_object()) {
        GpuLockView g;
        const Reader l{*lock, "session.info.show.gpuLock", problems};
        l.boolean("held", g.held);
        l.boolean("contended", g.contended);
        l.integer("attempts", g.attempts);
        const Reader holder = l.child("holder");
        holder.integer("pid", g.holderPid);
        holder.str("name", g.holderName);
        v.show.gpuLock = g;
    }
    const Reader time = r.child("timePolicy");
    time.str("policy", v.timePolicy.policy);
    time.str("effective", v.timePolicy.effective);
    time.number("renderTime", v.timePolicy.renderTime);
    if (const json* t = r.find("transaction"); t != nullptr && t->is_object()) {
        v.transaction = parseTransaction(*t, problems);
    }
    const Reader tools = r.child("tools");
    tools.integer("supported", v.tools.supported);
    tools.integer("available", v.tools.available);
    tools.integer("permitted", v.tools.permitted);
    v.tools.unavailable = reasons(tools.find("unavailable"));
    v.tools.notPermitted = reasons(tools.find("notPermitted"));
    return v;
}

std::optional<api::JobState> parseJobState(std::string_view name) {
    for (const api::JobState s : {api::JobState::Queued, api::JobState::Preparing, api::JobState::Running,
                                  api::JobState::Succeeded, api::JobState::Failed, api::JobState::Cancelled}) {
        if (name == api::jobStateName(s)) {
            return s;
        }
    }
    return std::nullopt;
}

JobView parseJob(const json& j, std::vector<std::string>* problems) {
    JobView v;
    const Reader r{j, "job", problems};
    r.str("id", v.id);
    r.str("tool", v.tool);
    r.str("kind", v.kind);
    r.str("phase", v.phase);
    r.number("progress", v.progress);
    r.integer("framesDone", v.framesDone);
    r.integer("framesTotal", v.framesTotal);
    r.boolean("cancelRequested", v.cancelRequested);
    std::string state;
    r.str("state", state);
    if (const auto s = parseJobState(state)) {
        v.state = *s;
    } else if (!state.empty()) {
        r.note("state", "a job state");
    }
    if (const json* e = r.find("error"); e != nullptr && e->is_object()) {
        v.errorCode = e->value("code", std::string{});
        v.errorMessage = e->value("message", std::string{});
    }
    return v;
}

JobView jobViewOf(const api::JobRecord& record) {
    JobView v;
    v.id = record.id;
    v.tool = record.tool;
    v.kind = record.kind;
    v.state = record.state;
    v.phase = record.phase;
    v.progress = record.progress;
    v.framesDone = record.framesDone;
    v.framesTotal = record.framesTotal;
    v.cancelRequested = record.cancelRequested;
    if (record.error) {
        v.errorCode = ai::toolErrorCodeName(record.error->code);
        v.errorMessage = record.error->message;
    }
    return v;
}

bool JobView::heldOrWaiting() const {
    if (finished()) {
        return false;
    }
    return phase.starts_with("held") || phase.starts_with("paused") || phase.find("GPU lock") != std::string::npos ||
           phase.find("waiting") != std::string::npos;
}

namespace {
constexpr std::array<std::string_view, 12> kInfoFields = {"session",  "state",      "client",     "policy",
                                                         "version",  "project",    "revisions",  "show",
                                                         "timePolicy", "transaction", "transactionSink", "tools"};
constexpr std::array<std::string_view, 7> kTransactionFields = {"id",    "label",     "state",    "partial",
                                                                "calls", "editState", "revisions"};
constexpr std::array<std::string_view, 10> kJobFields = {"id",       "tool",       "kind",        "state",
                                                         "phase",    "progress",   "framesDone",  "framesTotal",
                                                         "cancelRequested", "error"};
constexpr std::array<ViewFields, 7> kTable = {{{"session.info", kInfoFields},
                                               {"transaction.begin", kTransactionFields},
                                               {"transaction.commit", kTransactionFields},
                                               {"transaction.rollback", kTransactionFields},
                                               {"transaction.status", kTransactionFields},
                                               {"job.status", kJobFields},
                                               {"job.cancel", kJobFields}}};
} // namespace

std::span<const ViewFields> viewFieldTable() { return kTable; }

} // namespace avgen::ui::session
