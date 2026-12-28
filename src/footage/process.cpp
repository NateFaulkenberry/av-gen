#include "footage/process.hpp"
#include "footage/reader.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <thread>

namespace avgen::footage {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kLogCap = 8192;
std::atomic<bool> held{false};

struct Fd {
    int n = -1;
    Fd() = default;
    explicit Fd(int v) : n(v) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { close(); }
    void close() {
        if (n >= 0) {
            ::close(n);
        }
        n = -1;
    }
};

} // namespace

void holdReading(bool hold) { held.store(hold); }
bool readingHeld() { return held.load(); }

Ended runProcess(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& cwd, const ai::RunProcesses& mark,
          std::chrono::seconds limit, const std::function<bool()>& cancelled, const std::function<void(const std::string&)>& line) {
    Ended end;
    int outPipe[2] = {-1, -1};
    int holdPipe[2] = {-1, -1};
    if (::pipe(outPipe) != 0) {
        end.error = std::strerror(errno);
        return end;
    }
    Fd outRead(outPipe[0]), outWrite(outPipe[1]);
    if (::pipe(holdPipe) != 0) {
        end.error = std::strerror(errno);
        return end;
    }
    Fd holdRead(holdPipe[0]), holdWrite(holdPipe[1]); // closes with this process, whatever happens to it
    for (const int fd : {outRead.n, outWrite.n, holdRead.n, holdWrite.n}) {
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, holdRead.n, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, outWrite.n, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, outWrite.n, STDERR_FILENO);
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
    posix_spawn_file_actions_addchdir(&actions, cwd.c_str());
#else
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<std::string> a = argv;
    std::vector<std::string> e = env;
    std::vector<char*> ca;
    std::vector<char*> ce;
    for (std::string& s : a) {
        ca.push_back(s.data());
    }
    for (std::string& s : e) {
        ce.push_back(s.data());
    }
    ca.push_back(nullptr);
    ce.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, a[0].c_str(), &actions, &attr, ca.data(), ce.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    outWrite.close();
    holdRead.close();
    if (rc != 0) {
        end.error = std::strerror(rc);
        return end;
    }
    (void)::fcntl(outRead.n, F_SETFL, O_NONBLOCK);
    std::string partial;
    const auto drain = [&] {
        char buf[8192];
        for (;;) {
            const ssize_t n = ::read(outRead.n, buf, sizeof buf);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return;
            }
            partial.append(buf, static_cast<std::size_t>(n));
            for (std::size_t at = partial.find('\n'); at != std::string::npos; at = partial.find('\n')) {
                const std::string one = partial.substr(0, at);
                partial.erase(0, at + 1);
                if (!one.starts_with("@@ ")) {
                    end.log += one + "\n";
                    if (end.log.size() > 2 * kLogCap) {
                        end.log.erase(0, end.log.size() - kLogCap);
                    }
                }
                line(one);
            }
            if (partial.size() > kLogCap) {
                partial.clear();
            }
        }
    };
    auto deadline = std::chrono::steady_clock::now() + limit;
    int status = 0;
    bool killed = false;
    bool standing = false;
    for (;;) {
        pollfd p{outRead.n, POLLIN, 0};
        (void)::poll(&p, 1, 100);
        if ((p.revents & POLLHUP) != 0 && (p.revents & POLLIN) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20}); // closed its output, not yet ended
        }
        drain();
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            break;
        }
        if (!killed && readingHeld() != standing) {
            standing = !standing;
            (void)::killpg(pid, standing ? SIGSTOP : SIGCONT);
        }
        if (standing) {
            deadline += std::chrono::milliseconds{100};
        }
        if (!killed) {
            end.cancelled = cancelled && cancelled();
            end.timedOut = !end.cancelled && std::chrono::steady_clock::now() > deadline;
            if (end.cancelled || end.timedOut) {
                (void)::killpg(pid, SIGKILL);
                killed = true;
            }
        }
    }
    (void)::killpg(pid, SIGKILL); // anything it left in its group
    (void)ai::stopRunProcesses(mark);
    drain();
    end.log += partial;
    end.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return end;
}

std::string lastWords(const std::string& log) {
    std::istringstream in(log);
    std::string one;
    std::string last;
    while (std::getline(in, one)) {
        if (one.find_first_not_of(" \t\r") != std::string::npos) {
            last = one;
        }
    }
    return last.substr(0, 400);
}

} // namespace avgen::footage
