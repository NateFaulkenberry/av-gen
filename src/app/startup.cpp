#include "app/startup.hpp"

#include "api/version.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/shader_library.hpp"
#include "platform/splash.hpp"
#include "platform/window.hpp"
#include "rendering/composition_renderer.hpp"
#include "rendering/output_mapper.hpp"
#include "rendering/scene_renderer.hpp"

#include <SDL3/SDL.h>
#include <fmt/format.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace avgen::app {

namespace {

// About how many pipelines a start creates: one start does not know its own total until it has asked for the last.
constexpr int kPipelines = 160;
// Where the bar is when the last pipeline lands; the steps after it say the rest.
constexpr double kPipelinesEnd = 0.92;
// The longest a start waits for another process's preparation before it carries on and does the work itself.
constexpr std::chrono::seconds kWaitForPreparation{180};

double gMainReached = 0.0;

std::string systemValue(const char* name) {
#if defined(__APPLE__)
    char buffer[128] = {};
    std::size_t size = sizeof(buffer) - 1;
    if (::sysctlbyname(name, buffer, &size, nullptr, 0) == 0) {
        return buffer;
    }
#else
    (void)name;
#endif
    return {};
}

double shareOf(std::uint64_t started, std::uint64_t landed) {
    return static_cast<double>(landed) / static_cast<double>(std::max<std::uint64_t>(kPipelines, started));
}

bool havePipelineCache() {
    const auto cache = platform::cacheDirectory();
    std::error_code ec;
    return !cache.empty() && std::filesystem::exists(cache / "pipeline-cache", ec);
}

std::filesystem::path startLog() {
    const char* home = std::getenv("HOME");
    return home != nullptr ? std::filesystem::path(home) / "Library" / "Logs" / "avgen" / "last-start.log"
                           : std::filesystem::path{};
}

} // namespace

double processAge() {
#if defined(__APPLE__)
    int query[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(::getpid())};
    struct kinfo_proc info = {};
    std::size_t size = sizeof(info);
    struct timeval now = {};
    if (::sysctl(query, 4, &info, &size, nullptr, 0) == 0 && size > 0 && ::gettimeofday(&now, nullptr) == 0) {
        const struct timeval began = info.kp_proc.p_starttime;
        return static_cast<double>(now.tv_sec - began.tv_sec) + static_cast<double>(now.tv_usec - began.tv_usec) * 1e-6;
    }
#endif
    return 0.0;
}

void noteMainReached() { gMainReached = processAge(); }

std::filesystem::path startupDirectory() {
    const auto cache = platform::cacheDirectory();
    return cache.empty() ? cache : cache / "startup";
}

std::string startupKey() {
    const api::VersionInfo& v = api::version();
    return fmt::format("{} {} {} {}", v.engine, v.revision, systemValue("kern.osversion"), systemValue("hw.model"));
}

std::unique_ptr<StartSplash> StartSplash::begin(const startup::StartKind& kind) {
    if (!startup::showsSplash(kind)) {
        return nullptr;
    }
    // Registered with macOS and no more: the splash is the first thing a start does.
    const double asked = processAge();
    if (!platform::Window::startApp()) {
        return nullptr;
    }
    const double registered = processAge();
    std::unique_ptr<StartSplash> self(new StartSplash);
    self->logFile_ = startLog();
    if (!self->logFile_.empty()) {
        log::startFile(self->logFile_);
    }
    self->directory_ = startupDirectory();
    const startup::Marks marks = startup::readMarks(self->directory_, startupKey());
    platform::SplashDesc desc;
    desc.words = startup::splashWords(marks, havePipelineCache());
    desc.version = "Version " + api::version().engine;
    // A prepared start is often done before the splash would appear: counted from the start of the process.
    desc.delay = std::max(0.0, startup::splashDelay(marks) - processAge());
    self->splash_ = platform::Splash::create(desc);
    const double up = processAge();
    if (!platform::Window::startVideo()) {
        return nullptr;
    }
    platform::Window::pumpSystemEvents(); // one turn of the run loop, so that it is drawn before the work starts
    log::info("start: splash up {:.2f} s after the process started, to appear {:.2f} s later (main reached {:.2f}, "
              "splash asked for {:.2f}, registered {:.2f}; screen system up {:.2f})",
              up, desc.delay, gMainReached, asked, registered, processAge());
    const bool cold = !marks.doneHere;
    self->progress_.emplace(cold ? std::span<const startup::CurvePoint>(startup::kColdCurve)
                                 : std::span<const startup::CurvePoint>(startup::kWarmCurve),
                            cold ? startup::kColdSeconds : startup::kWarmSeconds, kPipelines, 0.02, kPipelinesEnd);

    if (!self->directory_.empty()) {
        self->lock_ = startup::Lock::tryAcquire(self->directory_);
        // Held, and saying how far it is: a preparation is running. Held and silent: another Studio is starting, and
        // this one does not wait for it.
        if (!self->lock_ && startup::readShare(self->directory_)) {
            log::info("start: waiting for the preparation that is running");
            const auto until = std::chrono::steady_clock::now() + kWaitForPreparation;
            while (!self->lock_ && std::chrono::steady_clock::now() < until) {
                if (const auto share = startup::readShare(self->directory_)) {
                    const double seconds =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - self->began_).count();
                    self->show(self->progress_->update(seconds, *share));
                }
                platform::Window::pumpSystemEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                self->lock_ = startup::Lock::tryAcquire(self->directory_);
            }
        }
        if (self->lock_) {
            startup::clearShare(self->directory_); // left by a preparation that was stopped
            startup::markStarted(self->directory_);
        }
    }
    return self;
}

