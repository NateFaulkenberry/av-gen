#include "app/ai_edit_sink.hpp"

#include "app/engine.hpp"
#include "core/log.hpp"
#include "seq/timeline_organise.hpp"

#include <fmt/ranges.h>

#include <algorithm>
#include <chrono>

namespace avgen::app {

namespace {

std::vector<std::string> actorIds(const Engine& engine) {
    std::vector<std::string> ids;
    ids.reserve(engine.sequence().actors.size());
    for (const auto& a : engine.sequence().actors) {
        ids.push_back(a.id);
    }
    return ids;
}

} // namespace

void EditHistoryTransactionSink::beginOrganise() {
    engine_->clearTimelineOrganiseMark();
    actorsAtBegin_.clear();
    if (organise_) {
        actorsAtBegin_ = actorIds(*engine_);
    }
}

// ADR-2973: the backstop. Tracks the request added and left at the top level go into groups by the default rules.
void EditHistoryTransactionSink::organiseNewTracks() {
    const std::vector<std::string> ids = actorIds(*engine_);
    std::vector<std::string> fresh;
    for (const std::string& id : ids) {
        if (std::find(actorsAtBegin_.begin(), actorsAtBegin_.end(), id) == actorsAtBegin_.end()) {
            fresh.push_back(id);
        }
    }
    if (fresh.empty()) {
        return;
    }
    const seq::TimelineGroups& groups = engine_->timelineGroups();
    const seq::OrganisePlan plan = seq::defaultOrganisePlan(groups, ids, fresh);
    if (plan.empty()) {
        return;
    }
    const auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    auto outcome = seq::applyOrganisePlan(groups, ids, plan, seed);
    if (!outcome || !outcome->changed(groups)) {
        return;
    }
    engine_->markTimelineOrganise();
    if (auto ok = engine_->applyProjectBlocks({{"timelineGroups", outcome->groups.toJson()}}); !ok) {
        log::warn("ai: the new tracks were left ungrouped: {}", ok.error().message);
        return;
    }
    log::info("ai: put {} new track(s) into groups", outcome->placed.size());
}

void EditHistoryTransactionSink::begin(const std::string& label) {
    // The snapshot goes first and stays underneath: it is what makes an abort possible, and this
    // sink does not replace that promise, only adds an undoable one.
    fallback_->begin(label);
    committedState_ = 0;
    capture_.begin(*engine_);
    beginOrganise();
}

void EditHistoryTransactionSink::beginValues(const std::string& label, const std::vector<std::string>& paths) {
    // ADR-2409: both halves hold only the named bases: the fallback's rollback point and the capture's measurement.
    fallback_->beginValues(label, paths);
    committedState_ = 0;
    capture_.beginValues(*engine_, paths);
    beginOrganise();
}

void EditHistoryTransactionSink::commit(const std::string& label) {
    fallback_->commit(label);
    committedState_ = 0;
    if (!capture_.open()) {
        engine_->clearTimelineOrganiseMark();
        return;
    }
    if (organise_) {
        organiseNewTracks();
    }
    // ADR-2973: the organising is an entry of its own. The groups go back to how they were before it for the request's
    // entry, and come forward again as the second.
    std::optional<nlohmann::json> organised;
    if (const auto mark = engine_->takeTimelineOrganiseMark(); mark && !(*mark == engine_->timelineGroups())) {
        organised = engine_->timelineGroups().toJson();
        if (auto ok = engine_->applyProjectBlocks({{"timelineGroups", mark->toJson()}}); !ok) {
            organised.reset(); // the request's entry keeps the organising
        }
    }
    ui::EditCommand command = capture_.finish(*engine_, label);
    if (!capture_.unrecoverable().empty()) {
        // Committed, so it stands; but an undo of this task cannot bring these back.
        log::warn("ai: '{}' removed {} node(s) an undo cannot restore: {}", label,
                  capture_.unrecoverable().size(), fmt::join(capture_.unrecoverable(), ", "));
    }
    if (!command.empty()) {
        log::info("ai: '{}' recorded as one undoable edit ({} thing(s))", label, command.touched());
        command.author = author_;
        edits_->history().push(std::move(command));
        committedState_ = edits_->history().stateId();
    } // else a task that changed nothing is not an edit, and must not leave an entry
    if (organised) {
        capture_.begin(*engine_);
        if (auto ok = engine_->applyProjectBlocks({{"timelineGroups", *organised}}); !ok) {
            capture_.cancel();
            log::warn("ai: the timeline's organising could not be put back: {}", ok.error().message);
            return;
        }
        ui::EditCommand organise = capture_.finish(*engine_, std::string(seq::kOrganisedLabel));
        if (!organise.empty()) {
            organise.author = author_;
            edits_->history().push(std::move(organise));
            if (committedState_ == 0) {
                committedState_ = edits_->history().stateId();
            }
        }
    }
}

void EditHistoryTransactionSink::noteAffected(const nlohmann::json& affected) {
    if (committedState_ != 0) {
        (void)edits_->history().setAffected(committedState_, ui::compactAffected(affected));
    }
}

void EditHistoryTransactionSink::abort() {
    // The snapshot puts the document back. Nothing is pushed: a task that was rolled back did not
    // happen, and an entry for it would offer to undo an edit the user never saw.
    fallback_->abort();
    capture_.cancel();
    engine_->clearTimelineOrganiseMark();
    committedState_ = 0;
}

} // namespace avgen::app
