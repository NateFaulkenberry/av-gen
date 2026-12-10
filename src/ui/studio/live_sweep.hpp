#pragma once

// The live sweep's judgement (ADR-2446; Studio UI overhaul plan Phase F, piece F-11). Pure: no ImGui, no engine.
//
// Studio's own session is exempt from the engine's show policy (ADR-2418), so the UI's gates are the only thing between a
// control and an edit during a show. A gate nobody wrote is the whole risk (RF3). The `--ui-script golive` arm starts a
// show, drives every registered command and asks every catalogue tool for its gate while the show runs, and this file
// decides whether each answer is acceptable:
//
//   a command is REFUSED (its gate is not Enabled and says why) or it is SHOW-SAFE (it is marked `liveSafe`, it ran, and
//   the project, the edit history and the job tables are exactly as they were);
//   a tool whose catalogue tier is not Safe has a gate that refuses it, with the tier's reason.
//
// Anything else is a failure with a sentence that names the command or tool.

#include "ui/session/gates.hpp"
#include "ui/session/tool_id.hpp"
#include "ui/shell/commands.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace avgen::ui::studio {

// What "the show was edited" means, read at one instant.
struct SweepFingerprint {
    std::uint64_t projectRevision = 0; // session.info revisions.project
    std::uint64_t sceneRevision = 0;   // session.info revisions.scene
    bool dirty = false;
    std::uint64_t historyState = 0;    // the one history's state id
    std::size_t undoSize = 0;
    std::size_t jobRecords = 0;        // every record in Studio's job table, finished or not
    std::size_t jobsListed = 0;        // the store's jobs slice
    friend bool operator==(const SweepFingerprint&, const SweepFingerprint&) = default;
};

// "" when equal; otherwise what moved, e.g. "project revision 12 -> 13, a job was started".
[[nodiscard]] std::string describeChange(const SweepFingerprint& before, const SweepFingerprint& after);

enum class SweepVerdict : std::uint8_t { Refused, ShowSafe, Failed };

struct SweepJudgement {
    std::string id;
    SweepVerdict verdict = SweepVerdict::Failed;
    std::string why; // the gate's reason for a refusal, or what is wrong
};

// A command asked while a show runs. `ran` is whether `invoke` ran it (the gate was Enabled).
[[nodiscard]] SweepJudgement judgeCommand(const shell::Command& command, const session::Gate& gate, bool ran,
                                          const SweepFingerprint& before, const SweepFingerprint& after);

// A catalogue tool's gate while a show runs: every tier but Safe must be refused, and say why (the show's own reason unless the engine already refuses it for another).
[[nodiscard]] SweepJudgement judgeToolGate(const session::ToolId& tool, const session::Gate& gate);

// A call made through a session the engine's policy covers (not Studio's own): success of a call the tier holds back is a
// failure; a BUSY refusal carrying the tier is the answer; any other refusal is acceptable but counted separately.
[[nodiscard]] SweepJudgement judgeToolCall(const session::ToolId& tool, bool succeeded, bool busyWithTier);

struct SweepReport {
    std::size_t commands = 0;
    std::size_t refused = 0;
    std::size_t showSafe = 0;
    std::size_t tools = 0;       // gates checked
    std::size_t toolsHeld = 0;   // of those, not Safe (so refused)
    std::size_t calls = 0;       // calls attempted through a policy-covered session
    std::size_t callsBusy = 0;   // refused by the tier
    std::size_t callsOther = 0;  // refused for another reason (arguments, a closed project)
    std::vector<std::string> failures;

    void add(const SweepJudgement& j, bool isTool);
    void addCall(const SweepJudgement& j, bool busyWithTier, bool succeeded);
    [[nodiscard]] bool ok() const { return failures.empty(); }
    [[nodiscard]] std::string summary() const;
};

} // namespace avgen::ui::studio
