#include "ui/shell/status_logic.hpp"

#include "ui/workspace/create_thread_logic.hpp"
#include "ui/workspace/create_usage_logic.hpp"

#include <fmt/format.h>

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

namespace {

// At most `max` characters, cut at a character boundary, with an ellipsis.
std::string brief(const std::string& text, std::size_t max) {
    if (text.size() <= max) {
        return text;
    }
    std::size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return text.substr(0, cut) + "...";
}

std::string agentName(const studio::AgentTask& t) {
    return t.agent.empty() || t.agent == "Assistant" ? std::string("Claude") : t.agent;
}

// ADR-2450 (C2 plan 5.2): "Claude \xc2\xb7 2 agents: Art blender.run 41 s \xc2\xb7 Engine scene.set_parameter" while agents work;
// empty when none does (the single-agent wording stands).
std::string delegatedText(const studio::AgentTask& t) {
    std::string who;
    int running = 0;
    for (const studio::AgentLine& l : t.lines) {
        if (l.role == "avgen" || !l.running) {
            continue;
        }
        ++running;
        who += (who.empty() ? "" : " \xc2\xb7 ") + l.label;
        if (!l.step.empty()) {
            who += " " + brief(l.step, 18);
        }
        who += " " + workspace::durationText(l.seconds);
    }
    if (running == 0) {
        return {};
    }
    return fmt::format("{} \xc2\xb7 {} agent{}: {}", agentName(t), running, running == 1 ? "" : "s", who);
}

} // namespace

std::string agentText(const studio::AgentsSlice& agents) {
    const studio::AgentTask* t = agents.active();
    if (t == nullptr) {
        return {};
    }
    const std::string name = agentName(*t);
    switch (t->phase) {
    case studio::AgentTask::Phase::Working:
        if (const std::string many = delegatedText(*t); !many.empty()) {
            return many;
        }
        return name + " working: " + brief(t->step.empty() ? t->label : t->step, 36);
    case studio::AgentTask::Phase::Paused: return name + " paused";
    case studio::AgentTask::Phase::Deciding: return name + ": needs your decision";
    case studio::AgentTask::Phase::Held: break;
    }
    return name + " held: " + brief(t->label, 36);
}

std::string agentTip(const studio::AgentsSlice& agents) {
    const studio::AgentTask* t = agents.active();
    if (t == nullptr) {
        return {};
    }
    std::string out = t->label;
    if (!t->lines.empty()) {
        // ADR-2450: one line per agent: what it is doing, its calls and tokens, its model.
        for (const studio::AgentLine& l : t->lines) {
            std::string doing;
            if (l.role == "avgen") {
                doing = !l.running ? "done" : l.waiting ? "waiting for agents" : l.step.empty() ? "working" : l.step;
            } else if (l.running) {
                doing = (l.step.empty() ? std::string("working") : l.step) + " (" + workspace::durationText(l.seconds) + ")";
            } else {
                doing = "done";
            }
            out += fmt::format("\n{}  \xc2\xb7  {}  \xc2\xb7  {} call{}  \xc2\xb7  {} tokens", l.label, doing, l.toolCalls,
                               l.toolCalls == 1 ? "" : "s", workspace::compactCount(l.tokens));
            if (!l.model.empty()) {
                out += "  \xc2\xb7  " + l.model;
            }
        }
        if (t->weeklyShare) {
            out += "\nThis iteration so far: " + workspace::weeklyShareText({0.0, *t->weeklyShare / 100.0});
        }
    } else if (!t->step.empty()) {
        out += "\nStep: " + t->step;
    }
    out += t->holdsWriter() ? "\nYour edits are paused while it holds the project. Stop it to edit."
                            : "\nNothing has changed yet.";
    out += "\nClick to open Create.";
    return out;
}

std::string jobsTip(const studio::JobsSlice& jobs, std::size_t maxLines) {
    if (jobs.unfinished == 0) {
        return {};
    }
    std::string out;
    std::size_t shown = 0;
    std::size_t unfinished = 0;
    for (const session::JobEntry& e : jobs.jobs) {
        if (e.job.finished()) {
            continue;
        }
        ++unfinished;
        if (shown >= maxLines) {
            continue;
        }
        ++shown;
        const session::JobView& j = e.job;
        std::string line = (e.source.empty() ? std::string(session::jobOriginName(e.origin)) : e.source) + ": " +
                           (j.tool.empty() ? j.kind : j.tool);
        if (j.heldOrWaiting() || j.state == api::JobState::Queued) {
            line += " " + (j.phase.empty() ? std::string("queued") : j.phase);
        } else {
            line += " " + (j.phase.empty() ? std::string("running") : j.phase) + " " +
                    std::to_string(static_cast<int>(std::lround(j.progress * 100.0))) + "%";
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    if (unfinished > shown) {
        out += "\n+" + std::to_string(unfinished - shown) + " more";
    }
    out += "\nClick to open where the output lands.";
    return out;
}

StatusTarget agentTarget() { return {WorkspaceId::Create, {}}; }

StatusTarget jobTarget(const session::JobEntry& job) {
    if (job.origin == session::JobOrigin::Assistant) {
        return {WorkspaceId::Create, {}};
    }
    return {WorkspaceId::Render, {}}; // ADR-2398: the Render workspace lists every job and where its output landed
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
