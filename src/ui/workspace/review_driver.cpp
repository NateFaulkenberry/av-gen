#include "ui/workspace/review_driver.hpp"

#include "core/log.hpp"
#include "core/project_folder.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/store.hpp"

#include <filesystem>

namespace avgen::ui::workspace {

ReviewFacts ReviewDriver::factsOf(const studio::StudioStore& store) {
    ReviewFacts f;
    f.projectOpen = store.session.projectOpen() && !store.session.project.folder.empty();
    f.writable = store.session.project.writable;
    f.showActive = store.show.active;
    f.renderAvailable = store.availability.gate(session::tool::render_capture).enabled();
    return f;
}

void ReviewDriver::tick(CreateModel& model, session::SessionClient& client, studio::StudioStore& store,
                        std::chrono::system_clock::time_point now, int projectWidth) {
    const ReviewStep step = model.review().next(factsOf(store), model.log());
    if (step.kind == ReviewStep::Kind::None) {
        return;
    }
    const std::uint64_t generation = store.session.generation;
    const std::string at = app::journalTime(now);
    studio::StudioStore* storePtr = &store;
    CreateModel* modelPtr = &model;
    if (step.kind == ReviewStep::Kind::FetchMoments) {
        if (!store.availability.gate(session::tool::sequence_get_state).enabled()) {
            model.append(model.review().momentsFound(nlohmann::json::object(), at));
            return;
        }
        session::CallSpec spec;
        spec.onDone = [=](const api::CallResult& r) {
            if (storePtr->session.generation != generation) {
                return; // another project: the planner was reloaded
            }
            modelPtr->append(modelPtr->review().momentsFound(r.success ? r.result : nlohmann::json::object(), at));
        };
        (void)client.call(session::tool::sequence_get_state, nlohmann::json::object(), std::move(spec));
        return;
    }
    // One capture per moment; the pass is recorded once every call has answered.
    struct Pass {
        std::vector<app::JournalReviewJob> jobs;
        std::size_t remaining = 0;
    };
    auto pass = std::make_shared<Pass>();
    pass->jobs.resize(step.moments.size());
    pass->remaining = step.moments.size();
    std::error_code ec;
    if (!projectFolderGone(store.session.project.folder)) { // the captures say why (ADR-3414)
        std::filesystem::create_directories(std::filesystem::path(store.session.project.folder) / "renders" / "review", ec);
    }
    for (std::size_t i = 0; i < step.moments.size(); ++i) {
        const app::JournalMoment& m = step.moments[i];
        pass->jobs[i].moment = m.name;
        pass->jobs[i].time = m.time;
        pass->jobs[i].path = reviewPath(step.n, m);
        session::CallSpec spec;
        spec.onDone = [=, iteration = step.iteration](const api::CallResult& r) {
            if (storePtr->session.generation == generation) {
                app::JournalReviewJob& job = pass->jobs[i];
                if (r.success && r.result.is_object() && r.result.contains("job") && r.result["job"].is_string()) {
                    job.job = r.result["job"].get<std::string>();
                } else {
                    job.error = r.error ? r.error->message : std::string("render.capture failed");
                    log::warn("review: {} at {} s: {}", job.moment, job.time, job.error);
                }
            }
            if (--pass->remaining == 0 && storePtr->session.generation == generation) {
                modelPtr->append(modelPtr->review().submitted(iteration, std::move(pass->jobs), at));
            }
        };
        (void)client.call(session::tool::render_capture, reviewCaptureArgs(step.n, m, projectWidth), std::move(spec));
    }
}

} // namespace avgen::ui::workspace
