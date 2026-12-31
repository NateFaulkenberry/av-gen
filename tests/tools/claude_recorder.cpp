// ADR-3400: writes down exactly what Studio gives `claude`, and plays the smallest Claude Code that lets a request
// finish. It takes no options of its own and judges nothing: tests/integration/test_claude_launch_bytes.cpp compares what it
// wrote with the recording made before AV Gen had a second assistant.
//
// AVGEN_CLAUDE_RECORD names the file it appends to, one JSON object a line:
//   {"launch": {argv, env (as given, in order), cwd, ownGroup, fds (open above 2), runMode, files: {name: {mode, text}}}}
//   {"stdin": "<a line as it came, without its newline>"}
//   {"signal": "INT"} | {"end": "eof"}
// The files are the ones the options name (--mcp-config, --settings, --agents), read at once, as Claude Code reads them.
// AVGEN_CLAUDE_RECORD_TURNS: how many user messages the first turn waits for before it is answered (default 1).

#include <nlohmann/json.hpp>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ; // NOLINT

using nlohmann::json;

namespace {

std::string recordPath;

void record(const json& entry) {
    std::ofstream out(recordPath, std::ios::app);
    out << entry.dump(-1, ' ', false, json::error_handler_t::replace) << "\n";
}

void emit(const json& line) { std::cout << line.dump() << std::endl; }

int modeOf(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<int>(st.st_mode & 0777) : -1;
}

} // namespace

int main(int argc, char** argv) {
    const char* path = std::getenv("AVGEN_CLAUDE_RECORD");
    if (path == nullptr) {
        return 2;
    }
    recordPath = path;
    json launch{{"argv", json::array()}, {"env", json::array()}, {"fds", json::array()}, {"files", json::object()}};
    launch["cwd"] = std::filesystem::current_path().string();
    launch["ownGroup"] = ::getpgrp() == ::getpid();
    for (int fd = 3; fd < 256; ++fd) {
        if (::fcntl(fd, F_GETFD) != -1) {
            launch["fds"].push_back(fd);
        }
    }
    for (char** e = environ; *e != nullptr; ++e) {
        launch["env"].push_back(*e);
    }
    std::string session = "none";
    std::string model;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        launch["argv"].push_back(a);
        if (i + 1 >= argc) {
            continue;
        }
        const std::string v = argv[i + 1];
        if (a == "--mcp-config" || a == "--settings" || a == "--agents") {
            std::ifstream in(v);
            launch["files"][std::filesystem::path(v).filename().string()] =
                json{{"mode", modeOf(v)}, {"text", std::string(std::istreambuf_iterator<char>(in), {})}};
            launch["runMode"] = modeOf(std::filesystem::path(v).parent_path().string());
        } else if (a == "--session-id") {
            session = v;
        } else if (a == "--resume") {
            session = std::filesystem::path(v).stem().string();
        } else if (a == "--model") {
            model = v;
        }
    }
    record(json{{"launch", launch}});
    std::signal(SIGINT, [](int) {
        // One short append; nothing else runs in this program at the time but a blocked read.
        const int fd = ::open(recordPath.c_str(), O_WRONLY | O_APPEND);
        constexpr char kLine[] = "{\"signal\":\"INT\"}\n";
        (void)!::write(fd, kLine, sizeof kLine - 1);
        ::_exit(0);
    });

    // Claude Code keeps the conversation where Studio looks for it when it resumes.
    if (const char* config = std::getenv("CLAUDE_CONFIG_DIR"), *project = std::getenv("CLAUDE_CODE_PROJECT_DIR_NAME");
        config != nullptr && project != nullptr) {
        const std::filesystem::path dir = std::filesystem::path(config) / "projects" / project;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::ofstream(dir / (session + ".jsonl"), std::ios::app) << "{}\n";
    }

    const char* waits = std::getenv("AVGEN_CLAUDE_RECORD_TURNS");
    int wanted = waits != nullptr ? std::atoi(waits) : 1;
    json read = json::array();
    std::string line;
    int turn = 0;
    while (std::getline(std::cin, line)) {
        record(json{{"stdin", line}});
        const json m = json::parse(line, nullptr, false);
        if (!m.is_object() || m.value("type", "") != "user") {
            continue;
        }
        if (read.empty()) {
            emit(json{{"type", "system"}, {"subtype", "init"}, {"session_id", session}, {"model", model},
                      {"claude_code_version", "2.1.356"}, {"tools", json::array()}, {"mcp_servers", json::array()}});
        }
        json replay = m;
        replay["isReplay"] = true;
        replay["session_id"] = session;
        emit(replay);
        read.push_back(m.value("uuid", ""));
        if (static_cast<int>(read.size()) < wanted) {
            continue;
        }
        wanted = 1;
        const std::string id = "msg_" + std::to_string(++turn);
        emit(json{{"type", "assistant"}, {"session_id", session}, {"user_message_uuids", read},
                  {"message", {{"id", id}, {"role", "assistant"}, {"model", model},
                               {"content", json::array({json{{"type", "text"}, {"text", "Done."}}})},
                               {"usage", {{"input_tokens", 1}, {"output_tokens", 1}}}}}});
        emit(json{{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"num_turns", 1}, {"result", "Done."},
                  {"session_id", session}, {"user_message_uuids", read}, {"usage", {{"input_tokens", 1}, {"output_tokens", 1}}}});
        emit(json{{"type", "system"}, {"subtype", "session_state_changed"}, {"state", "idle"}, {"session_id", session}});
        read = json::array();
    }
    record(json{{"end", "eof"}});
    return 0;
}
