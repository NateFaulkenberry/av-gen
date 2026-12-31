// ADR-2321: a stand-in process tree for the attach endpoint's tests (tests/unit/test_api_attach.cpp). Built only with
// the tests.
//
//   attach_helper mcp --attach <socket> [...]   the real relay (api::runAttachRelay), exactly as `avgen mcp --attach`
//   attach_helper parent <exe> [args...]        starts <exe args...> with this process's stdio, waits, exits with
//                                               its status: a registered "claude" whose child is the relay
//   attach_helper agent-read-guard <root>       the art agent's read guard (ai/read_guard.hpp)
//   attach_helper agent-gemini-guard <policy>   Gemini's hook (ai/gemini_guard.hpp)
//   attach_helper agent-gemini-watch            ends Gemini's processes when Studio is gone (ai/gemini_watch.hpp)
//   attach_helper sleep                         waits for end of stdin, then exits 0: a child that is not a relay

#include "ai/gemini_guard.hpp"
#include "ai/gemini_watch.hpp"
#include "ai/read_guard.hpp"
#include "api/attach_endpoint.hpp"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string_view>

extern char** environ;

int main(int argc, char** argv) {
    if (argc < 2) {
        return 64;
    }
    const std::string_view mode = argv[1];
    if (mode == "mcp") {
        return avgen::api::runAttachRelay(argc, argv);
    }
    if (mode == avgen::ai::kReadGuardCommand) { // ADR-3087: the art agent's read guard, as `avgen agent-read-guard`
        return avgen::ai::runAgentReadGuard(argc, argv);
    }
    if (mode == avgen::ai::kGeminiGuardCommand) { // ADR-3400
        return avgen::ai::runGeminiGuard(argc, argv);
    }
    if (mode == avgen::ai::kGeminiWatchCommand) {
        return avgen::ai::runGeminiWatch();
    }
    if (mode == "parent" && argc >= 3) {
        pid_t pid = 0;
        if (::posix_spawn(&pid, argv[2], nullptr, nullptr, &argv[2], environ) != 0) {
            return 65;
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0) {
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 66;
    }
    if (mode == "sleep") {
        char buffer[256];
        while (::read(STDIN_FILENO, buffer, sizeof buffer) > 0) {
        }
        return 0;
    }
    return 64;
}
