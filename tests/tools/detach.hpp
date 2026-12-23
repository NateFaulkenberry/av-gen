#pragma once

// A process that leaves its run's process group, for the stand-ins of the art lanes (tests/tools). What a script can do
// with `os.setsid()` or a double fork: killing the group no longer reaches it. It ends by itself after two minutes.
//
//   setsid   a child in a session of its own
//   double   the same, started by a child that has already exited (its parent is launchd)
//   hop      a child in a session of its own that forks and exits over and over, so its pid never stays the same
//
// The pid is written to `file` (for `hop`, the first one) through a rename, so a reader never sees half of it.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

inline void detachedReport(const std::string& file) {
    const std::string tmp = file + ".tmp";
    {
        std::ofstream out(tmp);
        out << ::getpid() << "\n";
    }
    std::rename(tmp.c_str(), file.c_str());
}

inline void detach(const std::string& how, const std::string& file) {
    std::remove(file.c_str());
    const pid_t child = ::fork();
    if (child != 0) {
        if (how == "double" && child > 0) {
            int status = 0;
            ::waitpid(child, &status, 0);
        }
        // Not before it has left the group and said so.
        for (int i = 0; i < 500 && ::access(file.c_str(), F_OK) != 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return;
    }
    ::setsid();
    ::signal(SIGHUP, SIG_IGN);
    if (how == "double" && ::fork() != 0) {
        ::_exit(0);
    }
    detachedReport(file);
    const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (std::chrono::steady_clock::now() < until) {
        if (how == "hop") {
            ::usleep(200);
            const pid_t next = ::fork();
            if (next > 0) {
                ::_exit(0);
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    ::_exit(0);
}
