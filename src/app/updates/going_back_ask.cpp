// The question at the start (going_back.hpp). It needs SDL, so it is apart from the rest, which the tests compile.
#include "app/updates/going_back.hpp"
#include "app/updates/updates.hpp"

#include "api/version.hpp"
#include "core/log.hpp"
#include "ui/shell/whats_new.hpp"

#include <SDL3/SDL.h>

#include <array>

#ifdef __APPLE__
#include <spawn.h>
extern char** environ;
#endif

namespace avgen::app::updates {

bool offerToGoBack(const std::filesystem::path& executable) {
#ifdef __APPLE__
    const std::string app = appFolderOf(executable.string());
    const std::filesystem::path kept = keptFolder();
    const std::string& version = api::version().engine;
    if (!readyBuilt() || app.empty() || kept.empty()) {
        return false;
    }
    if (noteStart(kept, version) < kFailedStarts) {
        return false;
    }
    const std::string before = versionOfApp(kept / "previous" / "AV Gen.app");
    if (before.empty() || ui::shell::compareVersions(before, version) != -1) {
        return false;
    }
    const std::string title = "AV Gen " + version + " did not start";
    const std::string text = "It stopped twice while starting. You can go back to " + before + ", which is still on this Mac. Your projects are not "
                             "changed.\n\n" + version + " is then not installed again; the next version is.";
    const std::string back = "Go Back to " + before;
    const std::array<SDL_MessageBoxButtonData, 2> buttons{{{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, back.c_str()},
                                                          {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Try Again"}}};
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_WARNING;
    box.title = title.c_str();
    box.message = text.c_str();
    box.numbuttons = static_cast<int>(buttons.size());
    box.buttons = buttons.data();
    int chosen = 0;
    if (!SDL_ShowMessageBox(&box, &chosen) || chosen != 1) {
        return false;
    }
    if (auto r = goBack(app, kept, version); !r) {
        log::error("going back to {} failed: {}", before, r.error().message);
        (void)SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Going back did not work",
                                       "Open Terminal and type: avgen previous", nullptr);
        return false;
    }
    log::info("went back from {} to {}", version, before);
    // A new instance: this one is still there for a moment. No project is given to it.
    std::array<char*, 4> args{const_cast<char*>("/usr/bin/open"), const_cast<char*>("-n"), const_cast<char*>(app.c_str()), nullptr};
    pid_t pid = 0;
    (void)::posix_spawn(&pid, args[0], nullptr, nullptr, args.data(), environ);
    return true;
#else
    (void)executable;
    return false;
#endif
}

} // namespace avgen::app::updates
