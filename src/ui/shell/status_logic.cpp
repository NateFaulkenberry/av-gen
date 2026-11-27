#include "ui/shell/status_logic.hpp"

#include <cmath>
#include <filesystem>

namespace avgen::ui::shell {

std::string projectTitle(const studio::SessionSlice& s, bool scratch) {
    if (s.projectOpen() && !s.project.file.empty()) {
        return std::filesystem::path(s.project.file).stem().string();
    }
    return scratch ? "Scratch" : "No project";
}

std::string saveStateText(const studio::SessionSlice& s, bool scratch) {
    if (!s.projectOpen()) {
        return scratch ? "Scratch: not saved" : "No project";
    }
    return std::string(s.dirty() ? "Unsaved" : "Saved") + " \xc2\xb7 rev " + std::to_string(s.revisions.project);
}

std::string showChipText(const studio::ShowSlice& show) {
    if (!show.active) {
        return {};
    }
    std::string out = "SHOW";
    if (!show.reasons.empty()) {
        out += " \xc2\xb7 ";
        for (std::size_t i = 0; i < show.reasons.size(); ++i) {
            out += (i > 0 ? ", " : "") + show.reasons[i];
        }
    }
    return out;
}

std::string gpuLockText(const studio::ShowSlice& show) {
    if (!show.gpuLock) {
        return {};
    }
    const session::GpuLockView& g = *show.gpuLock;
    if (g.contended) {
        std::string who = g.holderName.empty() ? std::string("another process") : g.holderName;
        if (g.holderPid != 0) {
            who += " (pid " + std::to_string(g.holderPid) + ")";
        }
        return "GPU lock: waiting for " + who;
    }
    if (g.held) {
        return "GPU lock: held by this Studio";
    }
    return {};
}

std::string jobsText(const studio::JobsSlice& jobs) {
    if (jobs.unfinished == 0) {
        return {};
    }
    std::string out = "Jobs " + std::to_string(jobs.unfinished);
    if (jobs.headline) {
        const session::JobView& j = jobs.headline->job;
        out += " \xc2\xb7 ";
        if (j.heldOrWaiting() || j.state == api::JobState::Queued) {
            out += j.phase.empty() ? std::string("queued") : j.phase;
        } else {
            out += (j.phase.empty() ? std::string("running") : j.phase) + " " +
                   std::to_string(static_cast<int>(std::lround(j.progress * 100.0))) + "%";
        }
    }
    return out;
}

std::string agentText(const studio::AgentsSlice& agents) {
    const studio::AgentTask* t = agents.active();
    if (t == nullptr) {
        return {};
    }
    return (t->agent.empty() ? std::string("Agent") : t->agent) + ": " + t->label;
}

std::string assetChipText(const AssetRootFacts& f) {
    if (f.unresolved && *f.unresolved > 0) {
        return std::to_string(*f.unresolved) + " missing";
    }
    if (f.external && *f.external > 0) {
        return std::to_string(*f.external) + " external";
    }
    return {};
}

} // namespace avgen::ui::shell
