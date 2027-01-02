#include "core/startup_state.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <fstream>
#include <system_error>
#include <utility>

namespace avgen::startup {

namespace fs = std::filesystem;

namespace {
// Written beside and renamed over, so a reader never sees half of it. Nothing here may fail a start: errors are dropped.
void put(const fs::path& file, const std::string& text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path temp = file.string() + "." + std::to_string(::getpid());
    {
        std::ofstream out(temp, std::ios::trunc);
        out << text;
        if (!out) {
            fs::remove(temp, ec);
            return;
        }
    }
    fs::rename(temp, file, ec);
    if (ec) {
        fs::remove(temp, ec);
    }
}

std::string get(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}
} // namespace

Marks readMarks(const fs::path& dir, const std::string& key) {
    std::error_code ec;
    Marks m;
    m.everDone = fs::exists(dir / "done", ec);
    m.doneHere = m.everDone && get(dir / "done") == key;
    m.begun = fs::exists(dir / "started", ec);
    return m;
}

void markStarted(const fs::path& dir) { put(dir / "started", "\n"); }

void markDone(const fs::path& dir, const std::string& key) {
    put(dir / "done", key + "\n");
    std::error_code ec;
    fs::remove(dir / "started", ec);
}

const char* splashWords(const Marks& marks, bool havePipelineCache) {
    return !marks.everDone && (marks.begun || !havePipelineCache) ? "Finishing installation" : "Loading";
}

double splashDelay(const Marks& marks) { return marks.doneHere ? kSplashDelayPrepared : 0.0; }

bool showsSplash(const StartKind& k) {
    return !(k.headless || k.render || k.frameCount || k.scripted || k.measuring || k.assistant);
}

std::optional<Lock> Lock::tryAcquire(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const int file = ::open((dir / "lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (file < 0) {
        return std::nullopt;
    }
    if (::flock(file, LOCK_EX | LOCK_NB) != 0) {
        ::close(file);
        return std::nullopt;
    }
    return Lock(file);
}

std::string failureSentence(const std::string& error) {
    const auto says = [&](const char* text) { return error.find(text) != std::string::npos; };
    if (says("not found in search directories")) { // ShaderLibrary::load
        return "A part of the app is missing. Install AV Gen again.";
    }
    if (says("GPU adapter") || says("GPU device") || says("WebGPU") || says("wgpuCreateInstance")) { // gpu::Context
        return "This Mac's graphics could not be started. Restart the Mac, then open AV Gen again.";
    }
    return "Something went wrong while it was loading. The log says what.";
}

Lock::Lock(Lock&& other) noexcept : file_(std::exchange(other.file_, -1)) {}

Lock& Lock::operator=(Lock&& other) noexcept {
    std::swap(file_, other.file_);
    return *this;
}

Lock::~Lock() {
    if (file_ >= 0) {
        ::close(file_); // closing lets the flock go
    }
}

void writeShare(const fs::path& dir, double share) { put(dir / "share", std::to_string(share) + "\n"); }

std::optional<double> readShare(const fs::path& dir) {
    const std::string text = get(dir / "share");
    if (text.empty()) {
        return std::nullopt;
    }
    return std::strtod(text.c_str(), nullptr);
}

void clearShare(const fs::path& dir) {
    std::error_code ec;
    fs::remove(dir / "share", ec);
}

} // namespace avgen::startup
