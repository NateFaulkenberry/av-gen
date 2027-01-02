#pragma once

// Settings: what belongs to this Mac and this person, not to a project. Eight pages in a list at the left (a choice at the
// top of a narrow window), each a column of cards, and a box that finds a setting by its name or by another word for it.
//
// Every setting is one row (`Item`) with one drawing, used by its page and by what the search found. Explanations are the
// row's tooltip; the notices about what leaves this Mac keep their words. A change is saved at once: there is no Save.
//
// No sign-in, key or token is ever shown or kept here: Claude Code and Antigravity CLI keep their own.

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "app/settings.hpp"
#include "footage/reader_install.hpp"

namespace avgen::app {
class Engine;
struct AppSettings;
} // namespace avgen::app

namespace avgen::app::claude {
class ClaudeAccounts;
} // namespace avgen::app::claude

namespace avgen::ui {

class SettingsPanel {
public:
    enum class Section : int { General = 0, Assistant, Agents, Folders, LivePicture, ArtPrograms, FilmedTakes, Privacy, Count };

    // Installed by the host.
    // ADR-2298: the Claude accounts (Settings > Assistant); null in a session with no preferences folder.
    app::claude::ClaudeAccounts* claude = nullptr;
    std::function<void(const std::string& url)> openUrl; // the install guide's link
    // ADR-3400: the person's Antigravity CLI (Settings > Assistant); null in a session with no preferences folder. And which
    // assistant is in use: empty while the person has not chosen. `chooseAssistant` says why it could not ("" when it did).
    app::gemini::GeminiAccount* gemini = nullptr;
    std::function<std::optional<ai::AssistantKind>()> assistantInUse;
    std::function<bool()> assistantBusy;
    std::function<std::string(ai::AssistantKind)> chooseAssistant;
    app::AppSettings* settings = nullptr;
    std::function<void(app::AppearanceTheme)> onAppearanceChanged;
    float* canvasRenderScale = nullptr;
    std::string settingsFile; // shown in Privacy so a person can find it
    std::function<void(const std::string& file)> showInFinder;
    std::function<std::string()> liveNow; // "High, 60 fps": what the live picture is at this moment
    std::string version;                  // of this copy of AV Gen
    // Persists the settings file. Called after any change, so there is no Save button to forget.
    std::function<void()> onChanged;
    std::string cleanupPaused; // ADR-3385: why the clean-up cannot work on the open project; empty: it can
    // ADR-2276: manual-only mode. (ADR-2660: there is no projects folder setting; New Project asks where.)
    std::function<void(bool)> onManualOnlyChanged;
    // ADR-3417: one line on where updates stand, whether this copy can update itself, and the two controls.
    std::function<std::string()> updateStatus;
    std::function<bool()> updatesPossible;
    std::function<void(bool)> onAutomaticUpdates;
    std::function<void()> onCheckForUpdates;
    // ADR-2451, ADR-3091: the art agent's applications, read each frame Art programs shows: each one's name, whether
    // it is there, whether it can run, and why not.
    struct ArtAppNote {
        std::string app; // "blender", "designer"
        std::string title;
        bool installed = false;
        bool available = false;
        std::string reason;
    };
    std::function<std::vector<ArtAppNote>()> artAppNotes;
    // Settings > Art programs > Material library: how many materials the folder holds, or -1 when it is not a folder.
    std::function<int(const std::string&)> materialLibraryCount;
    // ADR-3085: Settings > Folders and files. The OS folder picker (the chosen path, or "" when cancelled), and why
    // an entry ("~/..." or absolute) may not be read ("" when it may), checked as each launch checks it.
    std::function<void(std::function<void(std::string)>)> pickFolder;
    std::function<std::string(const std::string&)> readableFolderProblem;

    void draw(app::Engine& engine);
    // Once a frame, shown or not: an installation that has finished is taken into use.
    void poll();
    // Opens the panel on a page. Create's "Open Settings" button and the account menu call this.
    void show(Section section);

private:
    // Every setting. `kEntries` (settings_panel.cpp) says where each one is, its words and how it is drawn.
    enum class Item : int {
        Theme, TimelineTracks, SaveAutomatically, SaveEvery, UpdateAutomatically, Installed,
        UseAgents, RunsOn, Accounts, ClaudeVersion, ClaudePath, GoogleAccount, AntigravityVersion, AntigravityPath,
        Orchestrator, EngineAgent, ArtAgent, Reviewer, AgentsAtOnce,
        Folders, Videos, CleanUp, Keep,
        Quality, Target, LowestSize, SmoothEdges, ProjectionLogo, PictureSize, PauseWhileRendering,
        Blender, BlenderConnection, Designer, Painter, MaterialLibrary, MaterialCount,
        FilmReader, FilmNeeds, FilmFolder, FilmLicences, FilmAgreed,
        ToAnthropic, Abilities, ToGoogle, SettingsFile, ClaudeSignIns, GoogleSignIn,
        Count
    };
    struct Entry {
        Item item;
        Section page;
        const char* name;
        const char* found; // its name away from its card (null: the same)
        const char* words; // other words people look for it by
        const char* tip;   // null: none
        void (SettingsPanel::*draw)();
        bool (SettingsPanel::*there)() const; // null: always
    };
    static const std::array<Entry, static_cast<std::size_t>(Item::Count)> kEntries;

