#include "ai/claude_stream.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace avgen::ai {
namespace {

using nlohmann::json;

std::string str(const json& j, const char* key) {
    if (const auto it = j.find(key); it != j.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return {};
}

std::optional<double> number(const json& j, const char* key) {
    if (const auto it = j.find(key); it != j.end() && it->is_number()) {
        return it->get<double>();
    }
    return std::nullopt;
}

// A share of a limit: 0..1, else unknown.
std::optional<double> share(const json& j, const char* key) {
    const std::optional<double> v = number(j, key);
    return v && *v >= 0.0 && *v <= 1.0 ? v : std::nullopt;
}

// The window `name` of `rate_limit_info.unifiedWindows`, when it is there as an object.
std::optional<UsageWindow> usageWindow(const json& info, const char* name) {
    if (!info.is_object()) {
        return std::nullopt;
    }
    const auto all = info.find("unifiedWindows");
    if (all == info.end() || !all->is_object()) {
        return std::nullopt;
    }
    const auto w = all->find(name);
    if (w == all->end() || !w->is_object()) {
        return std::nullopt;
    }
    return UsageWindow{str(*w, "status"), share(*w, "utilization"), number(*w, "resetsAt")};
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool contains(const std::string& haystack, std::string_view needle) { return haystack.find(needle) != std::string::npos; }

// The text of an assistant message or a result's content: a string, or text blocks.
std::string textOf(const json& content) {
    if (content.is_string()) {
        return content.get<std::string>();
    }
    std::string out;
    if (content.is_array()) {
        for (const json& block : content) {
            if (block.is_object() && str(block, "type") == "text") {
                if (!out.empty()) {
                    out += "\n";
                }
                out += str(block, "text");
            } else if (block.is_string()) { // the probe's redacted form
                if (!out.empty()) {
                    out += "\n";
                }
                out += block.get<std::string>();
            }
        }
    }
    return out;
}

void readOrigin(const json& j, StreamEvent& e) {
    if (const auto o = j.find("origin"); o != j.end() && o->is_object()) {
        e.originKind = str(*o, "kind");
        e.originRunId = str(*o, "runId");
    }
}

void readAnswered(const json& j, StreamEvent& e) {
    if (const auto ids = j.find("user_message_uuids"); ids != j.end() && ids->is_array()) {
        for (const json& id : *ids) {
            if (id.is_string()) {
                e.userMessageUuids.push_back(id.get<std::string>());
            }
        }
    }
}

// "claude-opus-5-5[1m]" is claude-opus-5-5: only some lines carry the variant.
std::string modelName(const std::string& model) { return model.substr(0, model.find('[')); }

StreamUsage usageOf(const json& u) {
    StreamUsage out;
    if (!u.is_object()) {
        return out;
    }
    out.inputTokens = u.value("input_tokens", std::uint64_t{0});
    out.outputTokens = u.value("output_tokens", std::uint64_t{0});
    out.cachedInputTokens = u.value("cache_read_input_tokens", std::uint64_t{0});
    out.cacheWriteTokens = u.value("cache_creation_input_tokens", std::uint64_t{0});
    return out;
}

} // namespace

const char* streamKindName(StreamKind kind) {
    switch (kind) {
    case StreamKind::Init: return "init";
    case StreamKind::Assistant: return "assistant";
    case StreamKind::ToolResults: return "tool-results";
    case StreamKind::Result: return "result";
    case StreamKind::RateLimit: return "rate-limit";
    case StreamKind::ApiRetry: return "api-retry";
    case StreamKind::PermissionDenied: return "permission-denied";
    case StreamKind::Task: return "task";
    case StreamKind::UserMessage: return "user-message";
    case StreamKind::MessageState: return "message-state";
    case StreamKind::SessionState: return "session-state";
    case StreamKind::BackgroundTasks: return "background-tasks";
    case StreamKind::Other: return "other";
    case StreamKind::Invalid: return "invalid";
    }
    return "other";
}

const char* interruptionName(Interruption interruption) {
    switch (interruption) {
    case Interruption::None: return "none";
    case Interruption::UsageLimit: return "usage-limit";
    case Interruption::SignIn: return "sign-in";
    }
    return "none";
}

StreamEvent parseStreamLine(std::string_view line) {
    StreamEvent e;
    json j = json::parse(line, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        e.kind = StreamKind::Invalid;
        return e;
    }
    e.type = str(j, "type");
    e.subtype = str(j, "subtype");
    e.sessionId = str(j, "session_id");
    if (e.type == "system" && e.subtype == "init") {
        e.kind = StreamKind::Init;
        e.version = str(j, "claude_code_version");
        e.model = str(j, "model");
        if (const auto t = j.find("tools"); t != j.end() && t->is_array()) {
            for (const json& name : *t) {
                if (name.is_string()) {
                    e.tools.push_back(name.get<std::string>());
                }
            }
        }
        if (const auto m = j.find("mcp_servers"); m != j.end() && m->is_array()) {
            for (const json& s : *m) {
                if (s.is_object()) {
                    e.mcpServers.emplace_back(str(s, "name"), str(s, "status"));
                }
            }
        }
    } else if (e.type == "system" && e.subtype == "api_retry") {
        e.kind = StreamKind::ApiRetry;
        e.retryError = str(j, "error");
        e.attempt = j.value("attempt", 0);
    } else if (e.type == "system" && e.subtype == "background_tasks_changed") {
        e.kind = StreamKind::BackgroundTasks;
        const auto tasks = j.find("tasks");
        if (tasks == j.end() || !tasks->is_array()) {
            e.kind = StreamKind::Other; // no list is not an empty one
        } else {
            for (const json& t : *tasks) {
                if (t.is_object()) {
                    e.runningTasks.push_back(str(t, "task_id"));
                }
            }
        }
    } else if (e.type == "system" && e.subtype == "session_state_changed") {
        e.kind = StreamKind::SessionState;
        e.idle = str(j, "state") == "idle";
    } else if (e.type == "command_lifecycle") {
        e.kind = StreamKind::MessageState;
        e.uuid = str(j, "command_uuid");
        e.messageState = str(j, "state");
    } else if (e.type == "system" && e.subtype.starts_with("task_")) {
        e.kind = StreamKind::Task;
        e.taskId = str(j, "task_id");
        e.taskRunId = str(j, "run_id");
        e.taskType = str(j, "task_type");
        if (const auto b = j.find("is_backgrounded"); b != j.end() && b->is_boolean()) {
            e.taskBackground = b->get<bool>();
        }
        e.taskToolUseId = str(j, "tool_use_id");
        e.taskDescription = str(j, "description");
        e.taskAgent = str(j, "subagent_type");
        e.taskStatus = str(j, "status");
        e.taskSummary = str(j, "summary");
        if (const auto patch = j.find("patch"); patch != j.end() && patch->is_object() && e.taskStatus.empty()) {
            e.taskStatus = str(*patch, "status");
        }
        if (const auto u = j.find("usage"); u != j.end() && u->is_object()) {
            e.taskTotalTokens = u->value("total_tokens", std::uint64_t{0});
            e.taskToolUses = u->value("tool_uses", std::uint64_t{0});
            e.taskDurationMs = u->value("duration_ms", std::uint64_t{0});
        }
    } else if (e.type == "tool_progress" || (e.type == "system" && e.subtype == "tool_progress")) {
        e.kind = StreamKind::Task;
        e.subtype = "tool_progress";
        e.parentToolUseId = str(j, "parent_tool_use_id");
        if (const auto r = j.find("subagent_retry"); r != j.end() && r->is_object()) {
            e.subagentRetry = true;
            e.subagentRateLimited = r->value("error_status", 0) == 429 || str(*r, "error_category") == "rate_limit";
        }
    } else if (e.type == "system" && e.subtype.starts_with("permission")) {
        e.kind = StreamKind::PermissionDenied;
    } else if (e.type == "assistant") {
        e.kind = StreamKind::Assistant;
        e.error = str(j, "error");
        e.parentToolUseId = str(j, "parent_tool_use_id");
        readAnswered(j, e);
        if (const auto m = j.find("message"); m != j.end() && m->is_object()) {
            e.messageId = str(*m, "id");
            e.messageModel = modelName(str(*m, "model"));
            if (const auto u = m->find("usage"); u != m->end()) {
                e.messageUsage = usageOf(*u);
            }
            if (const auto c = m->find("content"); c != m->end()) {
                e.text = textOf(*c);
                if (c->is_array()) {
                    for (const json& block : *c) {
                        if (block.is_object() && str(block, "type") == "tool_use") {
                            e.toolUses.push_back(StreamToolUse{str(block, "id"), str(block, "name"),
                                                               block.value("input", json::object())});
                        }
                    }
                }
            }
        } else if (const auto t = j.find("text"); t != j.end()) {
            e.text = textOf(*t); // the probe's redacted authentication line
        }
    } else if (e.type == "user") {
        e.kind = StreamKind::ToolResults;
        if (const auto m = j.find("message"); m != j.end() && m->is_object()) {
            if (const auto c = m->find("content"); c != m->end() && c->is_array()) {
                for (const json& block : *c) {
                    if (block.is_object() && str(block, "type") == "tool_result") {
                        e.toolResults.push_back(StreamToolResult{str(block, "tool_use_id"), block.value("is_error", false),
                                                                 block.value("content", json())});
                    }
                }
            }
        }
        e.parentToolUseId = str(j, "parent_tool_use_id");
        readOrigin(j, e);
        if (const auto r = j.find("tool_use_result"); r != j.end() && r->is_object()) {
            e.asyncLaunched = str(*r, "status") == "async_launched";
            e.asyncAgentId = str(*r, "agentId");
        }
        if (e.toolResults.empty()) {
            const auto replay = j.find("isReplay");
            const bool replayed = replay != j.end() && replay->is_boolean() && replay->get<bool>();
            e.kind = replayed ? StreamKind::UserMessage : StreamKind::Other;
            e.uuid = str(j, "uuid");
        }
    } else if (e.type == "result") {
        e.kind = StreamKind::Result;
        e.isError = j.value("is_error", false);
        readOrigin(j, e);
        readAnswered(j, e);
        if (const auto r = j.find("result"); r != j.end()) {
            e.resultText = textOf(*r);
        }
        if (const auto s = j.find("api_error_status"); s != j.end() && s->is_number_integer()) {
            e.apiErrorStatus = s->get<int>();
        }
        e.numTurns = j.value("num_turns", 0);
        if (const auto u = j.find("usage"); u != j.end()) {
            e.usage = usageOf(*u);
        }
        if (const auto all = j.find("modelUsage"); all != j.end() && all->is_object()) {
            for (const auto& [model, u] : all->items()) {
                if (u.is_object()) {
                    StreamUsage& spent = e.modelUsage[modelName(model)];
                    spent.inputTokens += u.value("inputTokens", std::uint64_t{0});
                    spent.outputTokens += u.value("outputTokens", std::uint64_t{0});
                    spent.cachedInputTokens += u.value("cacheReadInputTokens", std::uint64_t{0});
                    spent.cacheWriteTokens += u.value("cacheCreationInputTokens", std::uint64_t{0});
                }
            }
        }
        if (const auto d = j.find("permission_denials"); d != j.end() && d->is_array()) {
            e.permissionDenials.assign(d->begin(), d->end());
        }
    } else if (e.type == "rate_limit_event") {
        e.kind = StreamKind::RateLimit;
        const json info = j.value("rate_limit_info", json::object());
        e.rateLimit.raw = info;
        e.rateLimit.status = str(info, "status");
        e.rateLimit.resetsAt = number(info, "resetsAt");
        e.rateLimit.rateLimitType = str(info, "rateLimitType");
        e.rateLimit.utilization = share(info, "utilization");
        e.rateLimit.fiveHour = usageWindow(info, "five_hour");
        e.rateLimit.sevenDay = usageWindow(info, "seven_day");
        // The named window: the event's own numbers and the window's fill each other in. A newer Claude Code gives the
        // share only in the window, an older one only at the top.
        const bool fiveNamed = e.rateLimit.rateLimitType == "five_hour";
        if (fiveNamed || e.rateLimit.rateLimitType == "seven_day") {
            std::optional<UsageWindow>& named = fiveNamed ? e.rateLimit.fiveHour : e.rateLimit.sevenDay;
            if (!named) {
                named = UsageWindow{};
            }
            if (!e.rateLimit.status.empty()) {
                named->status = e.rateLimit.status;
            }
            if (!e.rateLimit.utilization) {
                e.rateLimit.utilization = named->utilization;
            }
            named->utilization = e.rateLimit.utilization;
            if (!e.rateLimit.resetsAt) {
                e.rateLimit.resetsAt = named->resetsAt;
            }
            named->resetsAt = e.rateLimit.resetsAt;
        }
    } else {
        e.kind = StreamKind::Other;
    }
    e.raw = std::move(j);
    return e;
}

bool limitWording(std::string_view text) {
    const std::string t = lower(text);
    return (contains(t, "hit your") && contains(t, "limit")) || contains(t, "usage limit") ||
           contains(t, "limit reached") || (contains(t, "rate limit") && contains(t, "reset"));
}

bool signInWording(std::string_view text) {
    const std::string t = lower(text);
    return contains(t, "not logged in") || contains(t, "please run /login") || contains(t, "login expired") ||
           contains(t, "oauth token has expired") || contains(t, "sign in again");
}

Interruption classifyInterruption(const StreamEvent& event) {
    switch (event.kind) {
    case StreamKind::RateLimit:
        return event.rateLimit.rejected() ? Interruption::UsageLimit : Interruption::None;
    case StreamKind::Assistant:
        if (event.error == "authentication_failed") {
            return Interruption::SignIn;
        }
        if (event.error == "rate_limit") {
            return Interruption::UsageLimit;
        }
        return Interruption::None;
    case StreamKind::Result:
        if (!event.isError) {
            return Interruption::None;
        }
        if (event.apiErrorStatus == 429 || limitWording(event.resultText)) {
            return Interruption::UsageLimit;
        }
        if (event.apiErrorStatus == 401 || signInWording(event.resultText)) {
            return Interruption::SignIn;
        }
        return Interruption::None;
    case StreamKind::ApiRetry:
        // A retry is Claude Code still trying; only a sign-in it cannot get past is the person's to fix.
        return event.retryError == "authentication_failed" ? Interruption::SignIn : Interruption::None;
    default: return Interruption::None;
    }
}

std::string userMessageLine(std::string_view text, std::string_view uuid) {
    const json message{{"type", "user"},
                       {"uuid", uuid},
                       {"priority", "next"},
                       {"origin", json{{"kind", "human"}}},
                       {"client_composed", true},
                       {"message", json{{"role", "user"}, {"content", json::array({json{{"type", "text"}, {"text", text}}})}}}};
    return message.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
}

std::optional<CliVersion> parseCliVersion(std::string_view text) {
    CliVersion v;
    int* parts[3] = {&v.major, &v.minor, &v.patch};
    const char* p = text.data();
    const char* end = text.data() + text.size();
    while (p < end && std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    for (int i = 0; i < 3; ++i) {
        const auto [next, ec] = std::from_chars(p, end, *parts[i]);
        if (ec != std::errc{} || next == p) {
            return std::nullopt;
        }
        p = next;
        if (i < 2) {
            if (p >= end || *p != '.') {
                return std::nullopt;
            }
            ++p;
        }
    }
    return v;
}

} // namespace avgen::ai
