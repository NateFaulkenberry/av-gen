#include "ai/gemini_stream.hpp"

#include "ai/gemini_guard.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <utility>

namespace avgen::ai {
using nlohmann::json;

namespace {

std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::uint64_t count(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number_unsigned() ? it->get<std::uint64_t>() : 0;
}

// `input_tokens` leaves out what came from the cache (the recordings: 2724 beside 558 read). `output_tokens` holds the
// thinking.
StreamUsage usageOf(const json& j) {
    StreamUsage u;
    const auto it = j.find("usage");
    if (it != j.end() && it->is_object()) {
        u.inputTokens = count(*it, "input_tokens");
        u.outputTokens = count(*it, "output_tokens");
        u.cachedInputTokens = count(*it, "cache_read_tokens");
    }
    return u;
}

std::uint64_t since(std::uint64_t now, std::uint64_t before) { return now >= before ? now - before : now; }

} // namespace

std::string geminiToolName(const std::string& tool, const json& parameters) {
    if (tool == "call_mcp_tool" && parameters.is_object() && isGeminiServer(str(parameters, "ServerName"))) {
        return fmt::format("mcp__{}__{}", kGeminiMcpServer, str(parameters, "ToolName"));
    }
    if (tool == "read_file") {
        return "Read";
    }
    if (tool == "search_web") {
        return "WebSearch";
    }
    return tool;
}

std::string geminiUserLine(std::string_view text) {
    return json{{"event", "user"}, {"message", json{{"content", std::string(text)}}}}.dump(-1, ' ', false,
                                                                                          json::error_handler_t::replace) +
           "\n";
}

std::optional<GeminiInit> parseGeminiInit(const json& line) {
    if (!line.is_object() || str(line, "event") != "init") {
        return std::nullopt;
    }
    const auto it = line.find("init");
    if (it == line.end() || !it->is_object()) {
        return std::nullopt;
    }
    GeminiInit out{str(line, "conversation_id"), str(*it, "model"), str(*it, "cwd"), str(*it, "agent"), str(*it, "permission_mode")};
    if (out.conversation.empty() || out.model.empty() || out.cwd.empty() || out.agent.empty() || out.permissionMode.empty()) {
        return std::nullopt;
    }
    return out;
}

void GeminiStreamReader::wrote(std::string uuid) {
    const std::lock_guard lock(mutex_);
    unread_.push_back(std::move(uuid));
}

std::vector<StreamEvent> GeminiStreamReader::read(std::string_view line) {
    const std::lock_guard lock(mutex_);
    std::vector<StreamEvent> out;
    const json j = json::parse(line, nullptr, false);
    const std::string event = j.is_object() ? str(j, "event") : std::string{};
    const auto add = [&](StreamKind kind) -> StreamEvent& {
        StreamEvent e;
        e.kind = kind;
        e.type = event;
        e.sessionId = conversation_;
        out.push_back(std::move(e));
        return out.back();
    };
    const auto body = event.empty() ? j.end() : j.find(event);
    if (event.empty() || (body != j.end() && !body->is_object())) {
        add(StreamKind::Invalid);
        return out;
    }
    if (event == "init") {
        // Only read here; whether it is the launch that was checked is checkGeminiInit's to say. (agy leaves the model out
        // when none was asked for.)
        if (body == j.end() || str(j, "conversation_id").empty()) {
            add(StreamKind::Invalid);
            return out;
        }
        conversation_ = str(j, "conversation_id");
        model_ = str(*body, "model");
        StreamEvent& e = add(StreamKind::Init);
        e.subtype = "init";
        e.model = model_;
        e.raw = j;
        return out;
    }
    if (body == j.end()) {
        return out; // a kind of line this reader does not know
    }
    if (event == "step_update") {
        const json& s = *body;
        const std::string step = str(s, "step_type");
        const std::string state = str(s, "state");
        const bool over = state == "DONE" || state == "ERROR";
        if (step == "user_input") {
            if (over && !unread_.empty()) {
                turnMessage_ = std::move(unread_.front());
                unread_.pop_front();
                messageId_.clear();
                messageUsage_ = {};
                StreamEvent& begins = add(StreamKind::Init);
                begins.subtype = "init";
                begins.model = model_;
                add(StreamKind::UserMessage).uuid = turnMessage_;
            }
            return out;
        }
        if (step == "agent_response") {
            text_ += str(s, "text_delta");
            if (over) {
                StreamEvent& e = add(StreamKind::Assistant);
                e.text = std::exchange(text_, {});
                messageId_ = fmt::format("{}:{}", conversation_, s.value("step_index", json(-1)).dump());
                messageUsage_ = usageOf(s);
                e.messageId = messageId_;
                e.messageModel = model_;
                e.messageUsage = messageUsage_;
                if (!turnMessage_.empty()) {
                    e.userMessageUuids.push_back(turnMessage_);
                }
            }
            return out;
        }
        if (step == "tool") {
            const json info = s.value("tool_info", json::object());
            const std::string id = fmt::format("{}:{}", conversation_, s.value("step_index", json(-1)).dump());
            const json parameters = info.is_object() ? info.value("parameters", json::object()) : json::object();
            // Told once: a step can start with its parameters still missing and give them in a later line.
            if ((over || !parameters.empty()) && opened_.insert(id).second) {
                StreamEvent& e = add(StreamKind::Assistant);
                e.toolUses.push_back(StreamToolUse{id, geminiToolName(str(s, "tool_name"), parameters), parameters});
                e.messageId = messageId_.empty() ? id : messageId_;
                e.messageModel = model_;
                e.messageUsage = messageUsage_;
            }
            if (over) {
                opened_.erase(id);
                StreamToolResult r;
                r.toolUseId = id;
                r.isError = state == "ERROR";
                const json error = info.is_object() ? info.value("error", json::object()) : json::object();
                r.content = r.isError ? json(error.is_object() ? str(error, "message") : std::string{})
                                      : json(info.is_object() ? str(info, "output") : std::string{});
                add(StreamKind::ToolResults).toolResults.push_back(std::move(r));
            }
            return out;
        }
        return out;
    }
    if (event == "result") {
        const json& r = *body;
        // An interrupt ends the turn with a tool still open, and agy says nothing more about it.
        for (const std::string& id : opened_) {
            add(StreamKind::ToolResults).toolResults.push_back(StreamToolResult{id, true, "the turn ended before this was done"});
        }
        StreamEvent& e = add(StreamKind::Result);
        const StreamUsage now = usageOf(r);
        e.usage.inputTokens = since(now.inputTokens, total_.inputTokens);
        e.usage.outputTokens = since(now.outputTokens, total_.outputTokens);
        e.usage.cachedInputTokens = since(now.cachedInputTokens, total_.cachedInputTokens);
        total_ = now;
        e.numTurns = 1; // one message's turn, whatever the conversation has had
        e.isError = str(r, "status") != "SUCCESS";
        e.subtype = str(r, "finished_reason");
        if (e.subtype.empty()) {
            e.subtype = e.isError ? "error" : "success";
        }
        e.resultText = e.isError ? str(r, "error") : str(r, "response");
        if (const auto denied = r.find("denied_actions"); denied != r.end() && denied->is_array()) {
            e.permissionDenials.assign(denied->begin(), denied->end());
        }
        if (!turnMessage_.empty()) {
            e.userMessageUuids.push_back(std::exchange(turnMessage_, {}));
        }
        e.raw = j;
        text_.clear();
        opened_.clear();
        return out;
    }
    return out;
}

} // namespace avgen::ai
