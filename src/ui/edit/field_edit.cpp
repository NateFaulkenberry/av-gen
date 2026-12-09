#include "ui/edit/field_edit.hpp"

#include <cmath>

namespace avgen::ui::edit {

namespace {
constexpr std::chrono::milliseconds kHold{1500};
bool same(double a, double b) { return std::abs(a - b) < 1e-9; }
} // namespace

double FieldEdit::shown(const std::string& id, double current, Clock::time_point now) {
    const auto it = held_.find(id);
    if (it == held_.end()) {
        return current;
    }
    Held& h = it->second;
    if (!h.dragging && (now > h.until || std::abs(current - h.value) < 1e-6)) {
        held_.erase(it); // the read caught up (or the commit was refused and the hold ran out)
        return current;
    }
    return h.value;
}

void FieldEdit::begin(const std::string& id, double current) {
    Held& h = held_[id];
    h.value = current;
    h.before = current;
    h.dragging = true;
    editing_ = id;
}

void FieldEdit::move(const std::string& id, double value) {
    if (const auto it = held_.find(id); it != held_.end() && it->second.dragging) {
        it->second.value = value;
    }
}

void FieldEdit::cancel(const std::string& id) {
    held_.erase(id);
    if (editing_ == id) {
        editing_.clear();
    }
}

std::optional<double> FieldEdit::end(const std::string& id, double current, Clock::time_point now) {
    const auto it = held_.find(id);
    if (editing_ == id) {
        editing_.clear();
    }
    if (it == held_.end()) {
        return std::nullopt;
    }
    Held& h = it->second;
    h.dragging = false;
    if (same(h.value, h.before) || same(h.value, current)) {
        held_.erase(it);
        return std::nullopt;
    }
    h.until = now + kHold;
    return h.value;
}

} // namespace avgen::ui::edit