    void drawList();
    void drawTop(); // the narrow window's choice of pages
    void drawFound();
    void row(Item item);                   // the setting on its page
    void rowAs(const Entry& e, const char* name, bool marked);
    [[nodiscard]] bool matches(const Entry& e) const;
    void open(Section page, const char* card); // from what the search found

    void drawGeneral();
    void drawAssistant();
    void drawAgents();
    void drawFolders();
    void drawLivePicture();
    void drawArtPrograms();
    void drawFilmedTakes();
    void drawPrivacy();

    // The controls, each after its row's name.
    void theme();
    void timelineTracks();
    void saveAutomatically();
    void saveEvery();
    void updateAutomatically();
    void installed();
    void useAgents();
    void runsOn();
    void accountsShort();
    void claudeVersion();
    void claudePath();
    void googleAccount();
    void antigravityVersion();
    void antigravityPath();
    template <int I> void agentChoice();
    void agentsAtOnce();
    void foldersShort();
    void videos();
    void cleanUp();
    void keep();
    void quality();
    void target();
    void lowestSize();
    void smoothEdges();
    void projectionLogo();
    void pictureSize();
    void pauseWhileRendering();
    void blender();
    void blenderConnection();
    void designer();
    void painter();
    void materialLibrary();
    void materialCount();
    void filmReader();
    void filmNeeds();
    void filmFolder();
    void filmLicences();
    void filmAgreed();
    void toAnthropicShort();
    void abilitiesShort();
    void toGoogleShort();
    void settingsFileRow();
    void claudeSignIns();
    void googleSignIn();

    void accountsCard();
    void accountRow(const app::claude::AccountRecord& account, bool first);
    void claudeCodeCard();
    void googleCards();
    void folderList();
    void addFolder();
    void seedArtPaths();
    void artPath(const char* id, std::string& shown, const char* app);
    void saveArtPaths();
    void filmButtons();
    void noticeCards();

    // One of the four agents of the assistant in use.
    struct AgentRow {
        const char* name = "";
        bool* on = nullptr; // null: always on
        std::string* model = nullptr;
        std::string* effort = nullptr;
    };
    [[nodiscard]] AgentRow agent(int i) const;
    void agentCombos(const AgentRow& a, float modelWidth, float effortWidth, bool table);

    [[nodiscard]] bool hasSettings() const { return settings != nullptr; }
    [[nodiscard]] bool hasUpdates() const { return settings != nullptr && updateStatus != nullptr; }
    [[nodiscard]] bool hasPicture() const { return canvasRenderScale != nullptr; }
    [[nodiscard]] bool geminiInUse() const;
    [[nodiscard]] bool claudeShown() const; // its accounts and Claude Code; while nobody has chosen, both are
    [[nodiscard]] bool geminiShown() const;
    void changed();

    Section section_ = Section::General;
    std::array<char, 96> find_{};
    bool findOpen_ = false;  // in a narrow window: the box is in the place of the pages
    bool findFocus_ = false;
    bool narrow_ = false;
    bool toTop_ = false;
    const char* openCard_ = nullptr; // to open when its page is drawn

    // Settings > Assistant's own entry state.
    std::string claudeAddLabel_;
    std::string foldersError_; // ADR-3085: why the last picked folder was not added
    std::string assistantError_;
    std::string geminiPath_;
    std::string geminiError_;
    bool geminiSeeded_ = false;
    std::string claudePath_;
    bool claudePathSeeded_ = false;
    std::string blenderPath_, blenderMcpPath_, designerPath_, painterPath_, materialLibraryPath_; // Art programs' fields
    bool artPathsSeeded_ = false;
    std::vector<ArtAppNote> artApps_;
    int artAppsFrame_ = -1;
    std::string artError_;
    footage::ReaderInstaller filmInstaller_; // ADR-3296
    std::string filmFolder_;
    bool filmSeeded_ = false;
    bool filmAgreed_ = false;    // ticked in this window; the setting is written when a folder is taken into use
    bool filmTaken_ = true;      // the installer's last result was acted on
    double filmCheckedAt_ = -100.0;
    bool filmReady_ = false;
    std::string filmProblem_;
    void checkFilm();
    std::string libraryNote_;
    std::string libraryNoteFor_;
    double libraryNoteAt_ = -100.0;
    bool libraryNoteFound_ = true;
    std::string claudeRenameId_;
    std::string claudeRenameLabel_;
    std::string claudeRemoveId_;
    std::string claudeError_;
    bool claudeChecked_ = false;
    // What a row of the accounts asked for, done after the list is drawn: each of these can change it.
    struct AccountAsk {
        std::string choose, signIn, cancel, signOut, remove;
        bool force = false;
    } ask_;
};

} // namespace avgen::ui
