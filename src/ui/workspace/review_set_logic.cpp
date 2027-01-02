#include "ui/workspace/review_set_logic.hpp"

#include "ui/workspace/change_set_logic.hpp"
#include "ui/workspace/create_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

double numberOr(const nlohmann::json& j, const char* key, double fallback) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

double durationOf(const nlohmann::json& state) {
    if (!state.is_object()) {
        return 0.0;
    }
    double d = numberOr(state, "durationSeconds", 0.0);
    if (d <= 0.0) {
        if (const auto a = state.find("audio"); a != state.end() && a->is_object()) {
            d = numberOr(*a, "durationSeconds", 0.0);
        }
    }
    return d > 0.0 ? d : 0.0;
}

double round1(double v) { return std::round(v * 10.0) / 10.0; }

} // namespace

std::string momentSlug(std::string_view name) {
    std::string out;
    bool dash = false;
    for (const char c : name) {
        const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (word) {
            if (dash && !out.empty()) {
                out += '-';
            }
            dash = false;
            out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        } else {
            dash = true;
        }
    }
    return out.empty() ? std::string("moment") : out;
}

std::string reviewPath(int iterationNumber, const app::JournalMoment& moment) {
    return fmt::format("renders/review/it{}-{}.png", iterationNumber, momentSlug(moment.name));
}

nlohmann::json reviewCaptureArgs(int iterationNumber, const app::JournalMoment& moment, int projectWidth) {
    const int width = projectWidth > 0 ? std::min(projectWidth, std::max(1280, (projectWidth + 1) / 2)) : 1280;
    return nlohmann::json{{"time", moment.time}, {"width", width}, {"history", "seek"}, {"path", reviewPath(iterationNumber, moment)}};
}

std::string momentTimeText(double seconds) {
    if (seconds < 60.0) {
        return fmt::format("{:.1f} s", seconds);
    }
    const int minutes = static_cast<int>(seconds / 60.0);
    return fmt::format("{}:{:04.1f}", minutes, seconds - minutes * 60.0);
}

std::vector<app::JournalMoment> pickMoments(const nlohmann::json& state, std::size_t count) {
    std::vector<app::JournalMoment> candidates;
    if (state.is_object()) {
        for (const char* key : {"cues", "sections"}) {
            const auto list = state.find(key);
            if (list == state.end() || !list->is_array()) {
                continue;
            }
            for (const nlohmann::json& m : *list) {
                if (!m.is_object() || !m.contains("timeSeconds") || !m["timeSeconds"].is_number()) {
                    continue;
                }
                const double t = std::max(0.0, m["timeSeconds"].get<double>());
                std::string name = m.contains("name") && m["name"].is_string() ? m["name"].get<std::string>() : "";
                if (name.empty()) {
                    name = fmt::format("t{}s", static_cast<int>(std::lround(t)));
                }
                candidates.push_back({std::move(name), round1(t)});
            }
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const app::JournalMoment& a, const app::JournalMoment& b) { return a.time < b.time; });
    // Two markers on one instant are one moment.
    std::vector<app::JournalMoment> distinct;
    for (app::JournalMoment& c : candidates) {
        if (distinct.empty() || c.time - distinct.back().time >= 0.5) {
            distinct.push_back(std::move(c));
        }
    }
    const double duration = durationOf(state);
    const double last = duration > 0.0 ? std::max(0.0, duration - 0.1) : 1e9;
    std::vector<app::JournalMoment> picked;
    if (count == 0) {
        return picked;
    }
    if (distinct.size() > count) {
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t at = count == 1 ? distinct.size() / 2
                                              : static_cast<std::size_t>(std::lround(
                                                    static_cast<double>(i) * static_cast<double>(distinct.size() - 1) /
                                                    static_cast<double>(count - 1)));
            picked.push_back(distinct[std::min(at, distinct.size() - 1)]);
        }
    } else {
        picked = distinct;
    }
    // Topped up with fractions of the piece, or fixed seconds when the piece has no length.
    const std::size_t tries = duration > 0.0 ? count : count * 2;
    for (std::size_t k = 0; picked.size() < count && k < tries; ++k) {
        const double t = duration > 0.0 ? duration * (static_cast<double>(k) + 0.5) / static_cast<double>(count)
                                        : 1.0 + 2.0 * static_cast<double>(k);
        const double clamped = round1(std::min(t, last));
        const bool near = std::any_of(picked.begin(), picked.end(), [&](const app::JournalMoment& m) {
            return std::abs(m.time - clamped) < 1.0;
        });
        if (!near) {
            picked.push_back({fmt::format("t{}s", static_cast<int>(std::lround(clamped))), clamped});
        }
    }
    for (app::JournalMoment& m : picked) {
        m.time = std::min(m.time, last);
    }
    std::sort(picked.begin(), picked.end(),
              [](const app::JournalMoment& a, const app::JournalMoment& b) { return a.time < b.time; });
    // Names that slug alike would write one file: tell them apart.
    std::set<std::string> slugs;
    for (app::JournalMoment& m : picked) {
        std::string name = m.name;
        for (int k = 2; slugs.contains(momentSlug(name)); ++k) {
            name = fmt::format("{} {}", m.name, k);
        }
        m.name = name;
        slugs.insert(momentSlug(name));
    }
    return picked;
}

