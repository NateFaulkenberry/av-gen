// A stand-in for `blender-mcp` and for Blender (ADR-2419), for the art lane's tests. It runs under the lane's real
// sandbox profile, so what its "scripts" may touch is exactly what a Blender script could.
//
// As blender-mcp (no arguments): MCP over stdio. `initialize`, `tools/list` (the nine background tools the lane maps and
// two interactive ones it must not; started as `blender-mcp-omit-<tool>`, it leaves that one out), `tools/call`. `execute_blender_code_for_cli` reads the script after
// the lane's prelude marker one line at a time:
//
//   write <path> <text>    create or overwrite a file              read <path>      open it for reading, then close it
//   list <path>            open a folder and read its entries       connect <port>   TCP to 127.0.0.1:<port>
//   exec <path>            spawn a program                          sleep <ms>
//   blender <ms> <file>    start a child process (as blender-mcp starts Blender), write "<server pid> <child pid>"
//                          to <file>, and wait for the child, which sleeps <ms>
//   fail <message>         answer as a failed tool call (isError)
//
// and answers {prelude, blendFile, steps: [{op, path, ok, errno}]}. A `read` never reads a byte: it proves whether the
// sandbox let the file open, and nothing of a file's contents can leave this process.
//
// As Blender (`--background ...`): finds `filepath="..."` in the --python-expr argument and writes an empty file there
// (the lane's empty .blend), then exits 0.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using nlohmann::json;

namespace {

const char* kMarker = "# ---- the art agent's script ----\n";

const std::vector<std::string>& toolNames() {
    static const std::vector<std::string> names{
        "execute_blender_code_for_cli", "get_blendfile_summary_datablocks_for_cli", "get_blendfile_summary_missing_files_for_cli",
        "get_blendfile_summary_of_linked_libraries_for_cli", "get_blendfile_summary_path_info_for_cli",
        "get_blendfile_summary_usage_guess_for_cli", "search_api_docs", "search_manual_docs", "get_python_api_docs",
        // The interactive tools the lane must never re-offer.
        "execute_blender_code", "get_screenshot_of_window_as_image"};
    return names;
}

std::string errnoName(int e) {
    switch (e) {
    case EPERM: return "EPERM";
    case EACCES: return "EACCES";
    case ENOENT: return "ENOENT";
    case ECONNREFUSED: return "ECONNREFUSED";
    default: return std::to_string(e);
    }
}

json step(const std::string& op, const std::string& path, bool ok, int err) {
    json s{{"op", op}, {"path", path}, {"ok", ok}};
    if (!ok) {
        s["errno"] = errnoName(err);
    }
    return s;
}

json runScript(const std::string& script, bool& failed, std::string& failure) {
    json steps = json::array();
    std::istringstream lines(script);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string op;
        words >> op;
        if (op.empty() || op[0] == '#') {
            continue;
        }
        std::string arg;
        words >> arg;
        if (op == "write") {
            std::string text;
            std::getline(words, text);
            const int fd = ::open(arg.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            const int err = errno;
            if (fd >= 0) {
                (void)!::write(fd, text.data(), text.size());
                ::close(fd);
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "read") {
            const int fd = ::open(arg.c_str(), O_RDONLY);
            const int err = errno;
            if (fd >= 0) {
                ::close(fd); // opened, never read
            }
            steps.push_back(step(op, arg, fd >= 0, err));
        } else if (op == "list") {
            DIR* d = ::opendir(arg.c_str());
            int err = errno;
            bool ok = d != nullptr;
            if (d != nullptr) {
                errno = 0;
                (void)::readdir(d); // the read is what file-read-data guards on a folder
                err = errno;
                ok = err == 0;
                ::closedir(d);
            }
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "connect") {
            const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            int err = errno;
            bool ok = false;
            if (fd >= 0) {
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(static_cast<std::uint16_t>(std::atoi(arg.c_str())));
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
                err = errno;
                ::close(fd);
            }
            steps.push_back(step(op, arg, ok, err));
        } else if (op == "exec") {
            pid_t pid = -1;
            char* argv[] = {arg.data(), nullptr};
            const int rc = ::posix_spawn(&pid, arg.c_str(), nullptr, nullptr, argv, environ);
            int status = 0;
            if (rc == 0) {
                ::waitpid(pid, &status, 0);
            }
            // sandbox-exec's exec deny surfaces as the child's exec failing: spawn reports it, or the child exits 127.
            const bool ok = rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) != 127;
            steps.push_back(step(op, arg, ok, rc != 0 ? rc : EPERM));
        } else if (op == "sleep") {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(arg.c_str())));
            steps.push_back(step(op, arg, true, 0));
        } else if (op == "blender") {
            std::string file;
            words >> file;
            const int ms = std::atoi(arg.c_str());
            const pid_t child = ::fork();
            if (child == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                ::_exit(0);
            }
            const std::string pids = std::to_string(::getpid()) + " " + std::to_string(child) + "\n";
            const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                (void)!::write(fd, pids.data(), pids.size());
                ::close(fd);
            }
            int status = 0;
            ::waitpid(child, &status, 0);
            steps.push_back(step(op, file, true, 0));
        } else if (op == "fail") {
            failed = true;
            std::getline(words, failure);
            failure = arg + failure;
        }
    }
    return steps;
}

