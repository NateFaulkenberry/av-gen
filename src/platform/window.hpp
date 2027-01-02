#pragma once

// SDL3 window (ADR-002). The only file that includes SDL outside the ImGui glue. Exposes the
// CAMetalLayer for WebGPU surface creation and a minimal event summary for the application.
// Since milestone 1.2 several windows may be alive at once (projection outputs): the process-wide
// SDL queue is pumped once per frame by Window::pumpEvents, which routes each window event to the
// Window it belongs to; pollEvents keeps the single-window contract for the primary window.

#include "core/error.hpp"
#include "platform/present_times.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
union SDL_Event;

namespace avgen::platform {

// Per-user writable directory for avgen settings (SDL_GetPrefPath); empty when unavailable. ADR-2260: the folder
// `AVGEN_PREFS_DIR` names instead, when it is set (platform/preferences_path.hpp).
[[nodiscard]] std::filesystem::path preferencesDirectory();
// ADR-1811: per-user directory for caches that may be deleted at any time (~/Library/Caches/avgen on macOS, else
// <preferences>/cache); empty when unavailable.
[[nodiscard]] std::filesystem::path cacheDirectory();

struct WindowDesc {
    std::string title = "avgen";
    std::uint32_t width = 1440;  // logical points
    std::uint32_t height = 900;
    bool resizable = true;
    bool highDpi = true;
    int displayIndex = -1;       // index into Window::displays(); -1 = the default display
    bool fullscreen = false;     // borderless desktop fullscreen on that display
    // Open zoomed to the display's work area (ADR-076). Asked for at creation rather than by
    // zooming afterwards, because a window that appears at one size and jumps to another has
    // already configured its surface at the first size and has to do it twice.
    bool maximised = false;
    bool borderless = false;
    // ADR-3454: there but not to be seen and letting clicks through, until reveal(): a start draws its first frames in
    // it while the splash is up. Not hidden, so it has its real size and gets drawables.
    bool concealed = false;
    std::optional<int> x;        // position in points (global desktop space); unset = centred on the display
    std::optional<int> y;
    bool alwaysOnTop = false;
    // ADR-2293: the smallest the person may make it, in points (0: no minimum). Studio's main window is 1280 x 720:
    // below that the canvas cannot keep 720 pt beside the two side regions.
    std::uint32_t minWidth = 0;
    std::uint32_t minHeight = 0;
};

struct DisplayInfo {
    int index = 0;               // position in Window::displays(); stable while the display set is unchanged
    std::string name;
    int x = 0;                   // bounds in points, global desktop space
    int y = 0;
    int width = 0;
    int height = 0;
    float refreshRate = 0.0f;    // Hz; 0 when unknown
    float scale = 1.0f;          // content scale (points -> pixels)
    bool primary = false;
};

struct FrameEvents {
    bool quit = false;           // SDL_EVENT_QUIT (application-wide) or this window's close request
    bool resized = false;
    bool closeRequested = false; // this window's close button / Cmd-W
    bool focusChanged = false;
    bool escape = false;         // Esc pressed while this window had the keyboard (ADR-1026: ends a projection)
    std::vector<std::string> droppedFiles;
};

class Window {
public:
    static Result<std::unique_ptr<Window>> create(const WindowDesc& desc);
    ~Window();
    // ADR-3454: the least a splash needs: the program registered with macOS as SDL does it (its application object,
    // menus and delegate), without the rest of the video system, which takes up to seconds at a first start.
    static bool startApp();
    // ... and then the video system, before any window. It stays up until the program ends.
    static bool startVideo();
    // Shows a window that was made `concealed`.
    void reveal();
    // Takes the window off the screen; it is still there until destroyed.
    void hide();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    // Pumps the whole SDL queue: `sink` receives every raw event (for the UI layer) before the
    // event is routed to the window it belongs to (resize, close, focus, drops; quit goes to
    // every window). Call once per frame, then read each window with takeEvents().
    static void pumpEvents(const std::function<void(const SDL_Event&)>& sink);
    // Services the system's event loop without draining SDL's queue (the events wait for the next pumpEvents): what
    // a long wait on the main thread calls so macOS does not mark the app as not responding (ADR-1562).
    static void pumpSystemEvents();
    // Returns and clears the events routed to this window since the last call.
    FrameEvents takeEvents();
    // pumpEvents + takeEvents for this window (the primary window's per-frame call).
    FrameEvents pollEvents(const std::function<void(const SDL_Event&)>& sink);

