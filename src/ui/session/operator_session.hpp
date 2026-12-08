#pragma once

// The operator session: the person's own `api::Session` on Studio's host (ADR-2268; orchestrator decision O1).
//
// Studio runs two sessions on its one EngineHost:
//   - the assistant's (`ai::ControlPlane`, client "avgen-studio"), unchanged;
//   - the operator's (this, client "avgen-studio-ui"), which every new panel calls through `SessionClient`.
// They are separate because a session holds at most one explicit transaction: a person's gesture must not fight an
// agent task's transaction, and each session keeps its own job table. Both install an `EditHistoryTransactionSink`
// over the SAME `app::EditSystem`, so there is one undo history: Cmd+Z takes back the last thing that happened,
// whoever did it.
//
// Permissions (fixed at creation, only ever narrowed):
//   - writes: the open project's folder (the rule `openProjectFolder`, which follows every open) and the default
//     projects folder `~/Documents/AV Gen`, which exists only once something is created in it (created on demand);
//   - reads: what the assistant may read (the examples, the shipped assets, Desktop and Downloads) plus the above;
//   - subprocess (the performance tools) and live control as Studio allows them.
// Writing to a folder the person picked in a dialog needs an engine grant (U-2, programme 113) and is not here.
//
// The person's session is exempt from the engine's live policy; the UI gates the operator's controls during a show
// from the catalogue's tiers instead (availability.cpp).

#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "core/error.hpp"

#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace avgen::app {
class Engine;
class EditSystem;
} // namespace avgen::app

namespace avgen::ui::session {

inline constexpr std::string_view kOperatorClientName = "avgen-studio-ui";
inline constexpr std::string_view kDefaultProjectsFolderName = "AV Gen";

// `<home>/Documents/AV Gen`; empty when there is no home.
[[nodiscard]] std::filesystem::path defaultProjectsFolder(const std::filesystem::path& home);
// The same, from `HOME`.
[[nodiscard]] std::filesystem::path defaultProjectsFolder();
// Makes the folder when it is missing (New Project's first use). Returns it.
[[nodiscard]] Result<std::filesystem::path> ensureFolder(const std::filesystem::path& folder);

struct OperatorRoots {
    std::vector<std::filesystem::path> readRoots;  // absolute
    std::filesystem::path projectsFolder;          // absolute; may not exist yet; empty: none
    bool liveControl = false;
    bool subprocess = true;
};
[[nodiscard]] api::SessionOptions operatorSessionOptions(const OperatorRoots& roots);

class OperatorSession {
public:
    // Creates the session on `host` and installs the history sink over `edits` (Studio's one EditSystem).
    [[nodiscard]] static Result<std::unique_ptr<OperatorSession>> create(api::Host& host, app::Engine& engine,
                                                                        app::EditSystem& edits,
                                                                        api::SessionOptions options);
    // Closes the session (an open gesture's transaction is rolled back) and removes the sink. Host thread.
    ~OperatorSession();
    OperatorSession(const OperatorSession&) = delete;
    OperatorSession& operator=(const OperatorSession&) = delete;

    [[nodiscard]] api::Session& session() { return *session_; }

private:
    OperatorSession() = default;
    std::unique_ptr<api::Session> session_;
    std::unique_ptr<app::EditHistoryTransactionSink> sink_;
};

} // namespace avgen::ui::session
