#pragma once

// ADR-2882: a test that reads the log asks for the lines it needs, whatever level an earlier test left the process's
// default logger at. Several GPU test files call log::init(Error) in a static initialiser, and that replaces the default
// logger and sets its level for the whole binary: a warning logged after it never reached a test's sink, so a test that
// read a warning passed alone and failed in the full suite. The guard also removes its own sink (not "the last one")
// and puts the level back, on a failed REQUIRE too.

#include "core/log.hpp"
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>
#include <sstream>
#include <string>

namespace avgen::test {

class LogCapture {
public:
    explicit LogCapture(spdlog::level::level_enum level = spdlog::level::warn)
        : logger_(initialisedLogger()), previousLevel_(logger_->level()),
          sink_(std::make_shared<spdlog::sinks::ostream_sink_mt>(stream_)) {
        sink_->set_level(level);
        if (logger_->level() > level) logger_->set_level(level);
        logger_->sinks().push_back(sink_);
    }
    ~LogCapture() {
        auto& sinks = logger_->sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), std::static_pointer_cast<spdlog::sinks::sink>(sink_)),
                    sinks.end());
        logger_->set_level(previousLevel_);
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    [[nodiscard]] std::string str() const { return stream_.str(); }

private:
    // The engine makes its own default logger the first time anything asks it to (log::init). A capture taken before
    // that would watch the logger it replaces and see nothing, in a test that happens to run first in its process.
    static std::shared_ptr<spdlog::logger> initialisedLogger() {
        const auto level = spdlog::get_level(); // init sets its own; the capture leaves the level as it found it
        avgen::log::init();
        spdlog::set_level(level);
        return spdlog::default_logger();
    }
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::level::level_enum previousLevel_;
    mutable std::ostringstream stream_;
    std::shared_ptr<spdlog::sinks::ostream_sink_mt> sink_;
};

} // namespace avgen::test
