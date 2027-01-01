#pragma once

// The Render workspace (ADR-2398; plan E-11, E.3): one page (ADR-3453) over the whole workspace.
//
//   Render   [what runs, how far, stop]                          [Add to queue] [Render]
//   What to render, Where it goes, Look      Queue, Ended      Finished files
//   Saved with the project, While it renders: folded, unless the page is wide enough for four columns
//
// It starts renders only through the operator session's `render.start` (Raster and Hybrid; a pure path trace is not a
// job, and the owner accepted Hybrid in its place, Q2), lists the one jobs list from the store, cancels the operator session's
// own jobs with `job.cancel`, and lists the project's outputs from `output.list`. The queue is the UI's until U-15:
// an entry is submitted when nothing this session rendered is unfinished. Codec, quality, supersample and AOVs are the
// project's: they are edited here, each one `document.patch {project}` and one history entry (ADR-2462), as are the draw
// distance and, for a video, the backend, mux audio and the encoder threads. What the editor does while a render runs
// is not the project's, so it has a section of its own and is not undoable.
//
// `update` runs every frame, whichever workspace shows (the queue must go on while the person is elsewhere).

#include "ui/kit/image_cache.hpp"
#include "ui/render_frame_preview.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/project_fields.hpp"
#include "ui/workspace/render_logic.hpp"
#include "ui/workspace/takes_logic.hpp"

#include <imgui.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

// What the project says about its own rendering, read by the host from the engine (Studio has no session read for it).
struct ProjectRenderFacts {
    int width = 0;
    int height = 0;
    double fps = 0.0;
    double songSeconds = 0.0; // 0: the project has no audio
    std::string tier;
    std::string codec;
    int quality = 0;
    double supersample = 1.0;
    std::string aovs; // comma list, empty: none
    std::string limits = "tier";   // "tier", "live" or "unlimited": the draw distance
    std::string backend = "auto";  // the video backend: "auto", "native" or "ffmpeg"
    bool muxAudio = true;
    int encoderThreads = 0;        // 0: the job chooses
};

// ADR-364: the viewport does not draw the world while a render runs (a setting), and the count of frames it did not draw
// is the evidence that is happening.
struct ViewportSuspension {
    bool suspended = false;
    std::uint64_t framesNotDrawn = 0;
};

struct RenderHost {
    std::function<ProjectRenderFacts()> facts;
    std::function<std::vector<std::string>()> cameraNames; // the authored cameras
    std::function<void(const std::filesystem::path& file)> reveal;
    // The video codecs this machine can produce for the project's backend (the encoder the render would use).
    std::function<std::vector<std::string>()> codecs;
    // Review: opens Create's compare viewer on the pair.
    std::function<void(const ReviewPair& pair)> review;
    std::function<void(const std::string& text)> copy;
    // Choose...: the app's file dialog (a folder for a sequence, a save file for a video); `done` gets the path, or is
    // not called when the dialog is cancelled.
    std::function<void(bool video, std::function<void(std::string)> done)> chooseOutput;
    // Where a video goes that has no place of its own (Settings); empty: inside the project.
    std::function<std::filesystem::path()> videosFolder;
    // Lets the person's session write in a folder the person named here: picked in the dialog, or typed. Empty when it may;
    // otherwise why not. Never an agent's session.
    std::function<std::string(const std::filesystem::path& folder)> allowFolder;
    // ADR-186's limits lifted in the viewport too ("Viewport matches render"): the editor's own, not the project's.
    std::function<bool()> viewportMatchesRender;
    std::function<void(bool)> setViewportMatchesRender;
    // The frames the running render is writing; its `enabled` is the "Show output frames" switch (the editor's own).
    std::function<RenderFramePreview*()> framePreview;
    std::function<ViewportSuspension()> viewportSuspension;
    // The video backends this build has, in words ("native: ..., ffmpeg: ...").
    std::function<std::string()> videoBackends;
    // ADR-3414: the project is not where it was and AV Gen has yet to follow it: the queue waits.
    std::function<bool()> projectAway;
    // The open project's recorded takes, to pick one.
    std::function<TakesView()> takes;
    // Small pictures of the finished files, made in the background; null: a plain mark.
    kit::ImageCache* images = nullptr;
};

