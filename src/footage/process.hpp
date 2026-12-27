#pragma once

// One process of the footage tools (the reader, its installer), run to its end on the calling thread: in a group of its own, its
// output read line by line, stopped with everything it started, held while a live show runs. Its standard input is a pipe
// this process holds: when that closes, whatever happened to Studio, the process knows it is alone.

#include "ai/run_processes.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace avgen::footage {

struct Ended {
    int code = -1;
    bool cancelled = false;
    bool timedOut = false;
    std::string log;   // the end of what it wrote, without the lines that start with "@@ " (progress)
    std::string error; // why it did not start
};
[[nodiscard]] Ended runProcess(const std::vector<std::string>& argv, const std::vector<std::string>& env, const std::filesystem::path& cwd,
                               const ai::RunProcesses& mark, std::chrono::seconds limit, const std::function<bool()>& cancelled,
                               const std::function<void(const std::string&)>& line);

// The last line of a log that says something: a traceback's last line is the error.
[[nodiscard]] std::string lastWords(const std::string& log);

} // namespace avgen::footage