bool changedSomething(const app::JournalOutcome& outcome) {
    if (!outcome.changedTargets.empty()) {
        return true;
    }
    if (outcome.affected.is_object()) {
        for (const ChangeGroup& g : groupAffected(outcome.affected)) {
            if (g.name != "Renders" && !g.rows.empty()) {
                return true;
            }
        }
    }
    return false;
}

// ---- the planner -------------------------------------------------------------------------------------------------

void ReviewPlanner::load(const std::optional<app::JournalReviewSet>& set,
                         const std::vector<app::JournalReview>& reviews) {
    enabled_ = set ? set->enabled : true;
    moments_ = set ? set->moments : std::vector<app::JournalMoment>{};
    reviews_.clear();
    for (const app::JournalReview& r : reviews) {
        reviews_[r.iteration] = r;
    }
    forced_.clear();
    tried_.clear();
    busy_ = false;
    fetching_ = false;
    pending_.clear();
}

void ReviewPlanner::requestRender(const std::string& iterationId) {
    if (!reviews_.contains(iterationId)) {
        forced_.insert(iterationId);
        tried_.erase(iterationId);
    }
}

ReviewStep ReviewPlanner::next(const ReviewFacts& facts, const IterationLog& log) {
    ReviewStep step;
    if (busy_ || !facts.projectOpen || !facts.writable || facts.showActive || !facts.renderAvailable) {
        return step;
    }
    const Iteration* chosen = nullptr;
    for (const Iteration& it : log.iterations()) {
        if (reviews_.contains(it.id)) {
            continue;
        }
        const bool forced = forced_.contains(it.id);
        if (!forced) {
            if (!enabled_ || tried_.contains(it.id) || !it.task || !it.outcome || it.outcome->state != "completed" ||
                !changedSomething(*it.outcome)) {
                continue;
            }
        }
        chosen = &it;
        break;
    }
    if (chosen == nullptr) {
        return step;
    }
    busy_ = true;
    if (moments_.empty()) {
        fetching_ = true;
        step.kind = ReviewStep::Kind::FetchMoments;
        step.iteration = chosen->id;
        step.n = chosen->n;
        return step;
    }
    tried_.insert(chosen->id);
    forced_.erase(chosen->id);
    pending_ = chosen->id;
    step.kind = ReviewStep::Kind::Render;
    step.iteration = chosen->id;
    step.n = chosen->n;
    step.moments = moments_;
    return step;
}

nlohmann::json ReviewPlanner::momentsFound(const nlohmann::json& sequenceState, std::string_view at) {
    moments_ = pickMoments(sequenceState);
    busy_ = false;
    fetching_ = false;
    return app::reviewSetRecord(app::JournalReviewSet{enabled_, moments_, std::string(at)});
}

nlohmann::json ReviewPlanner::submitted(const std::string& iteration, std::vector<app::JournalReviewJob> jobs,
                                        std::string_view at) {
    busy_ = false;
    pending_.clear();
    app::JournalReview review{iteration, std::move(jobs), std::string(at)};
    reviews_[iteration] = review;
    return app::reviewRecord(review);
}

nlohmann::json ReviewPlanner::setEnabled(bool enabled, std::string_view at) {
    enabled_ = enabled;
    return app::reviewSetRecord(app::JournalReviewSet{enabled_, moments_, std::string(at)});
}

const app::JournalReview* ReviewPlanner::reviewOf(const std::string& iterationId) const {
    const auto it = reviews_.find(iterationId);
    return it != reviews_.end() ? &it->second : nullptr;
}

std::string ReviewPlanner::whyNoReview(const std::string& iterationId, const ReviewFacts& facts,
                                       const IterationLog& log) const {
    if (reviews_.contains(iterationId)) {
        return {};
    }
    const Iteration* it = log.find(iterationId);
    if (it == nullptr || !it->outcome || it->outcome->state != "completed") {
        return {};
    }
    if (!enabled_) {
        return "Review frames are turned off for this project.";
    }
    if (facts.showActive) {
        return "Review frames not rendered: a show is running.";
    }
    if (!changedSomething(*it->outcome)) {
        return "Nothing changed in this iteration, so no review frames were rendered.";
    }
    if (!it->task) {
        return "No review frames were rendered for this iteration.";
    }
    return {};
}

std::map<std::string, ReviewPlanner::Attachment> ReviewPlanner::attachments() const {
    std::map<std::string, Attachment> out;
    for (const auto& [id, review] : reviews_) {
        for (const app::JournalReviewJob& j : review.jobs) {
            if (!j.job.empty()) {
                out[j.job] = Attachment{id, j.moment, j.time};
            }
        }
    }
    return out;
}

} // namespace avgen::ui::workspace
