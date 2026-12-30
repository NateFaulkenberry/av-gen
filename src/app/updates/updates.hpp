#pragma once

// Updates in the background (ADR-3417): when to look, what to refuse, what to say, and when a prepared update has to go.
// This part knows no Sparkle and no windows, and takes the time as a number. What puts an update in place is behind `Installer`
// (sparkle_installer.mm, only in the ready-built app).
//
// A prepared update installs as soon as AV Gen ends, however it ends. So during a show, and while another copy of AV Gen is open,
// none may be prepared: after a crash on stage the same version comes back.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace avgen::app::updates {

// Whether this copy can update itself, found once at the start.
enum class Place : std::uint8_t {
    Ready,
    BuiltHere,  // from source, or without Sparkle: `avgen update` updates it
    NotSetUp,   // no public update key in the app
    Move,       // run from a disk image, or moved aside by macOS: it has to be in Applications
    NotAllowed, // this account may not replace the app
};

struct Found {
    std::string version;
    std::string news; // whats-new.json, as text
    std::uint64_t bytes = 0;
};

enum class Trouble : std::uint8_t { Unreachable, NotGenuine, Other };

// Puts an update in place. Every call returns at once; answers come through `events`, on the main thread.
class Installer {
public:
    struct Events {
        // A newer version is out. False leaves it; true downloads, checks and prepares it.
        std::function<bool(const Found&)> found;
        std::function<void()> none;
        std::function<void(const Found&)> ready;     // prepared, and proved to be ours
        std::function<void(Trouble, std::string)> failed; // over; nothing is prepared
        std::function<void()> quitNow;               // after restart(): it now waits for AV Gen to end
    };
    virtual ~Installer() = default;
    Events events;
    virtual void check() = 0;
    virtual void drop() = 0;    // whatever is on its way or prepared
    virtual void restart() = 0; // install the prepared one and open AV Gen again
    // Is something still there that would install when AV Gen ends? Asked after drop().
    [[nodiscard]] virtual bool armed() const = 0;
    virtual void disarm() = 0;  // by force, when drop() did not do it
};

struct Notice {
    std::string title;
    std::string body;
    std::string command;       // offered as a button (a command id), or empty
    std::string secondCommand; // a second one, or empty
    bool asked = false;        // the answer to something the person just did
};

// What the person's settings file keeps (Settings > General > Updates).
struct Memory {
    bool automatic = true;
    std::int64_t lastCheck = 0; // seconds since 1970; 0 = never
    std::string noticed;        // the version last announced
    std::string reopen;         // the project to open after Restart to Update
    std::string reopenFor;      // ... by this version only: one that was gone back to opens nothing by itself
};

// The world, each time it is asked.
struct World {
    double now = 0.0; // seconds since 1970
    std::string heldBack;   // the version this person went back from (going_back.hpp), or empty
    bool live = false;      // a show
    bool rendering = false;
    bool assistant = false; // it is working on something
    bool othersOpen = false; // another program from this app's folder is running
    std::uint64_t freeBytes = 0;
};

class Updates {
public:
    enum class State : std::uint8_t { Idle, Checking, Ready, Restarting };
    static constexpr double kFirstCheckAfter = 15.0;       // seconds after the start
    static constexpr double kBetweenChecks = 24 * 3600.0;
    static constexpr double kAfterTrouble = 3600.0;
    static constexpr double kQuietAfterBusy = 300.0;       // after a show, a render or another copy
    static constexpr double kRestartPatience = 20.0;
    static constexpr double kDisarmAfter = 1.0;
    static constexpr std::uint64_t kRoom = 1'000'000'000;

    // An update is ready: the app that runs now is about to be replaced (going_back.hpp keeps it).
    std::function<void()> beforeReplacing;

    // `installer` may be null (then `place` is not Ready). `memory` outlives this; `remember` writes it.
    Updates(std::string version, Place place, std::unique_ptr<Installer> installer, Memory& memory, std::function<World()> world,
            std::function<void(const Notice&)> tell, std::function<void()> remember, std::function<void()> quit);

    void tick();       // about once a second
    void showBegins(); // before a show: nothing may be prepared
    void checkNow();   // Help > Check for Updates..., Settings > Check now
    void fetch();      // "Download" in the notice, with automatic updates off
    void setAutomatic(bool on);
    // Asked before the unsaved-changes question. False, and a notice, when a render or the assistant is at work.
    bool mayRestart();
    // Restart to Update, once the person has answered the unsaved-changes question. False, and a notice, when it cannot be.
    bool restart(const std::string& project);
    // AV Gen is about to end. After this, true means that the prepared version installs.
    bool quitting();

    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] Place place() const { return place_; }
    [[nodiscard]] const Found& ready() const { return ready_; } // of the prepared version, or empty
    [[nodiscard]] bool offers() const { return !offered_.empty() && state_ == State::Idle; } // "Download" has something to fetch
    [[nodiscard]] std::string status() const;                   // one line for Settings

private:
    void start(bool asked);
    void drop();
    void say(Notice n) { say_(n); }
    bool found(const Found& f);
    void prepared(const Found& f);
    void failed(Trouble t, const std::string& why);

    std::string version_;
    Place place_;
    std::unique_ptr<Installer> installer_;
    Memory& memory_;
    std::function<World()> world_;
    std::function<void(const Notice&)> say_;
    std::function<void()> remember_;
    std::function<void()> quit_;

    State state_ = State::Idle;
    bool asked_ = false;       // the person is waiting for this check's answer
    std::string wanted_;       // the version "Download" was pressed for
    std::string offered_;      // found, and waiting for "Download"
    Found ready_;
    double started_ = -1.0;    // the first tick
    double busyUntil_ = 0.0;   // when the quiet time after a show ends
    double retryAt_ = 0.0;     // after trouble
    bool again_ = false;       // dropped for a reason that passes: no need to wait a day
    double droppedAt_ = -1.0;
    double restartAt_ = 0.0;
};

// What Sparkle's part and the app ask about this Mac (place.cpp).
[[nodiscard]] Place findPlace(const std::string& version, const std::string& appFolder, bool haveInstaller, const std::string& publicKey);
// Is a program from this app's folder running besides this one and the ones it started?
[[nodiscard]] bool otherCopiesRun(const std::string& appFolder);
// The app folder of this program ("/Applications/AV Gen.app"), or empty when it is not in one.
[[nodiscard]] std::string appFolderOf(const std::string& executable);

// Null without Sparkle.
[[nodiscard]] std::unique_ptr<Installer> makeInstaller(const std::string& appFolder);
[[nodiscard]] std::string publicUpdateKey(); // from Info.plist, or empty
// Whether this is the ready-built app. An app somebody made of their own build (tools/self_built_app.sh) is not.
[[nodiscard]] bool readyBuilt();

} // namespace avgen::app::updates
