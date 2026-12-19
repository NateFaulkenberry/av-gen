#include "app/ai_edit_sink.hpp"

#include "app/engine.hpp"
#include "app/timeline_items.hpp"
#include "core/log.hpp"
#include "seq/timeline_organise.hpp"

#include <fmt/ranges.h>

#include <algorithm>
#include <chrono>
#include <unordered_set>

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
    paramsAtBegin_.clear();
    routesAtBegin_.clear();
    if (organise_) {
        actorsAtBegin_ = actorIds(*engine_);
        TimelineItems items = timelineItems(*engine_);
        paramsAtBegin_ = std::move(items.paramKeys);
        routesAtBegin_ = std::move(items.routeKeys);
    }
}

// ADR-2973: the backstop. Tracks the request added and left at the top level go into groups by the default rules; and
// (ADR-3051) so do the parameter tracks and routes it added and left in no group.
void EditHistoryTransactionSink::organiseNewTracks() {
    const std::vector<std::string> ids = actorIds(*engine_);
    const TimelineItems items = timelineItems(*engine_);
    const auto freshOf = [](const std::vector<std::string>& now, const std::vector<std::string>& before) {
        const std::unordered_set<std::string> had(before.begin(), before.end());
        std::vector<std::string> out;
        for (const std::string& id : now) {
            if (!had.contains(id)) {
                out.push_back(id);
            }
        }
        return out;
    };
    const std::vector<std::string> fresh = freshOf(ids, actorsAtBegin_);
    const std::vector<std::string> freshParams = freshOf(items.paramKeys, paramsAtBegin_);
    const std::vector<std::string> freshRoutes = freshOf(items.routeKeys, routesAtBegin_);
    if (fresh.empty() && freshParams.empty() && freshRoutes.empty()) {
        return;
    }
    const seq::TimelineGroups& groups = engine_->timelineGroups();
    const seq::TrackIds tracks = items.ids(ids);
    seq::OrganisePlan plan = seq::defaultOrganisePlan(groups, ids, fresh);
    for (seq::OrganiseGroup& g : seq::defaultItemPlan(groups, tracks, freshParams, freshRoutes).groups) {
        plan.groups.push_back(std::move(g));
    }
    if (plan.empty()) {
        return;
    }
    const auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    auto outcome = seq::applyOrganisePlan(groups, tracks, plan, seed);
    if (!outcome || !outcome->changed(groups)) {
        return;
    }
    engine_->markTimelineOrganise();
    if (auto ok = engine_->applyProjectBlocks({{"timelineGroups", outcome->groups.toJson()}}); !ok) {
        log::warn("ai: the new tracks were left ungrouped: {}", ok.error().message);
        return;
    }
    // ADR-3051: the "Parameters" and "Routes" groups the pass made start folded (view state, not part of the entry).
    std::vector<std::string> collapsed = engine_->timelineCollapsed();
    for (const auto& [id, fold] : outcome->folds) {
        if (fold && std::find(collapsed.begin(), collapsed.end(), id) == collapsed.end()) {
            collapsed.push_back(id);
        }
    }
    engine_->setTimelineCollapsed(std::move(collapsed));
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
