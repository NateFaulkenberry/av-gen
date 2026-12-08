#include "ui/session/gesture_transaction.hpp"

#include "ui/session/tool_ids.gen.hpp"

namespace avgen::ui::session {

namespace {

api::CallResult notOpen(const char* what) {
    return api::CallResult::refused(ai::ToolError{ai::ToolErrorCode::FailedPrecondition,
                                                  std::string("no open gesture to ") + what,
                                                  "begin() the gesture on press", nullptr});
}

CallSpec inlineIn(const std::string& transaction) {
    CallSpec spec;
    spec.route = Route::Inline;
    if (!transaction.empty()) {
        spec.transaction = transaction;
    }
    return spec;
}

} // namespace

GestureTransaction::GestureTransaction(SessionClient& client, std::string label)
    : client_(&client), label_(std::move(label)) {}

GestureTransaction::GestureTransaction(SessionClient& client, std::string label, std::vector<std::string> parameters)
    : client_(&client), label_(std::move(label)), valuesOf_(std::move(parameters)) {}

GestureTransaction::~GestureTransaction() {
    if (open()) {
        (void)cancel();
    }
    if (client_ != nullptr) {
        client_->detach(this);
    }
}

void GestureTransaction::clientGone() { client_ = nullptr; }

bool GestureTransaction::begin() {
    if (client_ == nullptr || state_ == State::Open) {
        return false;
    }
    error_.reset();
    pending_.clear();
    sent_ = 0;
    nlohmann::json args{{"label", label_}};
    if (!valuesOf_.empty()) {
        args["scope"] = "values";
        args["parameters"] = valuesOf_;
    }
    const CallHandle h = client_->call(tool::transaction_begin, std::move(args), inlineIn({}));
    const api::CallResult& r = h.result();
    if (!r.success) {
        state_ = State::Refused;
        error_ = r.error;
        return false;
    }
    id_ = r.result.value("id", std::string{});
    state_ = State::Open;
    client_->attach(this);
    return true;
}

void GestureTransaction::set(const ToolId& tool, nlohmann::json args, std::string target) {
    if (state_ != State::Open) {
        return;
    }
    pending_.insert_or_assign(std::move(target), Pending{tool, std::move(args)});
}

void GestureTransaction::flushPending() {
    if (state_ != State::Open || client_ == nullptr) {
        return;
    }
    std::map<std::string, Pending> sending;
    sending.swap(pending_);
    for (auto& [target, p] : sending) {
        const CallHandle h = client_->call(p.tool, std::move(p.args), inlineIn(id_));
        if (h.result().success) {
            ++sent_;
        } else {
            error_ = h.result().error; // a clamp or a refusal: the gesture stays open, the next value is tried
        }
    }
}

api::CallResult GestureTransaction::commit() {
    if (state_ != State::Open || client_ == nullptr) {
        return notOpen("commit");
    }
    flushPending();
    const CallHandle h = client_->call(tool::transaction_commit, nlohmann::json{{"id", id_}}, inlineIn({}));
    api::CallResult r = h.result();
    if (r.success) {
        state_ = State::Committed;
    } else {
        // Left open would block every other edit on this session; roll it back instead.
        error_ = r.error;
        (void)client_->call(tool::transaction_rollback, nlohmann::json{{"id", id_}}, inlineIn({}));
        state_ = State::RolledBack;
    }
    client_->detach(this);
    return r;
}

api::CallResult GestureTransaction::cancel() {
    if (state_ != State::Open || client_ == nullptr) {
        return notOpen("cancel");
    }
    pending_.clear();
    const CallHandle h = client_->call(tool::transaction_rollback, nlohmann::json{{"id", id_}}, inlineIn({}));
    state_ = State::RolledBack;
    if (!h.result().success) {
        error_ = h.result().error;
    }
    client_->detach(this);
    return h.result();
}

} // namespace avgen::ui::session
