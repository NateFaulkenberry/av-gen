#pragma once

// ADR-3454: the window a start shows until Studio can be used: the AV Gen lettering over a row of sound bars that fill
// from the left, "Loading" at the left and the version at the right. A plain AppKit window drawn from exact rectangles,
// so it is there before any graphics work and sharp on every screen. macOS itself runs the fade-in and the glint on the
// leading bar, so they go on while the main thread is busy.

#include <memory>
#include <string>

namespace avgen::platform {

struct SplashDesc {
    std::string words;   // "Loading", or "Finishing installation"
    std::string version; // "Version 0.3.212"
    double delay = 0.0;  // seconds before it appears; destroyed sooner, it is never seen
};

// Whether the pointer goes through an NSWindow (the concealed main window). Nothing without AppKit.
void setClickThrough(void* nsWindow, bool through);

class Splash {
public:
    // Call after the video system is up (Window::startVideo), on the main thread. Null when there is no screen, or on a
    // system without AppKit.
    [[nodiscard]] static std::unique_ptr<Splash> create(const SplashDesc& desc);
    ~Splash(); // takes it off the screen

    Splash(const Splash&) = delete;
    Splash& operator=(const Splash&) = delete;

    void setProgress(double fraction); // 0..1 of the bars
    void setWords(const std::string& words);
    void raise(); // in front of the other windows of this program
    // Seconds it has been on the screen (0 while it is still waiting to appear).
    [[nodiscard]] double shownFor() const;

private:
    struct Impl;
    explicit Splash(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace avgen::platform
