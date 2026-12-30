#include "ai/agent_tools.hpp"

#include "ai/tool_context.hpp"
#include "api/version.hpp"

#include <string>
#include <utility>

namespace avgen::ai {
using nlohmann::json;

namespace {

ToolResult refuse(const json&, ToolContext&) {
    return ToolResult::failure(ToolErrorCode::FailedPrecondition, "agents are started by the assistant's own program here");
}

Tool make(std::string_view name, std::string title, std::string description, json input, json output, bool readOnly) {
    Tool tool;
    tool.listed = false; // offered to Gemini's roles; Claude Code has its own
    tool.definition.name = std::string(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    ToolAnnotations a;
    a.readOnly = readOnly;
    a.mutatesSession = !readOnly;
    a.permissions = {"read"};
    a.requiresMainThread = false;
    tool.definition.annotations = withLive(std::move(a), LiveShow::Never, "an agent's work competes with the show for the machine");
    tool.definition.since = api::kApiLevel;
    tool.execute = refuse;
    return tool;
}

} // namespace

bool isAgentTool(std::string_view tool) { return tool == kAgentStartTool || tool == kAgentStopTool || tool == kAgentListTool; }

std::vector<Tool> agentTools() {
    const json agent = schema::object({{"agent", schema::string("The agent's id")},
                                       {"role", schema::string("engine, art or reviewer")},
                                       {"description", schema::string("What it was started for")},
                                       {"state", schema::string("running, completed, failed or stopped")}},
                                      {"agent", "role", "state"}, true);
    std::vector<Tool> out;
    out.push_back(make(kAgentStartTool, "Start an agent",
                       "Hands a self-contained piece of the request to an agent that works in the background. Answers as soon as the "
                       "agent has started; its report comes to you as a message when it ends. The agent sees only `prompt`.",
                       schema::object({{"role", schema::string("Which agent", {"engine", "art", "reviewer"})},
                                       {"description", schema::string("What it will do, in a few words; the person sees it")},
                                       {"prompt", schema::string("Its whole brief")}},
                                      {"role", "description", "prompt"}),
                       agent, false));
    out.push_back(make(kAgentStopTool, "Stop an agent", "Stops one agent and leaves the others working. It sends no report.",
                       schema::object({{"agent", schema::string("Its id, from agent.start or agent.list")}}, {"agent"}), agent, false));
    out.push_back(make(kAgentListTool, "List agents", "The agents of this conversation and whether each still works.", schema::object(json::object()),
                       schema::object({{"agents", schema::array(json{{"type", "object"}}, "Each {agent, role, description, state}")}}, {"agents"}),
                       true));
    return out;
}

} // namespace avgen::ai
