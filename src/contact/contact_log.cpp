#include "contact/contact_log.hpp"

#include <algorithm>
#include <array>

namespace avgen::contact {

namespace {
constexpr std::array<const char*, 5> kKinds{"foot", "hand", "body", "object", "landing"};
constexpr std::array<const char*, 5> kWith{"ground", "water", "plant", "character", "object"};

template <typename E, std::size_t N>
bool fromName(const std::array<const char*, N>& names, std::string_view name, E& out) {
    for (std::size_t i = 0; i < N; ++i) {
        if (name == names[i]) {
            out = static_cast<E>(i);
            return true;
        }
    }
    return false;
}
} // namespace

const char* kindName(Kind kind) { return kKinds[static_cast<std::size_t>(kind)]; }
const char* withName(With with) { return kWith[static_cast<std::size_t>(with)]; }
bool kindFromName(std::string_view name, Kind& out) { return fromName(kKinds, name, out); }
bool withFromName(std::string_view name, With& out) { return fromName(kWith, name, out); }

const char* stateName(State state) {
    switch (state) {
    case State::Touched: return "touched";
    case State::NearMiss: return "near_miss";
    case State::AttemptFailed: return "attempt_failed";
    }
    return "touched";
}

const char* originName(Origin origin) {
    switch (origin) {
    case Origin::Detected: return "detected";
    case Origin::Interaction: return "interaction";
    case Origin::Authored: return "authored";
    }
    return "detected";
}

const char* reasonName(Reason reason) {
    switch (reason) {
    case Reason::None: return "none";
    case Reason::AboveGround: return "above_ground";
    case Reason::LegAtFullReach: return "leg_at_full_reach";
    case Reason::NoGround: return "no_ground";
    case Reason::NotThere: return "not_there";
    case Reason::OutOfReach: return "out_of_reach";
    case Reason::NotMeasured: return "not_measured";
    }
    return "none";
}

ContactLog::ContactLog() : names_{std::string{}} {}

std::vector<std::uint32_t> ContactLog::keepOnly(const std::function<bool(const Record&)>& keep) {
    std::vector<std::uint32_t> went(records_.size(), kForgotten);
    ChunkedList<Record> kept;
    for (std::size_t i = 0; i < records_.size(); ++i) {
        if (keep(records_[i])) {
            went[i] = static_cast<std::uint32_t>(kept.size());
            kept.push(records_[i]);
        }
    }
    records_ = std::move(kept);
    ChunkedList<Print> prints;
    for (std::size_t i = 0; i < prints_.size(); ++i) {
        Print p = prints_[i];
        p.record = went[p.record];
        if (p.record != kForgotten) {
            prints.push(p);
        }
    }
    prints_ = std::move(prints);
    ChunkedList<Push> pushes;
    for (std::size_t i = 0; i < pushes_.size(); ++i) {
        Push p = pushes_[i];
        p.record = went[p.record];
        if (p.record != kForgotten) {
            pushes.push(p);
        }
    }
    pushes_ = std::move(pushes);
    return went;
}

void ContactLog::clear() {
    names_.assign(1, std::string{});
    ordinals_.clear();
    records_.clear();
    path_.clear();
    prints_.clear();
    pushes_.clear();
}

NameId ContactLog::findName(std::string_view name) const {
    const auto it = std::find(names_.begin(), names_.end(), name);
    return it == names_.end() ? kNoName : static_cast<NameId>(it - names_.begin());
}

NameId ContactLog::intern(std::string_view name) {
    if (name.empty()) {
        return kNoName;
    }
    if (const NameId known = findName(name); known != kNoName) {
        return known;
    }
    names_.emplace_back(name);
    return static_cast<NameId>(names_.size() - 1);
}

std::uint32_t ContactLog::begin(Record record) {
    auto it = std::find_if(ordinals_.begin(), ordinals_.end(), [&](const Ordinal& o) {
        return o.entity == record.entity && o.part == record.part;
    });
    if (it == ordinals_.end()) {
        ordinals_.push_back({record.entity, record.part, 0});
        it = std::prev(ordinals_.end());
    }
    record.ordinal = ++it->last;
    records_.push(record);
    return static_cast<std::uint32_t>(records_.size() - 1);
}

void ContactLog::end(std::uint32_t index, double at) {
    Record& r = records_.edit(index);
    r.end = std::max(at, r.begin);
}

std::string ContactLog::idOf(const Record& r) const {
    return names_[r.entity] + "/" + names_[r.part] + "/" + std::to_string(r.ordinal);
}

} // namespace avgen::contact
