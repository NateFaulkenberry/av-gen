#include "app/gemini_account.hpp"

#include "ai/gemini_roles.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <fstream>

#include <unistd.h>

namespace avgen::app::gemini {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

bool executableFile(const fs::path& file) {
    std::error_code ec;
    return file.is_absolute() && fs::is_regular_file(file, ec) && ::access(file.c_str(), X_OK) == 0;
}

json choiceJson(const claude::AgentChoice& c) { return {{"enabled", c.enabled}, {"model", c.model}, {"effort", c.effort}}; }

std::string textOr(const json& doc, const char* key, const std::string& other) {
    const auto it = doc.find(key);
    return it != doc.end() && it->is_string() ? it->get<std::string>() : other;
}

bool flagOr(const json& doc, const char* key, bool other) {
    const auto it = doc.find(key);
    return it != doc.end() && it->is_boolean() ? it->get<bool>() : other;
}

void readChoice(const json& agents, const char* key, claude::AgentChoice& c) {
    const auto it = agents.find(key);
    if (it == agents.end() || !it->is_object()) {
        return;
    }
    c.enabled = flagOr(*it, "enabled", c.enabled);
    if (const std::string m = textOr(*it, "model", ""); ai::knownGeminiModel(m)) {
        c.model = m;
    }
    if (const std::string e = textOr(*it, "effort", ""); ai::knownGeminiEffort(e)) {
        c.effort = e;
    }
}

// For /bin/sh, between single quotes.
std::string quoted(const std::string& text) {
    std::string out = "'";
    for (const char c : text) {
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    }
    return out + "'";
}

} // namespace

json GeminiSettings::toJson() const {
    return {{"executable", executable},
            {"model", model},
            {"effort", effort},
            {"agents", {{"engine", choiceJson(engine)}, {"art", choiceJson(art)}, {"reviewer", choiceJson(reviewer)}, {"atOnce", atOnce}}}};
}

GeminiSettings GeminiSettings::fromJson(const json& doc) {
    GeminiSettings out;
    if (!doc.is_object()) {
        return out;
    }
    if (const std::string path = textOr(doc, "executable", ""); path.starts_with('/')) {
        out.executable = path;
    }
    if (const std::string m = textOr(doc, "model", ""); ai::knownGeminiModel(m)) {
        out.model = m;
    }
    if (const std::string e = textOr(doc, "effort", ""); ai::knownGeminiEffort(e)) {
        out.effort = e;
    }
    if (const auto a = doc.find("agents"); a != doc.end() && a->is_object()) {
        readChoice(*a, "engine", out.engine);
        readChoice(*a, "art", out.art);
        readChoice(*a, "reviewer", out.reviewer);
        if (const auto n = a->find("atOnce"); n != a->end() && n->is_number_integer()) {
            out.atOnce = std::clamp(n->get<int>(), claude::kAgentsAtOnceMin, claude::kAgentsAtOnceMax);
        }
    }
    return out;
}

std::string installerAnswer(const fs::path& home) {
    std::ifstream in(home / ".avgen-install" / "answers" / "assistant");
    std::string word;
    if (home.empty() || !(in >> word)) {
        return {};
    }
    return word == "claude" || word == "gemini" || word == "both" || word == "none" ? word : std::string{};
}

std::optional<ai::AssistantKind> firstAssistant(std::string_view installer, bool claudeAccounts, bool agyFound) {
    if (installer == "both") {
        return std::nullopt;
    }
    if (installer == "gemini") {
        return claudeAccounts ? std::nullopt : std::optional(ai::AssistantKind::Gemini);
    }
    if (installer != "claude" && !claudeAccounts && agyFound) {
        return std::nullopt;
    }
    return ai::AssistantKind::Claude;
}

