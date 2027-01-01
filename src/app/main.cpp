#include "ai/gemini_guard.hpp"
#include "ai/gemini_watch.hpp"
#include "ai/read_guard.hpp"
#include "app/e2e/studio_e2e.hpp"
#include "api/attach_endpoint.hpp"
#include "ai/studio_plugin.hpp"
#include "api/describe.hpp"
#include "gpu/shader_library.hpp"
#include "help/database.hpp"
#include "api/engine_host.hpp"
#include "api/jsonrpc_server.hpp"
#include "api/version.hpp"
#include "app/world_director.hpp"
#include "app/application.hpp"
#include "app/updates/going_back.hpp"
#include "app/offline_render.hpp"
#include "app/song_providers.hpp"
#include "app/startup.hpp"
#include "app/pathtrace_cli.hpp"
#include "app/hybrid_cli.hpp"
#include "app/render_supervisor.hpp"
#include "app/reactivity_cli.hpp"
#include "app/route_audit_cli.hpp"
#include "app/project_export_cli.hpp"
#include "app/sonic_trace_cli.hpp"
#include "app/space_validate_cli.hpp"
#include "app/input_meter_cli.hpp"
#include "app/jump_trace_cli.hpp"
#include "audio/audio_input.hpp"
#include "control/midi.hpp"
#include "core/env_overrides.hpp"
#include "core/log.hpp"
#include "core/project_use.hpp"
#include "labs/lab.hpp"
#include "music/providers/apple_music.hpp"
#include "music/providers/beat_this_model.hpp"
#include "ui/session/tool_ids_gen.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <filesystem>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#endif

namespace {

// The executable this process is running, absolute and with symlinks resolved; argv[0] when the OS cannot say.
std::filesystem::path runningExecutable(const char* argv0) {
#if defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        std::error_code ec;
        const std::filesystem::path path = std::filesystem::weakly_canonical(std::filesystem::path(buffer.c_str()), ec);
        return ec ? std::filesystem::path(buffer.c_str()) : path;
    }
#else
    std::error_code ec;
    if (auto path = std::filesystem::read_symlink("/proc/self/exe", ec); !ec) {
        return path;
    }
#endif
    return std::filesystem::path(argv0);
}

// Looks for the shaders, Help, the assistant's plugin, the asset library and the looks exactly where the app does, prints what it
// found as JSON, and fails when one is missing. No window, GPU or settings file.
int runCheckInstall(const std::filesystem::path& executable) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path shaders;
    for (const fs::path& dir : avgen::gpu::ShaderLibrary::defaultSearchDirs(executable)) {
        if (fs::is_directory(dir, ec)) {
            shaders = dir.lexically_normal();
            break;
        }
    }
    avgen::help::HelpDatabase help;
    const avgen::help::HelpLoadReport report =
        help.loadFirstAvailable(avgen::help::HelpDatabase::searchDirs(executable));
    const fs::path plugin = avgen::ai::studioPluginDir(executable);
    fs::path library;
    for (const char* candidate : {"../Resources/assets/manifest.json", "../assets/manifest.json"}) {
        const fs::path path = (executable.parent_path() / candidate).lexically_normal();
        if (fs::is_regular_file(path, ec)) {
            library = path;
            break;
        }
    }
    fs::path looks;
    for (const fs::path& dir : avgen::app::lookSearchDirs(executable)) {
        if (!avgen::app::scanLooks({dir}).empty()) {
            looks = dir.lexically_normal();
            break;
        }
    }
    namespace beats = avgen::music::providers::beat_this;
    const auto model = beats::locateModel(beats::defaultModelRoots(executable.parent_path(), {}));
    const std::string beatModel =
        model && beats::requireShippedModel(*model) ? model->dir.lexically_normal().string() : "";
    const auto helper = avgen::music::providers::apple::locateHelper(executable.parent_path());
    const std::string appleHelper = helper ? helper->string() : "";
    const nlohmann::json found = {{"shaders", shaders.string()},
                                  {"help", report.loadedFrom.string()},
                                  {"helpTopics", report.documents},
                                  {"studioPlugin", plugin.string()},
                                  {"assetLibrary", library.string()},
                                  {"looks", looks.string()},
                                  // Optional: song analysis works without either, so they never fail the check.
                                  {"beatModel", beatModel},
                                  {"appleMusicHelper", appleHelper}};
    std::printf("%s\n", found.dump(2).c_str());
    return !shaders.empty() && report.documents > 0 && !plugin.empty() && !library.empty() && !looks.empty() ? 0 : 1;
}

