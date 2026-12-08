#include "ui/edit/gizmo_session.hpp"

#include "ui/kit/property_row_logic.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <span>

namespace avgen::ui::edit {

namespace tool = session::tool;

GizmoSession::~GizmoSession() = default; // an open gesture is rolled back by its own destructor

bool GizmoSession::press(std::string label, Clock::time_point now) {
    if (phase_ == Phase::Dragging) {
        return false;
    }
    label_ = std::move(label);
    targets_.clear();
    writesRefused_ = false;
    const session::ToolId tools[] = {tool::transaction_begin, tool::scene_set_node_transform, tool::parameter_set};
    const session::Gate gate = availability_->gate(std::span<const session::ToolId>(tools));
    if (!gate.enabled()) {
        notice_ = kit::refusalNotice(label_, gate.reason, gate.retry);
        noticeAt_ = now;
        phase_ = Phase::Refused;
        return false;
    }
    gesture_ = std::make_unique<session::GestureTransaction>(*client_, label_);
    if (!gesture_->begin()) {
        const auto& e = gesture_->error();
        notice_ = kit::refusalNotice(label_, e ? e->message : std::string("refused"), e ? e->recovery : std::string{});
        noticeAt_ = now;
        phase_ = Phase::Refused;
        gesture_.reset();
        return false;
    }
    notice_.clear();
    phase_ = Phase::Dragging;
    return true;
}

void GizmoSession::write(const session::ToolId& toolId, nlohmann::json args, nlohmann::json before, std::string target) {
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    targets_.try_emplace(target, Target{toolId, std::move(before)});
    gesture_->set(toolId, std::move(args), std::move(target));
}

bool GizmoSession::poll(Clock::time_point now) {
    if (phase_ != Phase::Dragging || !gesture_ || !gesture_->error()) {
        return writesRefused_;
    }
    if (!writesRefused_) {
        const auto& e = *gesture_->error();
        writesRefused_ = true;
        notice_ = kit::refusalNotice(label_, e.message, e.recovery);
        noticeAt_ = now;
    }
    return true;
}

void GizmoSession::finish() {
    writesRefused_ = false;
    targets_.clear();
    gesture_.reset();
    phase_ = Phase::Idle;
}

bool GizmoSession::release(Clock::time_point now) {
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

void GizmoSession::cancel() {
    if (phase_ == Phase::Refused) {
        phase_ = Phase::Idle;
        return;
    }
    if (phase_ != Phase::Dragging || !gesture_) {
        return;
    }
    // The press values go back through the same transaction; the commit then holds no change and the history sink
    // drops it. A rollback would reinstall the whole-document snapshot (hundreds of ms on a large scene).
    for (auto& [target, t] : targets_) {
        gesture_->set(t.tool, t.before, target);
    }
    (void)gesture_->commit();
    finish();
}

const std::string* GizmoSession::notice(Clock::time_point now) const {
    if (notice_.empty() || now - noticeAt_ > kit::kNoticeLife) {
        return nullptr;
    }
    return &notice_;
}

} // namespace avgen::ui::edit
