#include "ui/studio/live_sweep.hpp"

#include <fmt/format.h>

namespace avgen::ui::studio {

std::string describeChange(const SweepFingerprint& a, const SweepFingerprint& b) {
    std::string out;
    const auto say = [&out](const std::string& s) {
        out += out.empty() ? s : ", " + s;
    };
    if (a.projectRevision != b.projectRevision) {
        say(fmt::format("project revision {} -> {}", a.projectRevision, b.projectRevision));
    }
    if (a.sceneRevision != b.sceneRevision) {
        say(fmt::format("scene revision {} -> {}", a.sceneRevision, b.sceneRevision));
    }
    if (a.dirty != b.dirty) {
        say(b.dirty ? "the project became unsaved" : "the project became saved");
    }
    if (a.historyState != b.historyState || a.undoSize != b.undoSize) {
        say(fmt::format("the edit history moved ({} -> {} entries)", a.undoSize, b.undoSize));
    }
    if (a.jobRecords != b.jobRecords || a.jobsListed != b.jobsListed) {
        say(fmt::format("a job was started ({} -> {} records)", a.jobRecords, b.jobRecords));
    }
    return out;
}

SweepJudgement judgeCommand(const shell::Command& command, const session::Gate& gate, bool ran,
                            const SweepFingerprint& before, const SweepFingerprint& after) {
    SweepJudgement j;
    j.id = command.id;
    if (!ran) {
        if (gate.enabled()) {
            j.why = "its gate is Enabled but it did not run";
        } else if (gate.reason.empty()) {
            j.why = "refused with no reason";
        } else {
            j.verdict = SweepVerdict::Refused;
            j.why = gate.reason;
        }
        return j;
    }
    if (!command.liveSafe) {
        j.why = "ran during a show but is not marked live-safe";
        return j;
    }
    if (const std::string moved = describeChange(before, after); !moved.empty()) {
        j.why = "a live-safe command changed the show: " + moved;
        return j;
    }
    j.verdict = SweepVerdict::ShowSafe;
    return j;
}

SweepJudgement judgeToolGate(const session::ToolId& tool, const session::Gate& gate) {
    SweepJudgement j;
    j.id = std::string(tool.name);
    const bool held = tool.tierFor() != session::LiveTier::Safe;
    if (!held) {
        j.verdict = SweepVerdict::ShowSafe;
        return j;
    }
    if (gate.enabled()) {
        j.why = std::string("its tier is ") + session::liveTierName(tool.tierFor()) + " but its gate is Enabled";
    } else if (gate.reason.empty()) {
        j.why = "refused with no reason";
    } else {
        j.verdict = SweepVerdict::Refused;
        j.why = gate.reason;
    }
    return j;
}

SweepJudgement judgeToolCall(const session::ToolId& tool, bool succeeded, bool busyWithTier) {
    SweepJudgement j;
    j.id = std::string(tool.name);
    if (succeeded) {
        j.why = "a call the tier holds back went through";
    } else {
        j.verdict = busyWithTier ? SweepVerdict::Refused : SweepVerdict::ShowSafe; // ShowSafe here: refused for another reason
    }
    return j;
}

void SweepReport::add(const SweepJudgement& j, bool isTool) {
    if (isTool) {
        ++tools;
        toolsHeld += j.verdict == SweepVerdict::Refused ? 1 : 0;
    } else {
        ++commands;
        refused += j.verdict == SweepVerdict::Refused ? 1 : 0;
        showSafe += j.verdict == SweepVerdict::ShowSafe ? 1 : 0;
    }
    if (j.verdict == SweepVerdict::Failed) {
        failures.push_back((isTool ? "tool " : "command ") + j.id + ": " + j.why);
    }
}

void SweepReport::addCall(const SweepJudgement& j, bool busyWithTier, bool succeeded) {
    ++calls;
    if (succeeded) {
        failures.push_back("call " + j.id + ": " + j.why);
    } else if (busyWithTier) {
        ++callsBusy;
    } else {
        ++callsOther;
    }
}

std::string SweepReport::summary() const {
    return fmt::format("{} commands ({} refused with a reason, {} show-safe and unchanged); {} tool gates ({} held); "
                       "{} policy-session calls ({} refused by tier, {} refused otherwise); {} failure(s)",
                       commands, refused, showSafe, tools, toolsHeld, calls, callsBusy, callsOther, failures.size());
}

} // namespace avgen::ui::studio
