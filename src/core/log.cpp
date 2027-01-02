#include "core/log.hpp"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <memory>

namespace avgen::log {

namespace {
spdlog::level::level_enum toSpdlog(Level level) {
    switch (level) {
    case Level::Trace: return spdlog::level::trace;
    case Level::Debug: return spdlog::level::debug;
    case Level::Info: return spdlog::level::info;
    case Level::Warn: return spdlog::level::warn;
    case Level::Error: return spdlog::level::err;
    case Level::Off: return spdlog::level::off;
    }
    return spdlog::level::info;
}
std::shared_ptr<spdlog::sinks::basic_file_sink_mt> gFile;
} // namespace

void init(Level level) {
    static bool initialised = false;
    if (!initialised) {
        auto logger = spdlog::stderr_color_mt("avgen");
        spdlog::set_default_logger(logger);
        spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        initialised = true;
    }
    setLevel(level);
}

void setLevel(Level level) { spdlog::set_level(toSpdlog(level)); }

void startFile(const std::filesystem::path& file) {
    auto logger = spdlog::default_logger();
    if (gFile || !logger) {
        return;
    }
    try {
        gFile = std::make_shared<spdlog::sinks::basic_file_sink_mt>(file.string(), true);
    } catch (const spdlog::spdlog_ex&) {
        return; // no log file is no reason not to start
    }
    gFile->set_pattern("[%H:%M:%S.%e] [%l] %v");
    logger->sinks().push_back(gFile);
    logger->flush_on(spdlog::level::err);
}

void stopFile() {
    if (gFile) {
        gFile->flush();
        gFile->set_level(spdlog::level::off); // the list of sinks is not changed while threads may be logging
    }
}

} // namespace avgen::log