StartSplash::~StartSplash() = default;

void StartSplash::show(double fraction) {
    if (splash_) {
        splash_->setProgress(fraction);
    }
}

void StartSplash::pipelines(std::uint64_t started, std::uint64_t landed) {
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began_).count();
    show(progress_->update(seconds, shareOf(started, landed)));
}

void StartSplash::reached(double fraction) {
    progress_->atLeast(fraction);
    show(progress_->value());
}

bool StartSplash::finished() {
    progress_->finish();
    show(progress_->value());
    const double shown = splash_ ? splash_->shownFor() : 0.0;
    if (shown > 0.0 && shown < startup::kSplashLeast) {
        return false;
    }
    if (!marked_) {
        marked_ = true;
        if (lock_ && !directory_.empty()) {
            startup::markDone(directory_, startupKey());
        }
        lock_.reset();
        splash_.reset();
        log::info("start: Studio shown {:.2f} s after the process started", processAge());
        log::stopFile();
    }
    return true;
}

void StartSplash::failed(const std::string& why) {
    splash_.reset();
    lock_.reset();
    log::stopFile();
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Show log"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"},
    };
    const std::string message = "AV Gen could not start. " + startup::failureSentence(why);
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_ERROR;
    box.title = "AV Gen";
    box.message = message.c_str();
    box.numbuttons = 2;
    box.buttons = buttons;
    int pressed = 0;
    if (SDL_ShowMessageBox(&box, &pressed) && pressed == 1 && !logFile_.empty()) {
        SDL_OpenURL(("file://" + logFile_.string()).c_str());
    }
}

int runPrepare(const std::filesystem::path& executable) {
    // Said before anything else: the installer waits for a first line, which is the sign macOS has let this run.
    std::fputs("preparing AV Gen\n", stdout);
    std::fflush(stdout);
    log::init(log::Level::Info);
    const auto directory = startupDirectory();
    if (directory.empty()) {
        return 1;
    }
    auto lock = startup::Lock::tryAcquire(directory);
    if (!lock) {
        log::info("prepare: another AV Gen is preparing or starting");
        return 0;
    }
    const std::string key = startupKey();
    if (startup::readMarks(directory, key).doneHere) {
        log::info("prepare: already done for this version");
        return 0;
    }
#if defined(__APPLE__)
    ::alarm(600); // a stuck compiler must not leave a process behind for ever
#endif
    startup::markStarted(directory);
    startup::writeShare(directory, 0.0);
    const auto fail = [&](const std::string& why) {
        startup::clearShare(directory);
        log::error("prepare: {}", why);
        return 1;
    };
    gpu::setPipelineWaitHook([&](const gpu::PipelineCompileProgress& p) {
        startup::writeShare(directory, shareOf(p.started, p.landed));
    });

    gpu::ContextDesc desc; // the label and the pipeline cache Studio uses (ADR-1811)
    if (const auto cache = platform::cacheDirectory(); !cache.empty()) {
        desc.pipelineCacheDir = cache / "pipeline-cache";
    }
    auto context = gpu::Context::create(desc);
    if (!context) {
        return fail(context.error().message);
    }
    {
        gpu::ShaderLibrary shaders(**context, gpu::ShaderLibrary::defaultSearchDirs(executable));
        rendering::OutputMapper mapper(**context, shaders);
        if (auto r = mapper.init(); !r) {
            return fail(r.error().message);
        }
        if (auto r = mapper.make(); !r) {
            return fail(r.error().message);
        }
        rendering::SceneRenderer renderer(**context, shaders);
        if (auto r = renderer.init(); !r) {
            return fail(r.error().message);
        }
        rendering::CompositionRenderer compositor(**context, shaders);
        if (auto r = compositor.init(); !r) {
            return fail(r.error().message);
        }
        gpu::setPipelineWaitHook({});
    }
    startup::markDone(directory, key);
    startup::clearShare(directory);
    log::info("prepare: done");
    return 0;
}

} // namespace avgen::app