const std::vector<std::pair<std::string, std::string>>& noticeText() {
    static const std::vector<std::pair<std::string, std::string>> kText{
        {"Leaves your Mac", "Your messages, notes and attached files, pictures of your scene, and any file Gemini reads are sent to Google, under "
                            "its Antigravity terms, which you accept by using it: antigravity.google/terms."},
        {"What Google may do with it", "On personal plans, free or paid, Google says it uses this to improve its products and AI, and "
                                       "that its staff and contractors may view it. On Workspace and Team plans, Google says it doesn't "
                                       "use it to train its AI unless that has been changed. Google keeps this until you ask it to delete "
                                       "it. Google asks you not to submit anything confidential."},
        {"Turning that off", "Run agy in Terminal, type /config and switch off Enable Telemetry. Google still uses your data to run the "
                             "service, handle feedback and keep it safe. Google doesn't say whether people can still view it."},
        {"Folders it can read", "Your project and Documents/AV Gen, and Downloads for files to bring into the project. You can add or "
                                "remove folders in Settings > Gemini > Readable folders. Passwords, keys and sign-in folders stay closed."},
        {"Changes it makes", "It edits the open project and writes 3D files into that project. It has no general file editing and no "
                             "Terminal. Undo works, but keep copies."},
        {"Scripts", "It writes and runs scripts in Blender and Houdini, closed off from your other files and the internet. If you have "
                    "Substance 3D Painter, it runs with fixed steps instead, without that wall."},
        {"The web", "It can search the web, read public web pages, and download pictures, models and textures into your project. "
                    "The address of a page it opens goes to that site. A page can contain text that tries to mislead it, so check "
                    "results and don't leave private files in the folders above."},
        {"Kept on your Mac", "Antigravity CLI keeps its own copy of the chats and pictures in the .gemini folder in your home folder."},
        {"Who can use it", "You must be 18 or older, in a country where Google offers it. A free account works. Personal plans have usage limits. A "
                            "work or school account works only if its administrator has set Antigravity up. "
                            "Gemini makes mistakes, and it can work for a long time and use your allowance while you are away."},
    };
    return kText;
}

claude::BinaryLocation locateAgy(std::string_view configured, std::string_view pathEnv, const fs::path& home) {
    claude::BinaryLocation out;
    if (!configured.empty()) {
        out.configured = true;
        if (executableFile(fs::path(std::string(configured)))) {
            out.path = std::string(configured);
        } else {
            out.problem = "The Antigravity CLI path in Settings is not a program.";
        }
        return out;
    }
    // Google's installer and Studio's put it here first.
    if (const fs::path at = home / ".local" / "bin" / "agy"; !home.empty() && executableFile(at)) {
        out.path = at;
        return out;
    }
    const std::string dirs(pathEnv);
    for (std::size_t start = 0; start < dirs.size();) {
        const std::size_t end = std::min(dirs.find(':', start), dirs.size());
        if (const fs::path at = fs::path(dirs.substr(start, end - start)) / "agy"; executableFile(at)) {
            out.path = at;
            return out;
        }
        start = end + 1;
    }
    return out;
}