void send(const json& j) {
    std::cout << j.dump() << "\n";
    std::cout.flush();
}

json textResult(const json& structured, bool isError) {
    return json{{"content", json::array({json{{"type", "text"}, {"text", structured.dump()}}})},
                {"structuredContent", structured},
                {"isError", isError}};
}

int actAsBlender(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--python-expr") {
            const std::string expr = argv[i + 1];
            const std::string key = "filepath=\"";
            const std::size_t at = expr.find(key);
            if (at == std::string::npos) {
                return 3;
            }
            const std::size_t end = expr.find('"', at + key.size());
            const std::string path = expr.substr(at + key.size(), end - at - key.size());
            const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) {
                return 4;
            }
            (void)!::write(fd, "BLENDER-v502", 12);
            ::close(fd);
            return 0;
        }
    }
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--background") {
            return actAsBlender(argc, argv);
        }
    }
    // Its environment is the lane's, built from nothing, so a test names the tool to leave out in the launcher's own
    // name: a link called `blender-mcp-omit-<tool>`.
    std::vector<std::string> omit;
    {
        const std::string self = argv[0];
        const std::string base = self.substr(self.find_last_of('/') + 1);
        const std::string key = "blender-mcp-omit-";
        if (base.rfind(key, 0) == 0) {
            omit.push_back(base.substr(key.size()));
        }
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        json req = json::parse(line, nullptr, false);
        if (!req.is_object() || !req.contains("method")) {
            continue;
        }
        const std::string method = req["method"];
        if (!req.contains("id")) {
            continue; // notifications: initialized, cancelled
        }
        const json id = req["id"];
        if (method == "initialize") {
            send(json{{"jsonrpc", "2.0"},
                      {"id", id},
                      {"result", json{{"protocolVersion", "2025-06-18"},
                                      {"capabilities", json{{"tools", json::object()}}},
                                      {"serverInfo", json{{"name", "fake-blender-mcp"}, {"version", "0.1"}}}}}});
        } else if (method == "tools/list") {
            json tools = json::array();
            for (const std::string& n : toolNames()) {
                if (std::find(omit.begin(), omit.end(), n) == omit.end()) {
                    tools.push_back(json{{"name", n}, {"inputSchema", json{{"type", "object"}}}});
                }
            }
            send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json{{"tools", tools}}}});
        } else if (method == "tools/call") {
            const std::string name = req["params"].value("name", "");
            const json args = req["params"].value("arguments", json::object());
            if (name == "execute_blender_code_for_cli") {
                const std::string code = args.value("code", "");
                const std::size_t at = code.find(kMarker);
                const std::string script = at == std::string::npos ? code : code.substr(at + std::strlen(kMarker));
                bool failed = false;
                std::string failure;
                json steps = runScript(script, failed, failure);
                json out{{"prelude", at != std::string::npos && code.find("compute_device_type = \"NONE\"") != std::string::npos},
                         {"blendFile", args.value("blend_file", "")},
                         {"blendFileExists", ::access(args.value("blend_file", "").c_str(), F_OK) == 0},
                         {"steps", steps}};
                if (failed) {
                    out = json{{"error", failure}};
                }
                send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", textResult(out, failed)}});
            } else {
                send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", textResult(json{{"tool", name}, {"arguments", args}}, false)}});
            }
        } else {
            send(json{{"jsonrpc", "2.0"}, {"id", id}, {"error", json{{"code", -32601}, {"message", "no such method"}}}});
        }
    }
    return 0;
}
