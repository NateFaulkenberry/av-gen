#include "ui/session/job_feed.hpp"

#include "api/session.hpp"

namespace avgen::ui::session {

const char* jobOriginName(JobOrigin origin) {
    switch (origin) {
    case JobOrigin::Operator: return "operator";
    case JobOrigin::Assistant: return "assistant";
    case JobOrigin::Legacy: return "legacy";
    }
    return "operator";
}

JobTableSource::JobTableSource(JobOrigin origin, std::string label, std::shared_ptr<api::JobTable> table, bool watch)
    : origin_(origin), label_(std::move(label)), table_(std::move(table)), watch_(watch) {
    if (watch_) {
        // Any thread (the host thread mostly): only a flag. The weak pointer keeps a late event harmless.
        table_->setListener([flag = std::weak_ptr<std::atomic<bool>>(changed_)](const nlohmann::json&) {
            if (const auto f = flag.lock()) {
                f->store(true, std::memory_order_release);
            }
        });
    }
}

JobTableSource::~JobTableSource() {
    if (watch_) {
        table_->setListener({});
    }
}

bool JobTableSource::takeChanged() {
    if (!watch_) {
        return true;
    }
    return changed_->exchange(false, std::memory_order_acq_rel);
}

std::unique_ptr<JobSource> sessionJobSource(JobOrigin origin, std::string label, api::Session& session) {
    return std::make_unique<JobTableSource>(origin, std::move(label), session.jobTable());
}

std::unique_ptr<JobSource> legacyJobSource(std::shared_ptr<api::JobTable> table) {
    return std::make_unique<JobTableSource>(JobOrigin::Legacy, "Render panel", std::move(table));
}

void JobFeed::add(std::unique_ptr<JobSource> source) { sources_.push_back(Slot{std::move(source), {}}); }

bool JobFeed::refresh(bool relistAll) {
    bool changed = false;
    for (Slot& slot : sources_) {
        if (!slot.source->takeChanged() && !relistAll) {
            continue;
        }
        std::vector<JobEntry> fresh;
        for (const api::JobRecord& r : slot.source->list()) {
            fresh.push_back(JobEntry{slot.source->origin(), slot.source->label(), jobViewOf(r)});
        }
        const auto same = [](const std::vector<JobEntry>& a, const std::vector<JobEntry>& b) {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i) {
                const JobView& x = a[i].job;
                const JobView& y = b[i].job;
                if (x.id != y.id || x.state != y.state || x.phase != y.phase || x.progress != y.progress ||
                    x.framesDone != y.framesDone || x.cancelRequested != y.cancelRequested) {
                    return false;
                }
            }
            return true;
        };
        if (!same(fresh, slot.jobs)) {
            slot.jobs = std::move(fresh);
            changed = true;
        }
    }
    if (changed) {
        merged_.clear();
        for (const Slot& slot : sources_) {
            merged_.insert(merged_.end(), slot.jobs.begin(), slot.jobs.end());
        }
    }
    return changed;
}

std::size_t JobFeed::unfinished() const {
    std::size_t n = 0;
    for (const JobEntry& e : merged_) {
        n += e.job.finished() ? 0 : 1;
    }
    return n;
}

const JobEntry* JobFeed::headline() const {
    const JobEntry* best = nullptr;
    for (const JobEntry& e : merged_) {
        if (e.job.finished()) {
            continue;
        }
        const bool running = e.job.state == api::JobState::Running || e.job.state == api::JobState::Preparing;
        if (best == nullptr) {
            best = &e;
            continue;
        }
        const bool bestRunning = best->job.state == api::JobState::Running || best->job.state == api::JobState::Preparing;
        if (running && (!bestRunning || e.job.progress > best->job.progress)) {
            best = &e;
        }
    }
    return best;
}

} // namespace avgen::ui::session