// Finder starts an app with PATH=/usr/bin:/bin:/usr/sbin:/sbin and in "/". The tools a person installed (claude, its
// node, blender-mcp, ffmpeg) are looked for on PATH, so the usual places go at its end; "/" cannot be written, so
// relative paths start at the home folder. A program run from anywhere else is left as it was.
void prepareBundleEnvironment(const std::filesystem::path& executable) {
    if (executable.string().find(".app/Contents/MacOS/") == std::string::npos) {
        return;
    }
    const char* home = std::getenv("HOME");
    const char* current = std::getenv("PATH");
    std::string path = current != nullptr ? current : "/usr/bin:/bin:/usr/sbin:/sbin";
    path += ":/opt/homebrew/bin:/usr/local/bin";
    if (home != nullptr) {
        path += ":" + std::string(home) + "/.local/bin";
    }
    ::setenv("PATH", path.c_str(), 1);
    std::error_code ec;
    if (home != nullptr && std::filesystem::current_path(ec) == "/") {
        std::filesystem::current_path(home, ec);
    }
}

} // namespace

int main(int argc, char** argv) {
    avgen::app::noteMainReached(); // ADR-3454: first, for the times of a start
    prepareBundleEnvironment(runningExecutable(argv[0]));
    // ADR-3413: Export for Sharing and project.export make their copy in a second process of this program.
    avgen::app::exporting::Exporter::shared().setRunner(avgen::app::exporting::inProcessOf(runningExecutable(argv[0])));
    // ADR-2150: the version and the published contracts need no window, GPU, engine or settings file.
    if (argc > 1 && std::string(argv[1]) == "--version") {
        return avgen::api::runVersionCommand();
    }
    if (argc > 1 && std::string(argv[1]) == "--describe") {
        return avgen::api::runDescribeCommand(argc, argv);
    }
    // What a ready-built app finds beside itself (tools/package_app.sh and the installer).
    if (argc > 1 && std::string(argv[1]) == "--check-install") {
        return runCheckInstall(runningExecutable(argv[0]));
    }
#if defined(__APPLE__)
    // ADR-3416: the `avgen` command that AV Gen 0.3.77 wrote does not know `previous`, and after an update it is still that one.
    if (argc == 2 && std::string(argv[1]) == "previous") {
        const auto script = runningExecutable(argv[0]).parent_path().parent_path() / "Resources" / "install.sh";
        ::execl("/bin/bash", "bash", script.c_str(), "previous", static_cast<char*>(nullptr));
    }
#endif
    // ADR-2261: Studio's generated tool ids, from the same registry (tools/gen_api.sh writes both).
    if (argc > 1 && std::string(argv[1]) == "--describe-ui") {
        return avgen::ui::session::runDescribeUiCommand(argc, argv);
    }
    // ADR-2155: the external interface. Before parseArgs and Application, so neither runs: no window, no
    // settings file, no OSC or MIDI listener. Each builds an api::EngineHost and one api::Session. ADR-2159: the host
    // gets its GPU half here, which creates a device only when the first render job starts.
    // ADR-2162: `avgen mcp` is the same server speaking MCP.
    // ADR-2321: `avgen mcp --attach <socket>` is a relay to a running Studio, not a server: no log, no engine, no
    // device, no files. It takes no other argument (runAttachRelay refuses one).
    if (argc > 2 && std::string(argv[1]) == "mcp" && std::string(argv[2]) == "--attach") {
        return avgen::api::runAttachRelay(argc, argv);
    }
    // ADR-3087: the art agent's read guard, a Claude Code hook: reads one JSON object on stdin, exits 0 or 2. No log, no
    // engine, no settings, no files written.
    if (argc > 1 && std::string(argv[1]) == avgen::ai::kReadGuardCommand) {
        return avgen::ai::runAgentReadGuard(argc, argv);
    }
    // ADR-3400: Gemini's hook. The same: one JSON object on stdin, one on stdout.
    if (argc > 1 && std::string(argv[1]) == avgen::ai::kGeminiGuardCommand) {
        return avgen::ai::runGeminiGuard(argc, argv);
    }
    // ADR-3400: ends Gemini's processes when the Studio that started them is gone.
    if (argc > 1 && std::string(argv[1]) == avgen::ai::kGeminiWatchCommand) {
        return avgen::ai::runGeminiWatch();
    }
    // ADR-3454: the one-time preparation, which the installer starts. Nothing of the person's is read, and it is no
    // start of Studio: before the marks of projects in use and of failed starts.
    if (argc == 2 && std::string(argv[1]) == "--prepare") {
        return avgen::app::runPrepare(runningExecutable(argv[0]));
    }
    // Before anything is read: another copy of Studio that is cleaning a project up sees which ones this one opens (ADR-3385).
    avgen::project_use::announce();
    if (argc > 1 && (std::string(argv[1]) == "serve" || std::string(argv[1]) == "call" || std::string(argv[1]) == "mcp")) {
        avgen::log::init(avgen::log::Level::Info); // stderr; stdout is the protocol
        // ADR-2160: the shaders are found beside the executable (<exe>/shaders), so name the file that is running,
        // not argv[0]: started through PATH, argv[0] is a bare "avgen" with no directory at all.
        avgen::app::GpuBackendOptions gpuOptions;
        gpuOptions.executable = runningExecutable(argv[0]);
        auto gpu = avgen::app::gpuRenderBackendFactory(std::move(gpuOptions));
        const std::string sub = argv[1];
        if (sub == "mcp") {
            return avgen::api::runServeCommand(argc, argv, std::move(gpu), avgen::api::ServeProtocol::Mcp,
                                                  avgen::app::makeSongProviders());
        }
        return sub == "serve" ? avgen::api::runServeCommand(argc, argv, std::move(gpu), avgen::api::ServeProtocol::JsonRpc,
                                                          avgen::app::makeSongProviders())
                              : avgen::api::runCallCommand(argc, argv, std::move(gpu), avgen::app::makeSongProviders());
    }
    // ADR-1051: the spatial validator has its own arguments and needs no window, GPU or engine.
    if (argc > 1 && std::string(argv[1]) == "--validate-space") {
        return avgen::app::runSpaceValidateCommand(argc, argv);
    }
    // ADR-2693: the Studio E2E suite's list and its report merge need no window, GPU or engine.
    if (argc > 1 && std::string(argv[1]) == "--e2e-list") {
        return avgen::app::e2e::runListCommand();
    }
    if (argc > 3 && std::string(argv[1]) == "--e2e-count") {
        return avgen::app::e2e::runCountCommand(argv[2], argv[3]);
    }
    if (argc > 2 && std::string(argv[1]) == "--e2e-merge") {
        return avgen::app::e2e::runMergeCommand(argv[2]);
    }
    // ADR-1053: the jump trace plays a project offline (no window, no GPU) and reports transforms that step.
    if (argc > 1 && std::string(argv[1]) == "--trace-jumps") {
        return avgen::app::runJumpTraceCommand(argc, argv);
    }
    auto options = avgen::app::parseArgs(argc, argv);
    if (!options) {
        std::fprintf(stderr, "%s\n", options.error().message.c_str());
        return 1;
    }
    if (options->showHelp) {
        std::printf("%s", avgen::app::usageText().c_str());
        // ADR-2155: the two sub-commands that run without the application.
        std::printf("\nsub-commands (no window, no GPU, no settings file, no listeners):\n%s\n%s\n%s",
                    avgen::api::serveUsage(), avgen::api::mcpUsage(), avgen::api::callUsage());
        return 0;
    }
    // `--labs` prints the suite and exits, beside the other two enumerations, because it answers
    // the same kind of question: what is there. Each lab's boundary is printed with it -- a list of
    // fourteen names would tell somebody which labs exist and not which one their bug belongs to,
    // and choosing the wrong lab is the expensive mistake, not failing to find the list.
    if (options->listLabs) {
        std::printf("AV Gen Engineering Labs (docs/engineering-labs.md)\n\n");
        for (const avgen::labs::LabDescriptor& lab : avgen::labs::labs()) {
            std::printf("  %-12s %s  [%s]\n", std::string(lab.key).c_str(),
                        std::string(lab.title).c_str(),
                        std::string(avgen::labs::statusName(lab.status)).c_str());
            std::printf("    asks      %s\n", std::string(lab.question).c_str());
            std::printf("    owns      %s\n", std::string(lab.owns).c_str());
            std::printf("    not its   %s\n", std::string(lab.doesNotOwn).c_str());
            std::printf("    decided   %s\n", std::string(lab.decides).c_str());
            if (!lab.fixture.empty()) {
                std::printf("    fixture   %s\n", std::string(lab.fixture).c_str());
            }
            if (!lab.cases.empty()) {
                std::printf("    cases     %s\n", std::string(lab.cases).c_str());
            }
            std::printf("\n");
        }
        return 0;
    }
    if (options->listAudioDevices || options->listMidi) {
        if (options->listAudioDevices) {
            std::printf("audio capture devices:\n");
            for (const auto& d : avgen::audio::listCaptureDevices()) {
                std::string streams;
                for (const std::uint32_t n : d.streamChannels) {
                    streams += (streams.empty() ? "" : "+") + std::to_string(n);
                }
                std::printf("  %s%s\n", d.name.c_str(), d.isDefault ? " (default)" : "");
                std::printf("      id %s", d.id.c_str());
                if (!d.streamChannels.empty()) {
                    std::printf(", %u input channel(s) in %zu stream(s) (%s), %.0f Hz", d.channels(),
                                d.streamChannels.size(), streams.c_str(), d.sampleRate);
                }
                std::printf("\n");
            }
        }
        if (options->listMidi) {
            std::printf("MIDI inputs%s:\n", avgen::control::hasMidiBackend() ? "" : " (no backend on this platform)");
            for (const auto& d : avgen::control::listMidiInputs()) {
                std::printf("  %s%s\n", d.name.c_str(), d.virtualSource ? " (virtual)" : "");
            }
        }
        return 0;
    }
    avgen::log::init(options->logLevel);
    // ADR-2701: a sequence render re-runs itself with --resume after a GPU failure (exit 5).
    if (const auto supervised = avgen::app::superviseSequenceRender(
            {options->render, options->hybrid, options->project, options->renderOutput, options->queue.has_value(),
             options->noSupervise, options->resume},
            argc, argv)) {
        return *supervised;
    }
    if (options->inputMeter) {
        return avgen::app::runInputMeter(*options->inputMeter, options->inputMeterSeconds);
    }
    // ADR-902: the route audit runs before the application exists, so it needs no window and no GPU.
    if (options->auditRoutes) {
        return avgen::app::runRouteAuditCommand(options->project.value_or(std::filesystem::path{}),
                                                *options->auditRoutes,
                                                options->fpsGiven ? options->offlineFps : 0.0);
    }
    // ADR-3413: a copy for sharing, the same way; and the one Studio makes in a process of its own.
    if (options->exportOrder) {
        return avgen::app::runExportOrderCommand(*options->exportOrder);
    }
    if (options->exportProject) {
        return avgen::app::runExportProjectCommand(options->project.value_or(std::filesystem::path{}), *options->exportProject,
                                                   options->exportBoxes);
    }
    // ADR-927: the default reactivity proposal, the same way: no window, no GPU, the file untouched.
    if (options->proposeReactivity) {
        return avgen::app::runProposeReactivityCommand(options->project.value_or(std::filesystem::path{}),
                                                       *options->proposeReactivity,
                                                       options->fpsGiven ? options->offlineFps : 0.0);
    }
    // ADR-1020: the Sonic Garden's signals, the same way.
    if (options->sonicTrace) {
        return avgen::app::runSonicTraceCommand(options->project.value_or(std::filesystem::path{}), *options->sonicTrace,
                                                options->fpsGiven ? options->offlineFps : 0.0, options->traceFinals);
    }
    // ADR-2244: a path trace, the same way -- no window, no GPU, one project load (app/pathtrace_cli.hpp). The flags that
    // only mean something to a running application are refused rather than silently ignored.
    // ADR-2256: the hybrid renderer, the same way: before the Application, with its own device under the GPU lock.
    if (options->hybrid) {
        if (options->pathtrace || options->saveProject || options->saveScene || options->aiScript ||
            !options->aiPrompt.empty() || options->render || options->queue) {
            avgen::log::error("--hybrid runs on its own: it cannot be combined with --pathtrace, --save-project, "
                              "--save-scene, --ai-script, --ai-prompt, --render or --queue");
            return 2;
        }
        return avgen::app::runHybridCommand(*options, runningExecutable(argv[0]));
    }
    if (options->pathtrace) {
        if (options->saveProject || options->saveScene || options->aiScript ||
            !options->aiPrompt.empty() || options->render || options->queue) {
            avgen::log::error("--pathtrace runs on its own: it cannot be combined with --save-project, --save-scene, "
                              "--ai-script, --ai-prompt, --render or --queue");
            return 2;
        }
        return avgen::app::runPathTraceCommand(*options);
    }
    avgen::log::info("{} starting ({} mode)", avgen::api::versionLine(), options->headless ? "headless" : "live");
    // ADR-1803: an exported A/B arm changes the program; say so where every run's log starts.
    if (const std::string env = avgen::core::avgenEnvironmentLine(); !env.empty()) {
        avgen::log::warn("environment overrides: {}", env);
    }

    // ADR-3418: a version that failed to start twice offers the one before it, before anything of the person's is read.
    if (!options->headless && options->frames < 0 && options->uiScript.empty() && !options->captureUi && options->uiAb.empty() &&
        !options->liveProfile.enabled && avgen::app::updates::offerToGoBack(runningExecutable(argv[0]))) {
        return 0;
    }

    // ADR-1392: the application is on the heap so the time its teardown takes can be measured and logged. "Quitting
    // is slow after opening several projects" was a report nothing could put a number on.
    auto app = std::make_unique<avgen::app::Application>();
    // ADR-3454: the splash, for a person opening Studio and for no other kind of run. Declared after the application,
    // so it goes first.
    const auto splash = avgen::app::StartSplash::begin(
        {.headless = options->headless,
         .render = static_cast<bool>(options->render) || options->queue.has_value(),
         .frameCount = options->frames >= 0,
         .scripted = !options->uiScript.empty() || static_cast<bool>(options->captureUi) || !options->uiAb.empty() ||
                     !options->e2eFilter.empty(),
         .measuring = options->liveProfile.enabled,
         .assistant = !options->aiPrompt.empty() || static_cast<bool>(options->aiScript)});
    app->setStartSplash(splash.get());
    if (auto r = app->init(*options, runningExecutable(argv[0])); !r) {
        avgen::log::error("initialisation failed: {}", r.error().message);
        if (splash && !app->quitDuringStart()) {
            splash->failed(r.error().message);
        }
        return 1;
    }
    const int code = app->run();
    const auto shutdownStart = std::chrono::steady_clock::now();
    app.reset();
    avgen::log::info("shutdown: {:.0f} ms to tear the application down",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - shutdownStart).count());
    return code;
}