class RenderWorkspace {
public:
    RenderWorkspace(session::SessionClient& client, studio::StudioStore& store)
        : client_(&client), store_(&store), fields_(client, store.availability) {}
    RenderHost host;

    // Every frame, whichever workspace shows.
    void update(studio::Clock::time_point now);
    // The workspace body.
    void draw(ImGuiID dockspace);

    // Sets the form up to render a recorded take as a video (ADR-3340).
    void useTake(const std::string& name);

    // Where the render goes; `personal`: the person picked or typed it on the page.
    void setPath(const std::string& path, bool personal);

    // ADR-3414: the open project's folder was renamed or moved.
    void projectMoved(const FolderMove& move);

    // Actions (the buttons run these).
    void renderNow();
    void addToQueue();
    void runQueue();
    void cancel(const std::string& job);

    [[nodiscard]] RenderForm& form() { return form_; }
    [[nodiscard]] const RenderQueue& queue() const { return queue_; }
    [[nodiscard]] const std::string& problem() const { return problem_; }
    [[nodiscard]] const std::vector<ResultCard>& outputs() const { return cards_; }
    // The same for Overview.
    [[nodiscard]] studio::OverviewResults overviewResults() const;
    // A test's files in place of the project's own.
    void showOutputs(nlohmann::json outputs);
    // What a render that is listed under `job` is called on the page.
    void nameJob(const std::string& job, const std::string& label, const std::string& doing);
    // Submits `form` as the person would; returns the problem, or empty when the call was made.
    std::string submit(const RenderForm& form, const std::string& label);

private:
    void drawBar(const std::vector<JobRow>& jobs);
    void drawWhat(const ProjectRenderFacts& f);
    void drawWhere();
    void drawLook(const ProjectRenderFacts& f);
    void drawProject(const ProjectRenderFacts& f, bool open);
    void drawWhile(bool open);
    void drawQueue(const std::vector<JobRow>& jobs);
    void drawEnded(const std::vector<JobRow>& jobs);
    void drawFiles();
    void drawFile(const ResultCard& card, bool first);
    void clearProblem();
    void refreshOutputs(studio::Clock::time_point now);
    void refreshRenderers();
    void readOutputs();
    [[nodiscard]] ProjectRenderFacts facts() const { return host.facts ? host.facts() : ProjectRenderFacts{}; }
    [[nodiscard]] std::string stamp();
    [[nodiscard]] std::filesystem::path videosFolder() const;

    session::SessionClient* client_;
    studio::StudioStore* store_;
    ProjectFields fields_; // codec, quality, supersample and AOVs: one project patch, one history entry each
    RenderForm form_;
    bool toTop_ = false; // a take was chosen from another page: show the page from its start
    RenderQueue queue_;
    HybridInfo hybrid_;
    bool hybridAsked_ = false;
    std::string problem_;       // the form's own: what to change
    std::string callError_;     // the engine's answer to the last submit
    std::string callRecovery_;
    bool callInFlight_ = false;
    // The job a submit returned, until the jobs list shows it (the feed re-lists a table 4 times a second): the queue
    // must not submit again in that gap.
    std::string pendingJob_;
    studio::Clock::time_point pendingSince_{};
    std::uint64_t generation_ = 0;
    std::uint64_t stampSerial_ = 0;
    std::string lastStamp_;
    char pathBuffer_[1024] = {};
    bool badPlace_ = false; // the last problem is that nothing can be saved there
    struct Started {
        std::string label;
        std::string doing;
    };
    std::map<std::string, Started> started_; // what the renders this page started are, by their job

    // output.list
    nlohmann::json outputsJson_;
    std::vector<ResultCard> cards_;
    std::string outputsError_;
    bool outputsPending_ = false;
    bool outputsKnown_ = false;
    bool outputsDirty_ = false;
    bool outputsFed_ = false; // `showOutputs`: nothing is asked of the session
    std::size_t outputsUnfinished_ = 0;
    studio::Clock::time_point outputsAt_{};
};

} // namespace avgen::ui::workspace