GeminiAccount::GeminiAccount(fs::path folder, GeminiSettings& settings, std::string pathEnv, fs::path home,
                             std::vector<std::pair<std::string, std::string>> extraEnvironment, std::string signer)
    : folder_(std::move(folder)), settings_(settings), pathEnv_(std::move(pathEnv)), home_(std::move(home)), signer_(std::move(signer)) {
    // Little, and nothing of Studio's own; no update of itself while Studio only asks.
    environment_ = {"HOME=" + home_.string(), "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "AGY_CLI_DISABLE_AUTO_UPDATE=1"};
    for (const char* name : {"USER", "LOGNAME", "TMPDIR", "LANG"}) {
        if (const char* v = std::getenv(name); v != nullptr) {
            environment_.push_back(std::string(name) + "=" + v);
        }
    }
    for (const auto& [name, value] : extraEnvironment) {
        environment_.push_back(name + "=" + value);
    }
    binary_.location = locateAgy(settings_.executable, pathEnv_, home_);
}

GeminiAccount::~GeminiAccount() {
    signed_.terminate();
    version_.terminate();
    status_.terminate();
    endFirstRun(false);
}

Result<claude::Child> GeminiAccount::start(std::vector<std::string> command) const {
    claude::Launch launch;
    launch.executable = command.front();
    launch.argv = std::move(command);
    launch.env = environment_;
    return claude::Child::start(launch);
}

Result<claude::Child> GeminiAccount::run(std::vector<std::string> arguments) const {
    arguments.insert(arguments.begin(), binary_.location.path.string());
    return start(std::move(arguments));
}

void GeminiAccount::refresh() {
    asked_ = true;
    signed_.terminate();
    version_.terminate();
    status_.terminate();
    endFirstRun(false);
    signed_ = {};
    version_ = {};
    status_ = {};
    signature_ = Signature::Unknown;
    firstRun_ = FirstRun::Unknown;
    binary_ = {};
    state_ = SignIn::Unknown;
    binary_.location = locateAgy(settings_.executable, pathEnv_, home_);
    if (!binary_.installed()) {
        return;
    }
    if (auto c = start(ai::codesignCommand(binary_.location.path, signer_))) {
        signed_ = std::move(*c);
        binary_.checking = true;
        started_ = std::chrono::steady_clock::now();
    }
}

void GeminiAccount::askAgy() {
    if (auto c = run({"--version"})) {
        version_ = std::move(*c);
        binary_.checking = true;
        started_ = std::chrono::steady_clock::now();
    }
    check();
}

void GeminiAccount::check() {
    if (!binary_.installed() || signature_ != Signature::Google || status_.running()) {
        return;
    }
    if (auto c = run({"login", "--status"})) {
        status_ = std::move(*c);
        started_ = std::chrono::steady_clock::now();
        if (state_ == SignIn::Unknown) {
            state_ = SignIn::Checking;
        }
    }
}

void GeminiAccount::startFirstRun(std::chrono::steady_clock::time_point now) {
    // agy's name for this installation, which it needs to start at all.
    std::error_code ec;
    if (fs::exists(home_ / ".gemini" / "antigravity-cli" / "installation_id", ec)) {
        firstRun_ = FirstRun::Done;
        return;
    }
    firstRun_ = FirstRun::Failed;
    std::string folder = (fs::temp_directory_path(ec) / "avgen-agy-XXXXXX").string();
    if (ec || ::mkdtemp(folder.data()) == nullptr) {
        return;
    }
    firstFolder_ = folder;
    if (auto c = start({"/bin/sh", "-c", "cd \"$0\" && exec \"$@\"", folder, binary_.location.path.string(), "--no-server", "--output-format", "json",
                        "-p", "/config"})) {
        first_ = std::move(*c);
        firstRun_ = FirstRun::Running;
        firstUntil_ = now + std::chrono::seconds(30);
        return;
    }
    endFirstRun(false);
}

void GeminiAccount::endFirstRun(bool well) {
    if (first_.running()) {
        first_.terminate();
    }
    first_ = {}; // what it printed goes with it
    if (!firstFolder_.empty()) {
        std::error_code ec;
        fs::remove_all(firstFolder_, ec);
        firstFolder_.clear();
        firstRun_ = well ? FirstRun::Done : FirstRun::Failed;
        log::info("gemini: Antigravity CLI was started once so that it sets itself up: {}", well ? "done" : "it failed");
    }
}

void GeminiAccount::poll(std::chrono::steady_clock::time_point now) {
    const bool late = (signed_.running() || version_.running() || status_.running()) && now - started_ > std::chrono::seconds(20);
    if (signed_.running() && (signed_.poll() || late)) {
        const bool good = !signed_.running() && signed_.exitCode() == 0;
        signed_.terminate();
        signed_ = {};
        binary_.checking = false;
        signature_ = good ? Signature::Google : Signature::Other;
        if (good) {
            askAgy();
            return;
        }
    }
    if (first_.running() && (first_.poll() || now >= firstUntil_)) {
        endFirstRun(!first_.running() && first_.exitCode() == 0);
    }
    if (firstRun_ == FirstRun::Unknown && state_ == SignIn::SignedIn && inUse && inUse() && !version_.running() &&
        !binary_.tooOldFor(kMinimumVersion)) {
        startFirstRun(now);
    }
    if (version_.running() && (version_.poll() || late)) {
        if (version_.running()) {
            version_.terminate();
        } else {
            std::string text = version_.output(); // "1.6.5" or "agy version 1.6.5"
            const std::size_t digit = text.find_first_of("0123456789");
            binary_.version = version_.exitCode() == 0 && digit != std::string::npos ? claude::parseVersion(text.substr(digit)) : std::string{};
        }
        version_ = {};
        binary_.checking = false;
    }
    if (status_.running() && (status_.poll() || late)) {
        const int code = status_.running() ? -1 : status_.exitCode();
        if (status_.running()) {
            status_.terminate();
        }
        status_ = {}; // what it printed goes with it
        state_ = code == 0 ? SignIn::SignedIn : code == 1 ? SignIn::SignedOut : SignIn::Unknown;
        if (state_ == SignIn::SignedIn) {
            watchUntil_ = {};
        }
    }
    if (now < watchUntil_ && now >= askNext_ && !status_.running()) {
        askNext_ = now + std::chrono::seconds(4);
        check();
    }
}

Result<void> GeminiAccount::signIn() {
    if (!binary_.installed()) {
        return fail("Antigravity CLI is not installed.");
    }
    if (signature_ != Signature::Google) {
        return fail("{}", signature_ == Signature::Other ? problem() : "Antigravity CLI is still being checked. Try again in a moment.");
    }
    if (!openInTerminal || folder_.empty()) {
        return fail("Terminal could not be opened. Run agy login there yourself.");
    }
    std::error_code ec;
    fs::create_directories(folder_, ec);
    const fs::path file = folder_ / "Sign in to Gemini.command";
    {
        std::ofstream out(file, std::ios::trunc);
        out << "#!/bin/sh\nexec " << quoted(binary_.location.path.string()) << " login\n";
        if (!out) {
            return fail("Terminal could not be opened. Run agy login there yourself.");
        }
    }
    fs::permissions(file, fs::perms::owner_all, ec);
    if (ec || !openInTerminal(file)) {
        return fail("Terminal could not be opened. Run agy login there yourself.");
    }
    const auto now = std::chrono::steady_clock::now();
    watchUntil_ = now + std::chrono::minutes(10);
    askNext_ = now + std::chrono::seconds(4);
    return {};
}

const char* GeminiAccount::stateText() const {
    if (!binary_.installed()) {
        return "Not installed";
    }
    if (signature_ == Signature::Other) {
        return "Not Google's";
    }
    if (binary_.tooOldFor(kMinimumVersion)) {
        return "Update needed";
    }
    switch (state_) {
    case SignIn::SignedIn: return firstRun_ == FirstRun::Running ? "Getting ready" : firstRun_ == FirstRun::Failed ? "Not ready" : "Signed in";
    case SignIn::SignedOut: return "Not signed in";
    case SignIn::Checking: return "Checking";
    case SignIn::Unknown: break;
    }
    return "Unknown";
}

std::string GeminiAccount::problem() const {
    if (!binary_.installed()) {
        return binary_.location.problem.empty() ? "Antigravity CLI is not installed. Run avgen assistant in Terminal to install it." : binary_.location.problem;
    }
    if (signature_ == Signature::Other) {
        return "The Antigravity CLI on this Mac is not signed by Google, so AV Gen does not run it. Delete it, then run avgen assistant in Terminal.";
    }
    if (binary_.tooOldFor(kMinimumVersion)) {
        return fmt::format("Antigravity CLI {} is too old. AV Gen needs {} or later: run avgen assistant in Terminal.", binary_.version, kMinimumVersion);
    }
    if (firstRun_ == FirstRun::Running) {
        return "Antigravity CLI is getting ready. This takes a few seconds.";
    }
    if (firstRun_ == FirstRun::Failed) {
        return "Antigravity CLI could not set itself up. Open Terminal, run agy once and quit it. Then open Settings > Gemini and press Check Again.";
    }
    return state_ == SignIn::SignedOut ? "Antigravity CLI is not signed in." : std::string{};
}

} // namespace avgen::app::gemini
