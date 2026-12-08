#include "ui/kit/row_session.hpp"

#include "ui/session/tool_ids.gen.hpp"

#include <algorithm>

namespace avgen::ui::kit {

namespace tool = session::tool;
using nlohmann::json;

namespace {

json valueArg(const std::vector<float>& v) {
    if (v.size() == 1) {
        return json(v[0]);
    }
    return json(v);
}

} // namespace

session::Gate rowEditGate(const session::AvailabilityCache& availability) {
    const session::ToolId tools[] = {tool::transaction_begin, tool::parameter_set};
    return availability.gate(std::span<const session::ToolId>(tools));
}

// ---- RowReader -------------------------------------------------------------------------------------------------------

void RowReader::update(Clock::time_point now, const std::vector<std::string>& paths) {
    // Settle the calls that completed.
    for (auto it = inFlight_.begin(); it != inFlight_.end();) {
        if (it->call.done()) {
            const api::CallResult& r = it->call.result();
            if (r.success) {
                take(r.result);
            } else if (r.error && r.error->code == ai::ToolErrorCode::NotFound) {
                for (const std::string& path : it->paths) { // none of the chunk exists in this scene
                    absent_.insert(path);
                }
            }
            it = inFlight_.erase(it);
        } else {
            ++it;
        }
    }
    if (paths.empty()) {
        asked_.clear();
        gate_.reset();
        return;
    }
    if (!inFlight_.empty()) {
        return; // one poll at a time
    }
    if (paths != asked_) {
        asked_ = paths;
        gate_.reset(); // a different set of rows: read now
    }
    if (!gate_.due(now)) {
        return;
    }
    ++polls_;
    for (std::size_t i = 0; i < paths.size(); i += kChunk) {
        const std::size_t n = std::min(kChunk, paths.size() - i);
        json list = json::array();
        std::vector<std::string> chunk;
        for (std::size_t k = 0; k < n; ++k) {
            list.push_back(paths[i + k]);
            chunk.push_back(paths[i + k]);
        }
        inFlight_.push_back({client_->call(tool::parameter_get, json{{"paths", std::move(list)}}), std::move(chunk)});
    }
}

void RowReader::take(const json& result) {
    if (const auto missing = result.find("notFound"); missing != result.end() && missing->is_array()) {
        for (const json& m : *missing) {
            if (m.is_string()) {
                absent_.insert(m.get<std::string>());
            }
        }
    }
    const auto it = result.find("parameters");
    if (it == result.end() || !it->is_array()) {
        return;
    }
    for (const json& p : *it) {
        if (auto f = parseRowFacts(p)) {
            if (const auto r = routes_.find(f->path); r != routes_.end()) {
                f->routes = r->second;
            }
            const std::string path = f->path;
            facts_[path] = std::move(*f);
        }
    }
}

void RowReader::setRoutes(std::map<std::string, int, std::less<>> routes) {
    routes_ = std::move(routes);
    for (auto& [path, f] : facts_) {
        const auto r = routes_.find(path);
        f.routes = r == routes_.end() ? 0 : r->second;
    }
}

const RowFacts* RowReader::facts(const std::string& path) const {
    const auto it = facts_.find(path);
    return it == facts_.end() ? nullptr : &it->second;
}

void RowReader::noteBase(const std::string& path, const std::vector<float>& base) {
    const auto it = facts_.find(path);
    if (it != facts_.end() && it->second.base.size() == base.size()) {
        it->second.base = base;
        it->second.modulated.clear(); // until the next poll says what the routes make of it
    }
}

void RowReader::clear() {
    facts_.clear();
    absent_.clear();
    inFlight_.clear();
    asked_.clear();
    gate_.reset();
}

// ---- RowGesture ------------------------------------------------------------------------------------------------------

RowGesture::~RowGesture() = default; // the gesture's own destructor rolls an open transaction back

void RowGesture::refuse(std::string text, Clock::time_point now) {
    notice_ = std::move(text);
    noticeAt_ = now;
    phase_ = Phase::Refused;
    gesture_.reset();
}

bool RowGesture::press(const session::Gate& gate, std::string label, std::string path, std::vector<float> before,
                       Clock::time_point now) {
    if (phase_ == Phase::Dragging) {
        return false; // one gesture at a time on a session
    }
    path_ = std::move(path);
    label_ = std::move(label);
    before_ = std::move(before);
    latest_ = before_;
    if (!gate.enabled()) {
        refuse(refusalNotice(label_, gate.reason, gate.retry), now);
        return false;
    }
    // ADR-2422: a row writes one named parameter, so its rollback point is that base (ADR-2409), not the document.
    gesture_ = std::make_unique<session::GestureTransaction>(*client_, label_, std::vector<std::string>{path_});
    if (!gesture_->begin()) {
        const auto& e = gesture_->error();
        refuse(refusalNotice(label_, e ? e->message : std::string("refused"), e ? e->recovery : std::string{}), now);
        return false;
    }
    notice_.clear();
    phase_ = Phase::Dragging;
    return true;
}

void RowGesture::drag(const std::vector<float>& values) {
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    latest_ = values;
    gesture_->set(tool::parameter_set, json{{"path", path_}, {"value", valueArg(values)}}, path_);
}

void RowGesture::poll(Clock::time_point now) {
    if (phase_ != Phase::Dragging || !gesture_ || writesRefused_ || !gesture_->error()) {
        return;
    }
    const auto& e = *gesture_->error();
    writesRefused_ = true;
    notice_ = refusalNotice(label_, e.message, e.recovery);
    noticeAt_ = now;
}

void RowGesture::finish() {
    writesRefused_ = false;
    gesture_.reset();
    phase_ = Phase::Idle;
}

bool RowGesture::release(Clock::time_point now) {
    if (phase_ == Phase::Refused) {
        phase_ = Phase::Idle; // the notice outlives the press
        return false;
    }
    if (phase_ != Phase::Dragging || !gesture_) {
        return false;
    }
    const api::CallResult done = gesture_->commit();
    const bool ok = done.success;
    if (!ok) {
        // A refused commit (the show started mid-drag, say): the row goes back to what the project holds.
        notice_ = refusalNotice(label_, done.error ? done.error->message : std::string("refused"),
                                done.error ? done.error->recovery : std::string{});
        noticeAt_ = now;
    }
    finish();
    return ok;
}

void RowGesture::cancel() {
    if (phase_ == Phase::Refused) {
        phase_ = Phase::Idle;
        return;
    }
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    // The before value goes back through the same transaction, and the commit then holds no change: the history sink
    // drops it. A rollback would reinstall the whole-document snapshot (hundreds of ms on a large scene).
    gesture_->set(tool::parameter_set, json{{"path", path_}, {"value", valueArg(before_)}}, path_);
    (void)gesture_->commit();
    finish();
}

bool RowGesture::reset(const session::Gate& gate, const std::string& label, const std::string& path, Clock::time_point now) {
    if (phase_ == Phase::Dragging) {
        return false;
    }
    const std::string name = "Reset " + label;
    path_ = path; // the notice belongs to this row
    if (!gate.enabled()) {
        notice_ = refusalNotice(label, gate.reason, gate.retry);
        noticeAt_ = now;
        return false;
    }
    session::GestureTransaction g(*client_, name, std::vector<std::string>{path});
    if (!g.begin()) {
        const auto& e = g.error();
        notice_ = refusalNotice(label, e ? e->message : std::string("refused"), e ? e->recovery : std::string{});
        noticeAt_ = now;
        return false;
    }
    g.set(tool::parameter_reset, json{{"path", path}}, path);
    const api::CallResult done = g.commit();
    if (!done.success) {
        notice_ = refusalNotice(label, done.error ? done.error->message : std::string("refused"),
                                done.error ? done.error->recovery : std::string{});
        noticeAt_ = now;
    }
    return done.success;
}

const std::string* RowGesture::notice(Clock::time_point now) const {
    if (notice_.empty() || now - noticeAt_ > kNoticeLife) {
        return nullptr;
    }
    return &notice_;
}

} // namespace avgen::ui::kit
