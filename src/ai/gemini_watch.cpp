#include "ai/gemini_watch.hpp"

#include "ai/run_processes.hpp"

#include <cerrno>
#include <csignal>
#include <set>
#include <utility>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {

namespace {

bool markShaped(const std::string& mark) {
    if (mark.empty() || mark.size() > 200) {
        return false;
    }
    for (const char c : mark) {
        const bool fine = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!fine) {
            return false;
        }
    }
    return true;
}

} // namespace

GeminiWatch::~GeminiWatch() {
    if (in_ >= 0) {
        ::close(in_);
    }
    if (pid_ > 0) {
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
    }
}

pid_t GeminiWatch::pid() const {
    const std::lock_guard lock(mutex_);
    return pid_;
}

bool GeminiWatch::say(char what, const std::string& mark) {
    const std::string line = what + mark + "\n"; // shorter than a pipe takes at once
    ssize_t n = 0;
    while ((n = ::write(in_, line.data(), line.size())) < 0 && errno == EINTR) {
    }
    return n == static_cast<ssize_t>(line.size());
}

bool GeminiWatch::add(const std::filesystem::path& helper, const std::string& mark) {
    if (!markShaped(mark)) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    if (in_ >= 0 && say('+', mark)) {
        return true;
    }
    if (in_ >= 0) { // it is gone
        ::close(std::exchange(in_, -1));
        int status = 0;
        (void)::waitpid(std::exchange(pid_, -1), &status, 0);
    }
    int p[2];
    if (::pipe(p) != 0) {
        return false;
    }
    (void)::fcntl(p[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(p[1], F_SETFD, FD_CLOEXEC); // no other program Studio starts may keep it open
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(p[1], F_SETNOSIGPIPE, 1);
#endif
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, p[0], STDIN_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP; // Ctrl-C in Studio's terminal is not for it
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    std::string program = helper.string();
    std::string command = kGeminiWatchCommand;
    char* argv[] = {program.data(), command.data(), nullptr};
    char* env[] = {nullptr};
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, program.c_str(), &actions, &attr, argv, env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(p[0]);
    if (rc != 0) {
        ::close(p[1]);
        return false;
    }
    pid_ = pid;
    in_ = p[1];
    return say('+', mark);
}

void GeminiWatch::remove(const std::string& mark) {
    const std::lock_guard lock(mutex_);
    if (in_ >= 0 && markShaped(mark)) {
        (void)say('-', mark);
    }
}

int runGeminiWatch() {
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) { // what ends Studio may be sent to everything it started
        std::signal(s, SIG_IGN);
    }
    std::set<std::string> marks;
    std::string buffer;
    char chunk[1024];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        for (std::size_t nl = 0; (nl = buffer.find('\n')) != std::string::npos; buffer.erase(0, nl + 1)) {
            const std::string mark = nl > 1 ? buffer.substr(1, nl - 1) : std::string{};
            if (markShaped(mark) && buffer.front() == '+') {
                marks.insert(mark);
            } else if (buffer.front() == '-') {
                marks.erase(mark);
            }
        }
    }
    bool all = true;
    for (int look = 0; look < 3 && !marks.empty(); ++look) { // again: one that was only starting had no mark yet
        if (look > 0) {
            ::usleep(400'000);
        }
        all = true;
        for (const std::string& mark : marks) {
            all = stopRunProcesses({mark, false, {}, -1}) && all;
        }
    }
    return all ? 0 : 1;
}

} // namespace avgen::ai