    [[nodiscard]] std::uint32_t pixelWidth() const { return pixelWidth_; }
    [[nodiscard]] std::uint32_t pixelHeight() const { return pixelHeight_; }
    [[nodiscard]] float pixelScale() const { return pixelScale_; } // pixels per logical point
    [[nodiscard]] bool minimised() const { return pixelWidth_ == 0 || pixelHeight_ == 0; }
    [[nodiscard]] bool wantsClose() const { return wantsClose_; }
    [[nodiscard]] bool focused() const { return focused_; }
    [[nodiscard]] bool fullscreen() const;
    // Nothing of the window can be seen: other windows are over all of it, it is minimised or hidden, or the display is
    // off. The system then shows none of its pictures and slows it down.
    [[nodiscard]] bool covered() const;
    // In front of the other windows, other programs' too.
    void bringToFront();
    [[nodiscard]] std::uint32_t id() const { return id_; } // SDL_WindowID
    // Index of the display the window is on (into displays()), -1 when unknown.
    [[nodiscard]] int displayIndex() const;

    [[nodiscard]] void* metalLayer() const { return metalLayer_; } // CAMetalLayer*
    [[nodiscard]] SDL_Window* handle() const { return window_; }
    // When this window's pictures went up on the display (ADR-3364); null where the system does not say.
    [[nodiscard]] PresentTimes* presentTimes() const { return presentTimes_.get(); }

    void setTitle(const std::string& title);
    // Borderless desktop fullscreen (SDL's fullscreen with no exclusive mode). A display index
    // >= 0 moves the window there first.
    void setFullscreen(bool on, int displayIndex = -1);
    // Centres the window on the given display (also while fullscreen: it re-targets that display).
    void moveToDisplay(int displayIndex);
    void setAlwaysOnTop(bool on);
    void setBorderless(bool on);

    // Connected displays in SDL order. Empty when no video subsystem is available (headless CI).
    static std::vector<DisplayInfo> displays();
    // Windows currently alive in this process.
    static std::size_t liveCount();

    enum class DialogKind { Audio, Scene, Environment, Shader, Picture, Any };
    // Opens a native file-open dialog asynchronously; `onChosen` runs on the main thread from
    // pollEvents() with the selected path (empty string on cancel).
    void openFileDialog(DialogKind kind, std::function<void(std::string)> onChosen);
    // The same for any number of files of any kind; `onChosen` gets every path chosen (empty on cancel).
    // `kind` picks the file types the dialog offers first (All files stays available).
    void openFilesDialog(std::function<void(std::vector<std::string>)> onChosen, DialogKind kind = DialogKind::Any);

    // What a save dialog is saving, which decides the extension the platform offers and appends.
    //
    // It is not cosmetic. macOS adds the filter's extension to whatever name is typed, so a render
    // output chosen through the project filter came back as "my-take.json" -- and the render
    // settings then read that extension, saw no video in it, and switched the output back to a PNG
    // sequence in front of the person who had just chosen Video.
    // Exr (ADR-366): the path tracer writes scene-linear EXR and nothing else, so its save
    // dialog must not offer a container that would produce a file of the wrong kind.
    // Scene is separate from Project because the dialog's filter is the only thing that tells a
    // person which of the two they are writing: both are `.json`, and "Save Scene As..." used
    // the Project filter, so it opened a dialog labelled "avgen project" and wrote a scene.
    enum class SaveKind { Project, Scene, Video, Exr };
    // Native save dialog. Same delivery contract as openFileDialog.
    void saveFileDialog(SaveKind kind, std::function<void(std::string)> onChosen);
    // Native folder picker, for the outputs that are a directory rather than a file -- an image
    // sequence writes many files into one place, so asking for a file name is asking the wrong
    // question.
    // `startIn`: the folder the chooser opens in ("" = the system's choice).
    void chooseFolderDialog(std::function<void(std::string)> onChosen, const std::string& startIn = {});

    // ADR-2692: the Studio E2E suite answers the native dialogs itself (a scripted run cannot click in an OS sheet).
    // Set, every open/save/folder dialog is answered by it instead of the OS: the path it returns (empty = Cancel) is
    // delivered through the same queue and on the same later frame as a person's choice. `what` is "open", "save" or
    // "folder". Unset in a person's Studio.
    std::function<std::string(const char* what)> scriptedDialog;

private:
    // Delivers a scripted answer through the dialog callback, as SDL would.
    void answerScripted(const char* what);
    Window() = default;
    void updateSize();
    void handleEvent(const SDL_Event& event);

    SDL_Window* window_ = nullptr;
    void* metalView_ = nullptr;  // SDL_MetalView
    void* metalLayer_ = nullptr;
    std::unique_ptr<PresentTimes> presentTimes_;
    std::uint32_t id_ = 0;
    std::uint32_t pixelWidth_ = 0;
    std::uint32_t pixelHeight_ = 0;
    float pixelScale_ = 1.0f;
    bool wantsClose_ = false;
    bool focused_ = false;
    FrameEvents pending_;
    std::function<void(std::string)> pendingDialog_;
    std::function<void(std::vector<std::string>)> pendingFilesDialog_;
};

} // namespace avgen::platform
