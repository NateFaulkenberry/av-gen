#pragma once

// Application settings (ADR-094, spec §7).
//
// AV Gen had no application-level settings before this: everything was per-subsystem and travelled
// with a project or a panel. §7 asks for a global Settings with an AI/Providers section, and this
// is the smallest thing that makes that possible while staying general rather than AI-shaped.
//
// It is a registry panel rather than a modal, because that is this editor's convention (ADR-076):
// panels dock, remember their place, and can be left open beside the work. A modal would be the
// only window in the application that behaves differently.
//
// ## What is here, and what is deliberately not
//
// The sections carry the settings that genuinely belong to the *installation* rather than to a
// project: how much of the canvas the world is rendered at, and the AI providers. Audio and Input
// are not sections yet, because their settings today are per-subsystem structs that live in the
// Control and Modulation panels and belong to the project -- inventing empty sections to match a
// list would be padding, and moving those settings is the editor pass's territory, not this one's.
//
// ## The credential rule, enforced in the UI too
//
// A key is entered into a masked field, stored in the system keystore, and the buffer is cleared.
// It is never read back for display -- §7 is explicit that a saved secret is never exposed -- so
// the field is always empty when you open it and the row says only *whether* a credential exists
// and *where it came from*.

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
    enum class Section : int { General = 0, Rendering, Claude, Gemini, FilmedTakes, Advanced, Count };

    // Installed by the host.
    // ADR-2298: the Claude accounts (Settings > Claude); null in a session with no preferences folder.
    app::claude::ClaudeAccounts* claude = nullptr;
    std::function<void(const std::string& url)> openUrl; // the install guide's link
    // ADR-3400: the person's Antigravity CLI (Settings > Gemini); null in a session with no preferences folder. And which
    // assistant is in use: empty while the person has not chosen. `chooseAssistant` says why it could not ("" when it did).
    app::gemini::GeminiAccount* gemini = nullptr;
    std::function<std::optional<ai::AssistantKind>()> assistantInUse;
    std::function<bool()> assistantBusy;
    std::function<std::string(ai::AssistantKind)> chooseAssistant;
    app::AppSettings* settings = nullptr;
    std::function<void(app::AppearanceTheme)> onAppearanceChanged;
    float* canvasRenderScale = nullptr;
    std::string settingsFile; // shown in Advanced so a person can find it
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
    // ADR-2451, ADR-3091: the art agent's applications, read each frame the Agents section shows: each one's name, whether
    // it can run, and why not. An optional application that is not installed is left out.
    struct ArtAppNote {
        std::string title;
        bool available = false;
        std::string reason;
    };
    std::function<std::vector<ArtAppNote>()> artAppNotes;
    // Settings > Claude > Agents > Material library: how many materials the folder holds, or -1 when it is not a folder.
    std::function<int(const std::string&)> materialLibraryCount;
    // ADR-3085: Settings > Claude > Readable folders. The OS folder picker (the chosen path, or "" when cancelled), and why
    // an entry ("~/..." or absolute) may not be read ("" when it may), checked as each launch checks it.
    std::function<void(std::function<void(std::string)>)> pickFolder;
    std::function<std::string(const std::string&)> readableFolderProblem;

    void draw(app::Engine& engine);
    // Once a frame, shown or not: an installation that has finished is taken into use.
    void poll();
    // Opens the panel on a section. Create's "Open Settings" button and the account menu call this.
    void show(Section section) { section_ = section; }
    // `--capture-ui-open settings:claude-agents`: Settings > Claude, scrolled to its Agents section (once).
    bool scrollToAgents = false;

private:
    void drawGeneral();
    void drawRendering();
    void drawClaude();
    void drawAssistantChoice(); // ADR-3400: first in Settings > Claude and in Settings > Gemini
    void drawGemini();
    void drawArtApps(bool artAgentOn); // the art agent's applications, whichever assistant runs it
    void drawClaudeAgents(); // ADR-2451: Settings > Claude > Agents
    void drawFilmReader();   // ADR-3296: Settings > Filmed takes
    void drawClaudeFolders(); // ADR-3085: Settings > Claude > Readable folders
    void drawClaudeNotice();  // ADR-3424
    void drawAdvanced();

    Section section_ = Section::General;
    // Settings > Claude's own entry state.
    std::string claudeAddLabel_;
    std::string foldersError_; // ADR-3085: why the last picked folder was not added
    std::string assistantError_;
    std::string geminiPath_;
    std::string geminiError_;
    bool geminiSeeded_ = false;
    std::string claudePath_;
    bool claudePathSeeded_ = false;
    std::string blenderPath_, blenderMcpPath_, designerPath_, painterPath_, materialLibraryPath_; // the Agents section's path fields
    footage::ReaderInstaller filmInstaller_; // ADR-3296
    std::string filmFolder_;
    bool filmSeeded_ = false;
    bool filmAgreed_ = false;    // ticked in this window; the setting is written when a folder is taken into use
    bool filmTaken_ = true;      // the installer's last result was acted on
    double filmCheckedAt_ = -100.0;
    bool filmReady_ = false;
    std::string filmProblem_;
    std::string libraryNote_;
    std::string libraryNoteFor_;
    double libraryNoteAt_ = -100.0;
    bool libraryNoteFound_ = true;
    bool blenderPathsSeeded_ = false;
    std::string agentsError_;
    std::string claudeRenameId_;
    std::string claudeRenameLabel_;
    std::string claudeRemoveId_;
    std::string claudeError_;
    bool claudeChecked_ = false;
    std::string status_;
};

} // namespace avgen::ui
