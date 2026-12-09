#include "ui/edit/modulation_session.hpp"

#include "ui/kit/property_row_logic.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <fmt/format.h>

namespace avgen::ui::edit {

namespace tool = session::tool;
using nlohmann::json;

session::Gate depthGate(const session::AvailabilityCache& availability) {
    const session::ToolId tools[] = {tool::transaction_begin, tool::modulation_set_depth};
    return availability.gate(std::span<const session::ToolId>(tools));
}
session::Gate createGate(const session::AvailabilityCache& availability) { return availability.gate(tool::modulation_create); }
session::Gate removeGate(const session::AvailabilityCache& availability) { return availability.gate(tool::modulation_remove); }

session::Gate editGate(const session::AvailabilityCache& availability) { return availability.gate(tool::modulation_set_route); }

// ---- DepthGesture ----------------------------------------------------------------------------------------------------

void DepthGesture::refuse(std::string text, Clock::time_point now) {
    notice_ = std::move(text);
    noticeAt_ = now;
    phase_ = Phase::Refused;
    gesture_.reset();
}

bool DepthGesture::press(const session::Gate& gate, const RouteRow& row, Clock::time_point now) {
    if (phase_ == Phase::Dragging) {
        return false; // one gesture at a time on a session
    }
    index_ = row.index;
    label_ = "Depth: " + row.title();
    before_ = row.amount;
    latest_ = row.amount;
    writesRefused_ = false;
    if (!gate.enabled()) {
        refuse(kit::refusalNotice(label_, gate.reason, gate.retry), now);
        return false;
    }
    gesture_ = std::make_unique<session::GestureTransaction>(*client_, label_);
    if (!gesture_->begin()) {
        const auto& e = gesture_->error();
        refuse(kit::refusalNotice(label_, e ? e->message : std::string("refused"), e ? e->recovery : std::string{}), now);
        return false;
    }
    notice_.clear();
    phase_ = Phase::Dragging;
    return true;
}

void DepthGesture::drag(double amount) {
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    latest_ = clampDepth(amount);
    gesture_->set(tool::modulation_set_depth, json{{"index", index_}, {"amount", latest_}}, fmt::format("route/{}", index_));
}

void DepthGesture::poll(Clock::time_point now) {
    if (phase_ != Phase::Dragging || !gesture_ || writesRefused_ || !gesture_->error()) {
        return;
    }
    const auto& e = *gesture_->error();
    writesRefused_ = true;
    notice_ = kit::refusalNotice(label_, e.message, e.recovery);
    noticeAt_ = now;
}

void DepthGesture::finish() {
    writesRefused_ = false;
    gesture_.reset();
    phase_ = Phase::Idle;
}

bool DepthGesture::release(Clock::time_point now) {
    if (phase_ == Phase::Refused) {
        phase_ = Phase::Idle; // the notice outlives the press
        return false;
    }
    if (phase_ != Phase::Dragging || !gesture_) {
        return false;
    }
    const api::CallResult done = gesture_->commit();
    if (!done.success) {
        notice_ = kit::refusalNotice(label_, done.error ? done.error->message : std::string("refused"),
                                     done.error ? done.error->recovery : std::string{});
        noticeAt_ = now;
    }
    finish();
    return done.success;
}

void DepthGesture::cancel() {
    if (phase_ == Phase::Refused) {
        phase_ = Phase::Idle;
        return;
    }
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    // The before value goes back through the same transaction and the commit then holds no change (the sink drops it);
    // a rollback would reinstall the whole-document snapshot.
    gesture_->set(tool::modulation_set_depth, json{{"index", index_}, {"amount", before_}}, fmt::format("route/{}", index_));
    (void)gesture_->commit();
    finish();
}

const std::string* DepthGesture::notice(Clock::time_point now) const {
    if (notice_.empty() || now - noticeAt_ > kit::kNoticeLife) {
        return nullptr;
    }
    return &notice_;
}

// ---- RouteWrites -----------------------------------------------------------------------------------------------------

void RouteWrites::say(std::string text, bool error, Clock::time_point now) {
    notice_ = std::move(text);
    error_ = error;
    noticeAt_ = now;
}

bool RouteWrites::create(const session::Gate& gate, const RouteDraft& draft, Clock::time_point now) {
    if (busy()) {
        return false;
    }
    const std::string label = createLabel(draft);
    if (!gate.enabled()) {
        say(kit::refusalNotice(label, gate.reason, gate.retry), true, now);
        return false;
    }
    if (const DraftCheck check = checkDraft(draft); !check.ok) {
        say(check.problem, true, now);
        return false;
    }
    kind_ = Kind::Create;
    subject_ = draft.source + " -> " + draft.target;
    call_ = client_->call(tool::modulation_create, createArgs(draft));
    return true;
}

bool RouteWrites::edit(const session::Gate& gate, const RouteRow& before, const RouteDraft& now, Clock::time_point when) {
    if (busy()) {
        return false;
    }
    const std::string label = editLabel(before);
    if (!gate.enabled()) {
        say(kit::refusalNotice(label, gate.reason, gate.retry), true, when);
        return false;
    }
    if (const DraftCheck check = checkDraft(now); !check.ok) {
        say(check.problem, true, when);
        return false;
    }
    const RouteEdit e = setRouteArgs(before, now);
    if (!e.changed) {
        say("Nothing changed on " + before.title() + ".", true, when);
        return false;
    }
    kind_ = Kind::Edit;
    subject_ = before.title();
    call_ = client_->call(tool::modulation_set_route, e.args);
    return true;
}

bool RouteWrites::remove(const session::Gate& gate, const RouteRow& row, Clock::time_point now) {
    if (busy()) {
        return false;
    }
    const std::string label = "Remove route " + row.title();
    if (!gate.enabled()) {
        say(kit::refusalNotice(label, gate.reason, gate.retry), true, now);
        return false;
    }
    kind_ = Kind::Remove;
    subject_ = row.title();
    call_ = client_->call(tool::modulation_remove, json{{"index", row.index}});
    return true;
}

bool RouteWrites::setEnabled(const session::Gate& gate, const RouteRow& row, bool enabled, Clock::time_point now) {
    if (busy()) {
        return false;
    }
    const std::string label = std::string(enabled ? "Turn on route " : "Turn off route ") + row.title();
    if (!gate.enabled()) {
        say(kit::refusalNotice(label, gate.reason, gate.retry), true, now);
        return false;
    }
    kind_ = Kind::Toggle;
    subject_ = row.title();
    call_ = client_->call(tool::modulation_set_depth, json{{"index", row.index}, {"enabled", enabled}});
    return true;
}

void RouteWrites::poll(Clock::time_point now) {
    if (!call_.valid() || !call_.done()) {
        return;
    }
    const api::CallResult& r = call_.result();
    const Kind kind = kind_;
    kind_ = Kind::None;
    if (!r.success) {
        const std::string what = kind == Kind::Create ? "Route " : kind == Kind::Remove ? "Removing " : kind == Kind::Edit ? "Editing " : "Switching ";
        say(kit::refusalNotice(what + subject_, r.error ? r.error->message : std::string("refused"),
                               r.error ? r.error->recovery : std::string{}),
            true, now);
    } else if (kind == Kind::Create) {
        std::string text = "Made route " + subject_ + ".";
        for (const auto& w : r.warnings) {
            text += " " + w.message; // a route that binds and does nothing says so (ADR-2179)
        }
        say(std::move(text), false, now);
        created_ = true;
    } else if (kind == Kind::Edit) {
        std::string text = "Changed route " + subject_ + ".";
        for (const auto& w : r.warnings) {
            text += " " + w.message;
        }
        say(std::move(text), false, now);
        edited_ = true;
    } else if (kind == Kind::Remove) {
        say("Removed route " + subject_ + ".", false, now);
    } else {
        notice_.clear();
    }
    call_ = {};
}

const std::string* RouteWrites::notice(Clock::time_point now) const {
    if (notice_.empty() || now - noticeAt_ > std::chrono::seconds(8)) {
        return nullptr;
    }
    return &notice_;
}

} // namespace avgen::ui::edit
