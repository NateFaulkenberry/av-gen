#pragma once

// U-20: the test harness for the Claude Code control plane. The model is played by the fake `claude`
// (tests/tools/fake_claude.cpp), started by the real ClaudeSession with Studio's real argv and environment; it starts
// the real relay (the attach helper, which runs `api::runAttachRelay` exactly as `avgen mcp --attach` does) from the
// mcp.json Studio wrote, and calls Studio's tools through the real attach endpoint and the real ToolRunner. Only the
// model's judgement is scripted, in the turn format the old ScriptedProvider read.
//
// Every run gets a throwaway account folder (CLAUDE_CONFIG_DIR) under its own temporary folder. No account, no
// network, and nothing outside that folder is read or written.

#include "ai/control_plane.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fake {

using nlohmann::json;

struct Call {
    std::string id;
    std::string name;
    json arguments = json::object();
    Call(std::string i, std::string n, json a = json::object())
        : id(std::move(i)), name(std::move(n)), arguments(std::move(a)) {}
};

// One scripted model turn: text and tool calls (none ends the request), or an error instead of the turn. `extra`
// carries the fake's test-only keys ("limit", "authFailure", "rateLimit", "apiRetry", "delayMs").
struct Turn {
    std::string text;
    std::vector<Call> calls;
    std::string error;
    json extra = json::object();
    Turn(std::string t = {}, std::vector<Call> c = {}, std::string e = {}, json x = json::object())
        : text(std::move(t)), calls(std::move(c)), error(std::move(e)), extra(std::move(x)) {}
};

inline json scriptOf(const std::vector<Turn>& turns) {
    json list = json::array();
    for (const Turn& t : turns) {
        json j = t.extra.is_object() ? t.extra : json::object();
        if (!t.text.empty()) {
            j["text"] = t.text;
        }
        if (!t.error.empty()) {
            j["error"] = t.error;
        }
        json calls = json::array();
        for (const Call& c : t.calls) {
            calls.push_back(json{{"id", c.id}, {"name", c.name}, {"arguments", c.arguments}});
        }
        if (!calls.empty()) {
            j["toolCalls"] = std::move(calls);
        }
        list.push_back(std::move(j));
    }
    return json{{"turns", std::move(list)}};
}

class Rig {
public:
    std::filesystem::path root;
    std::filesystem::path scriptFile;
    std::filesystem::path logFile;

    Rig() {
        static int counter = 0;
        std::error_code ec;
        root = std::filesystem::temp_directory_path(ec) / ("avgen-fake-claude-" + std::to_string(::getpid()) + "-" +
                                                          std::to_string(counter++));
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root / "accounts", ec);
        root = std::filesystem::weakly_canonical(root, ec);
        scriptFile = root / "script.json";
        logFile = root / "fake.log";
    }
    ~Rig() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void script(const std::vector<Turn>& turns) const { scriptJson(scriptOf(turns)); }
    void scriptJson(const json& doc) const {
        std::ofstream out(scriptFile);
        out << doc.dump(2);
    }
    // An account's throwaway CLAUDE_CONFIG_DIR, made on first use.
    [[nodiscard]] std::filesystem::path account(const std::string& id) const {
        const std::filesystem::path dir = root / "accounts" / id;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }
    [[nodiscard]] avgen::ai::ClaudeSetup setup(const std::string& accountId = "test") const {
        avgen::ai::ClaudeSetup s;
        s.executable = AVGEN_FAKE_CLAUDE;
        s.configDir = account(accountId);
        s.account = accountId;
        s.model = "opus";
        s.effort = "high";
        s.extraEnvironment = {{"AVGEN_FAKE_CLAUDE_SCRIPT", scriptFile.string()}, {"AVGEN_FAKE_CLAUDE_LOG", logFile.string()}};
        return s;
    }
    // Points the plane at the fake on account `accountId`, with the attach helper as the relay.
    void apply(avgen::ai::ControlPlane& plane, const std::string& accountId = "test") const {
        plane.setClaude(setup(accountId));
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
    }

    // The fake's log, every record or those of one event ("start", "user", "tool_result", "tools", "resumed", ...).
    [[nodiscard]] std::vector<json> records(const std::string& event = {}) const {
        std::vector<json> out;
        std::ifstream in(logFile);
        std::string line;
        while (std::getline(in, line)) {
            json j = json::parse(line, nullptr, false);
            if (j.is_object() && (event.empty() || j.value("event", "") == event)) {
                out.push_back(std::move(j));
            }
        }
        return out;
    }
    // What the model was sent back for a tool call, by call id: the call envelope (success, result, error, ...).
    [[nodiscard]] json resultOf(const std::string& id) const {
        json found;
        for (const json& r : records("tool_result")) {
            if (r.value("id", "") == id) {
                found = r.value("content", json());
            }
        }
        return found;
    }
    [[nodiscard]] std::vector<std::string> userMessages() const {
        std::vector<std::string> out;
        for (const json& r : records("user")) {
            out.push_back(r.value("text", ""));
        }
        return out;
    }
    // The argv of the `n`th launch (0-based).
    [[nodiscard]] std::vector<std::string> argv(std::size_t n = 0) const {
        const auto starts = records("start");
        if (n >= starts.size()) {
            return {};
        }
        return starts[n].at("argv").get<std::vector<std::string>>();
    }
    [[nodiscard]] static std::string flag(const std::vector<std::string>& argv, const std::string& name) {
        for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
            if (argv[i] == name) {
                return argv[i + 1];
            }
        }
        return {};
    }
};

} // namespace fake
