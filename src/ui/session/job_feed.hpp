#pragma once

// `JobFeed` and its `JobSources`: one jobs list for the whole of Studio (ADR-2267; plan sections 7.2 and 8 rule 8,
// A4 section 5.5).
//
// Studio has three job tables today, and the person should see one list:
//
//   Origin::Operator   the operator session's own table (renders the new workspaces start, O7)
//   Origin::Assistant  the assistant's session's table (its render.* calls)
//   Origin::Legacy     `Application::studioJobs_`: the Render panel, the render queue and the command line
//
// Each table is a `JobSource`. A source watches its table through `JobTable::setListener` (the table's one listener
// slot -- the same event the JSON-RPC server turns into `notifications/progress`), which only sets a flag; the feed
// re-lists a source only when its flag is set, on the UI thread. Nothing here waits on a job, and every state comes
// from the job table, never from timing. Held and paused are states (`JobView::heldOrWaiting`), not failures.
//
// The adapters are deleted when the engine lists every session's jobs in one host-scoped `job.list` (U-10, E29).

#include "api/jobs.hpp"
#include "ui/session/views.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace avgen::api {
class Session;
}

namespace avgen::ui::session {

enum class JobOrigin : std::uint8_t { Operator, Assistant, Legacy };
[[nodiscard]] const char* jobOriginName(JobOrigin origin);

struct JobEntry {
    JobOrigin origin = JobOrigin::Operator;
    std::string source; // who started it, in words: "You", "Assistant", "Render panel"
    JobView job;
};

class JobSource {
public:
    virtual ~JobSource() = default;
    [[nodiscard]] virtual JobOrigin origin() const = 0;
    [[nodiscard]] virtual const std::string& label() const = 0;
    // True once after the table changed (or on the first ask). UI thread.
    [[nodiscard]] virtual bool takeChanged() = 0;
    [[nodiscard]] virtual std::vector<api::JobRecord> list() const = 0;
};

// A source over one JobTable. `watch` installs the table's listener (and removes it again on destruction); a table
// whose listener another component owns is re-listed on every refresh instead.
class JobTableSource final : public JobSource {
public:
    JobTableSource(JobOrigin origin, std::string label, std::shared_ptr<api::JobTable> table, bool watch = true);
    ~JobTableSource() override;
    JobTableSource(const JobTableSource&) = delete;
    JobTableSource& operator=(const JobTableSource&) = delete;

    [[nodiscard]] JobOrigin origin() const override { return origin_; }
    [[nodiscard]] const std::string& label() const override { return label_; }
    [[nodiscard]] bool takeChanged() override;
    [[nodiscard]] std::vector<api::JobRecord> list() const override { return table_->list(); }

private:
    JobOrigin origin_;
    std::string label_;
    std::shared_ptr<api::JobTable> table_;
    bool watch_;
    std::shared_ptr<std::atomic<bool>> changed_ = std::make_shared<std::atomic<bool>>(true);
};

// The adapters Studio installs: a session's own table, and the legacy operator table.
[[nodiscard]] std::unique_ptr<JobSource> sessionJobSource(JobOrigin origin, std::string label, api::Session& session);
[[nodiscard]] std::unique_ptr<JobSource> legacyJobSource(std::shared_ptr<api::JobTable> table);

class JobFeed {
public:
    void add(std::unique_ptr<JobSource> source);
    // UI thread, once per frame: re-lists the sources whose tables changed. True when the merged list changed.
    // `relistAll`: re-list every source. A table records a NEW job without an event (its listener hears state, phase
    // and progress changes), so Studio passes true at the info poll's cadence, 4 times a second.
    bool refresh(bool relistAll = false);
    // Every job, oldest first within each source, sources in the order added.
    [[nodiscard]] const std::vector<JobEntry>& jobs() const { return merged_; }
    [[nodiscard]] std::size_t unfinished() const;
    // The job the status bar shows: the running one furthest along, else the oldest waiting one.
    [[nodiscard]] const JobEntry* headline() const;
    [[nodiscard]] std::size_t sources() const { return sources_.size(); }

private:
    struct Slot {
        std::unique_ptr<JobSource> source;
        std::vector<JobEntry> jobs;
    };
    std::vector<Slot> sources_;
    std::vector<JobEntry> merged_;
};

} // namespace avgen::ui::session
