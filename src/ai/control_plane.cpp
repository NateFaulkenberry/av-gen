#include "ai/control_plane.hpp"

#include "ai/agent_tools.hpp"
#include "ai/claude_usage.hpp"
#include "ai/context.hpp"
#include "ai/file_tools.hpp"
#include "ai/gemini_roles.hpp"
#include "ai/persistent_changes.hpp"
#include "ai/request_flow.hpp"
#include "ai/studio_plugin.hpp"
#include "ai/web_tools.hpp"
#include "api/attach_endpoint.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <deque>
#include <set>
#include <thread>

#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

// ---- the plane ------------------------------------------------------------------------------------

api::SessionOptions studioSessionOptions() {
    api::SessionOptions options;
    options.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", api::version().engine}; // ADR-2320
    options.permissions.openProjectFolder = true;
    options.permissions.subprocess = true;
    options.permissions.network = true; // ADR-3102: reference.fetch_image, under assets/web_fetch.hpp's rules
    options.keepsPlayingApart = true;   // ADR-3342: the owner may be playing while it works
    return options;
}

namespace {

// ADR-2419: the art lane's Blender tools live in the assistant's registry (so the art role's tools/list carries their
// schemas), never in the engine's catalogue; their bodies refuse, and the runner runs them on the art lane instead.
api::SessionOptions withArtTools(api::SessionOptions options) {
    for (Tool& t : artToolDefinitions()) {
        options.extraTools.push_back(std::move(t));
    }
    // ADR-3400, ADR-3430: what agy lacks and Claude Code has. Only Gemini's connections are offered them.
    for (std::vector<Tool> more : {fileTools(), agentTools(), webTools()}) {
        for (Tool& t : more) {
            options.extraTools.push_back(std::move(t));
        }
    }
    return options;
}

std::unique_ptr<api::Session> makeSession(api::SessionOptions options, api::Host& host) {
    auto session = api::Session::create(withArtTools(std::move(options)), host);
    if (session) {
        return std::move(*session);
    }
    // Only a relative root refuses; the assistant still works, with no roots at all.
    log::error("ai: {}; the assistant's session has no roots", session.error().message);
    return std::move(*api::Session::create(withArtTools(studioSessionOptions()), host));
}

constexpr auto kPoll = std::chrono::milliseconds{50};

std::string utcNow() {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// A non-owning handle: the plane's current task outlives its iteration's runner binding.
std::shared_ptr<AgentTask> borrowed(AgentTask& task) { return std::shared_ptr<AgentTask>(&task, [](AgentTask*) {}); }

} // namespace

// One iteration's progress, kept across a pause.
struct ControlPlane::Drive {
    std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
    AssistantKind kind = AssistantKind::Claude; // whom the request was given to
    TaskOutcome outcome;
    std::string message;        // the next user message
    std::string finalText;      // the model's last words
    std::string pendingText;    // text not yet known to be a plan or a note
    std::string pendingMessage; // its assistant message id
    bool sawPlan = false;
    int turn = 0;
    bool parked = false;             // U-4: the turn ended while a show held its writes; waits for the person
    RequestFlow flow;                // ADR-3272: what is still to come
    std::string messageId;           // `message`'s id in the stream
    // For a resume to say, until a turn has answered: the agents a pause ended, and the person's words that were read and that
    // the limit may have left without an answer.
    std::vector<std::string> stopped;
    std::vector<std::string> unanswered;
    bool othersUnanswered = false; // one of them is not the person's own typing
    std::set<std::string> limited; // agents a limit ended, already named
    // ADR-3272: the person's messages while the request runs. The main thread puts them in while `open`; the drive takes
    // them out and writes them. The request ends only by closing the door under the same lock with nothing in it, so a
    // message is in this request or refused, never neither and never both.
    struct Message {
        std::string id;
        std::string text;
        std::string briefing;
        TurnSource source;
    };
    std::mutex door;
    bool open = false;
    std::deque<Message> outbox;
    std::map<std::string, Message> written; // not known to be read yet
    std::set<std::string> announced; // delegations whose start was reported
    std::set<std::string> finished;  // ... and whose end was
};

ControlPlane::ControlPlane(app::Engine& engine, app::JobSystem* jobs, api::SessionOptions options)
    : jobs_(jobs), ownedHost_(std::make_unique<api::EngineHost>(engine, api::EngineHostOptions{})), host_(ownedHost_.get()),
      session_(makeSession(std::move(options), *host_)), runner_(std::make_unique<ToolRunner>(*session_)) {
    runner_->setDelegations(ledger_);
    runner_->setArtLane(artLane_);
    host_->local().setAssistantInfo([this] { return assistantInfo(); });
    session_->setReadAccessSource([this] { return readAccessNow(); }); // project.list and every path a tool reads
    log::info("ai: control plane ready -- {} tool(s) across {} domain(s)", tools().size(), tools().domains().size());
}

ControlPlane::ControlPlane(api::EngineHost& host, app::JobSystem* jobs, api::SessionOptions options)
    : jobs_(jobs), host_(&host), session_(makeSession(std::move(options), *host_)),
      runner_(std::make_unique<ToolRunner>(*session_)) {
    runner_->setDelegations(ledger_);
    runner_->setArtLane(artLane_);
    host_->local().setAssistantInfo([this] { return assistantInfo(); });
    session_->setReadAccessSource([this] { return readAccessNow(); }); // project.list and every path a tool reads
    log::info("ai: control plane ready -- {} tool(s) across {} domain(s)", tools().size(), tools().domains().size());
}

ControlPlane::~ControlPlane() {
    shutdown();
    host_->local().setAssistantInfo({}); // the host outlives the plane
    {
        const std::lock_guard lock(claudeMutex_);
        claude_.reset();
        gemini_.reset();
    }
    if (!scratch_.empty()) {
        std::error_code ec;
        fs::remove_all(scratch_, ec);
    }
}

void ControlPlane::setTransactionSink(TransactionSink* sink) {
    if (auto r = session_->setTransactionSink(sink); !r) {
        log::warn("ai: {}", r.error().message);
    }
}

void ControlPlane::setClaude(ClaudeSetup setup) {
    const std::lock_guard lock(configMutex_);
    setup_ = std::move(setup);
}

ClaudeSetup ControlPlane::claude() const {
    const std::lock_guard lock(configMutex_);
    return setup_;
}

bool ControlPlane::setAssistant(AssistantKind kind) {
    const std::lock_guard tasks(taskMutex_); // no request starts while it changes
    const bool busy = current_ != nullptr && !current_->finished();
    const std::lock_guard lock(configMutex_);
    if (kind != assistant_ && busy) {
        return false;
    }
    assistant_ = kind;
    return true;
}

AssistantKind ControlPlane::assistant() const {
    const std::lock_guard lock(configMutex_);
    return assistant_;
}

void ControlPlane::setGemini(GeminiSetup setup) {
    const std::lock_guard lock(configMutex_);
    geminiSetup_ = std::move(setup);
}

GeminiSetup ControlPlane::gemini() const {
    const std::lock_guard lock(configMutex_);
    return geminiSetup_;
}

void ControlPlane::setHandover(std::function<std::string(AssistantKind)> handover) {
    const std::lock_guard lock(configMutex_);
    handover_ = std::move(handover);
}

void ControlPlane::setRelay(fs::path executable, std::vector<std::string> arguments) {
    const std::lock_guard lock(configMutex_);
    relay_ = std::move(executable);
    relayArguments_ = std::move(arguments);
}

void ControlPlane::setStudioPluginDir(fs::path dir) {
    const std::lock_guard lock(configMutex_);
    pluginDir_ = std::move(dir);
}

void ControlPlane::setAgentMayChangeProject(bool allowed) {
    const std::lock_guard lock(configMutex_);
    agentMayChangeProject_ = allowed;
}

void ControlPlane::setAgents(AgentPlan plan) {
    const std::lock_guard lock(configMutex_);
    plan.maxConcurrent = std::clamp(plan.maxConcurrent, 1, 8);
    agentPlan_ = std::move(plan);
}

void ControlPlane::setReadableFolders(std::vector<std::string> entries, FileAccessEnv env) {
    const std::lock_guard lock(configMutex_);
    readableEntries_ = std::move(entries);
    fileAccessEnv_ = std::move(env);
}

void ControlPlane::setAppContentFolders(std::vector<fs::path> folders) {
    const std::lock_guard lock(configMutex_);
    appContent_ = std::move(folders);
}

ReadAccess ControlPlane::readAccessNow() const {
    const std::lock_guard lock(configMutex_);
    return readAccessLocked();
}

// The one place it is worked out: each launch's rules for Claude Code's file tools, and every path the engine tools read.
ReadAccess ControlPlane::readAccessLocked() const {
    ReadAccess access = resolveReadAccess(readableEntries_, fileAccessEnv_);
    // The app's own content and assets: closed to every role, whatever a readable folder holds (ADR-3101 amendment). The
    // AV Gen/Examples projects are closed the same way unless the person lists that folder.
    std::vector<fs::path> content = appContent_;
    for (fs::path& f : leftOutFolders(readableEntries_, fileAccessEnv_.home)) {
        content.push_back(std::move(f));
    }
    for (std::string& d : appContentDenials(content, project_.empty() ? scratch_ : project_)) {
        if (std::find(access.denied.begin(), access.denied.end(), d) == access.denied.end()) {
            access.denied.push_back(std::move(d));
        }
    }
    return access;
}

std::map<std::string, std::string> ControlPlane::agentModelsNow() const {
    const std::lock_guard lock(configMutex_);
    std::map<std::string, std::string> out;
    for (const AgentRole& r : agentRoles(ArtApps{}, agentPlan_, false)) {
        out[r.name] = r.model;
    }
    return out;
}

std::vector<AgentRole> ControlPlane::agentRolesNow() const {
    const std::lock_guard lock(configMutex_);
    return agentRoles(artLane_->status().apps, agentPlan_, !pluginDir_.empty()); // ADR-3091: the art text names only the apps that can run
}

bool ControlPlane::configured() const { return unconfiguredReason().empty(); }

std::string ControlPlane::unconfiguredReason() const { return unconfiguredReason(assistant()); }

std::string ControlPlane::unconfiguredReason(AssistantKind kind) const {
    const std::lock_guard lock(configMutex_);
    if (kind == AssistantKind::Gemini) {
        if (geminiSetup_.executable.empty()) {
            return "Antigravity CLI is not installed";
        }
        return relay_.empty() ? "this session cannot reach the engine from Gemini" : std::string{};
    }
    if (setup_.executable.empty()) {
        return "Claude Code is not installed: see code.claude.com";
    }
    if (setup_.configDir.empty()) {
        return "no Claude account is signed in";
    }
    if (relay_.empty()) {
        return "this session cannot reach the engine from Claude Code";
    }
    return {};
}

void ControlPlane::setArtLane(ArtLaneConfig config) { artLane_->configure(std::move(config)); }

ArtLaneStatus ControlPlane::artLaneStatus() const { return artLane_->status(); }

void ControlPlane::setProject(fs::path folder, std::string resumeSession, std::string resumeGemini) {
    artLane_->setProject(folder);
    const std::lock_guard lock(configMutex_);
    if (folder != project_) {
        project_ = std::move(folder);
        formerFolders_.clear();
        resume_ = std::move(resumeSession);
        resumeGemini_ = std::move(resumeGemini);
        return;
    }
    if (!resumeGemini.empty()) {
        resumeGemini_ = std::move(resumeGemini);
    }
    if (!resumeSession.empty()) {
        resume_ = std::move(resumeSession);
    }
}

void ControlPlane::projectMoved(fs::path folder) {
    artLane_->setProject(folder);
    const std::lock_guard lock(configMutex_);
    if (!project_.empty() && folder != project_) {
        formerFolders_.push_back(std::exchange(project_, std::move(folder)));
    }
}

void ControlPlane::setPrimer(std::function<std::string()> primer) {
    const std::lock_guard lock(configMutex_);
    primer_ = std::move(primer);
}

namespace {
// The most recent requests matter most: what is too long loses its beginning, at a line.
std::string newest(std::string body) {
    constexpr std::size_t kCap = 8000;
    if (body.size() > kCap) {
        std::size_t cut = body.size() - kCap;
        if (const std::size_t nl = body.find('\n', cut); nl != std::string::npos) {
            cut = nl + 1;
        }
        body = "(earlier requests omitted)\n" + body.substr(cut);
    }
    return body;
}

std::string requestLine(const AgentTask& t) {
    const TaskOutcome o = t.outcome();
    return fmt::format("- request: {}\n  outcome: {}{}{}\n", t.prompt(), taskStateName(t.state()), o.summary.empty() ? "" : " -- ",
                       o.summary);
}
} // namespace

std::string ControlPlane::handoverText(AssistantKind kind) {
    std::function<std::string(AssistantKind)> handover;
    {
        const std::lock_guard lock(configMutex_);
        handover = handover_;
    }
    std::string body;
    if (handover) {
        body = handover(kind);
    } else {
        const std::lock_guard lock(taskMutex_);
        for (const auto& t : history_) {
            if (!t || !t->finished()) {
                continue;
            }
            if (t->assistant() == kind) {
                if (const TaskOutcome o = t->outcome(); o.success || o.iterations > 0) { // else it was never told
                    body.clear();
                }
            } else {
                body += requestLine(*t);
            }
        }
    }
    if (body.empty()) {
        return {};
    }
    return fmt::format("Since your last request in this project the person worked on it with another assistant ({}). This is AV Gen's "
                       "summary of that, not word for word, the most recent last:\n<requests-with-another-assistant>\n{}"
                       "</requests-with-another-assistant>\n\n",
                       assistantWords(kind == AssistantKind::Gemini ? AssistantKind::Claude : AssistantKind::Gemini).name,
                       newest(std::move(body)));
}

std::string ControlPlane::primerText(AssistantKind kind) {
    std::function<std::string()> primer;
    {
        const std::lock_guard lock(configMutex_);
        primer = primer_;
    }
    std::string body;
    if (primer) {
        body = primer();
    } else {
        // No journal: this run's own requests and outcomes.
        const std::lock_guard lock(taskMutex_);
        for (const auto& t : history_) {
            if (!t || !t->finished()) {
                continue;
            }
            body += requestLine(*t);
        }
    }
    body = newest(std::move(body));
    if (body.empty()) {
        body = "(no earlier requests were recorded)\n";
    }
    return "AV Gen could not resume this project's earlier " + std::string(assistantWords(kind).program) + " conversation, so this is a summary of it from "
           "AV Gen's journal -- not verbatim, the most recent requests last:\n<earlier-requests>\n" +
           body + "</earlier-requests>\n\n";
}

std::vector<std::string> ControlPlane::takeConfigNotices() {
    const std::lock_guard lock(configMutex_);
    return std::exchange(configNotices_, {});
}

ClaudeConversation ControlPlane::conversation() const {
    const std::lock_guard lock(taskMutex_);
    return conversation_;
}

ClaudeConversation ControlPlane::geminiConversation() const {
    const std::lock_guard lock(taskMutex_);
    return geminiConversation_;
}

void ControlPlane::takeUsage(AssistantKind kind, const std::string& account, const RateLimitInfo& info) {
    {
        const std::lock_guard lock(taskMutex_);
        rateLimits_[account] = info;
    }
    if (const fs::path dir = kind == AssistantKind::Gemini ? gemini().usageDir : claude().usageDir; !dir.empty() && !account.empty()) {
        if (auto w = writeClaudeUsage(dir, ClaudeUsage{account, info, utcNow()}); !w) {
            log::warn("{}: {}", assistantWords(kind).id, w.error().message);
        }
    }
}

std::map<std::string, RateLimitInfo> ControlPlane::rateLimits() const {
    const std::lock_guard lock(taskMutex_);
    return rateLimits_;
}

bool ControlPlane::taskActive() const {
    const std::lock_guard lock(taskMutex_);
    return current_ != nullptr && !current_->finished() && current_->state() != TaskState::AwaitingApproval;
}

void ControlPlane::ensureScratchLocked() {
    if (project_.empty() && scratch_.empty()) {
        static std::atomic<int> counter{0};
        std::error_code ec;
        fs::path scratch = fs::temp_directory_path(ec) / fmt::format("avgen-assistant-{}-{}", ::getpid(), counter.fetch_add(1));
        fs::create_directories(scratch, ec);
        scratch_ = fs::weakly_canonical(scratch, ec);
    }
}

Result<void> ControlPlane::ensureGemini() {
    GeminiSessionConfig cfg;
    std::string resume;
    fs::path scratch;
    std::vector<fs::path> former;
    {
        const std::lock_guard lock(configMutex_);
        ensureScratchLocked();
        cfg.executable = geminiSetup_.executable;
        cfg.signer = geminiSetup_.signer;
        cfg.claudeToo = !setup_.executable.empty() && !setup_.configDir.empty();
        cfg.home = geminiSetup_.home;
        cfg.projectDir = project_.empty() ? scratch_ : project_;
        cfg.model = geminiModelId(geminiSetup_.model, geminiSetup_.effort);
        cfg.relayExecutable = relay_;
        cfg.relayArguments = relayArguments_;
        cfg.extraEnvironment = geminiSetup_.extraEnvironment;
        cfg.offerProjectLifecycle = agentMayChangeProject_;
        cfg.agents = geminiAgentRoles(artLane_->status().apps, geminiSetup_.agents, geminiSetup_.model, pluginDir_);
        cfg.maxConcurrentAgents = std::clamp(geminiSetup_.agents.maxConcurrent, 1, kGeminiAgentsAtOnceMax);
        cfg.skillsDir = pluginDir_.empty() ? fs::path{} : pluginDir_ / "skills";
        ReadAccess access = readAccessLocked();
        if (!project_.empty() && tooWideForAgents(project_, access.shared)) {
            return fail("{}", kProjectNeedsFolder);
        }
        for (const std::string& why : access.refused) {
            log::warn("ai: the assistant may not read {}", why);
        }
        cfg.readableFolders = std::move(access.folders);
        cfg.closed = std::move(access.denied);
        cfg.roleText = geminiRoleText(cfg.readableFolders, cfg.agents, cfg.maxConcurrentAgents, pluginDir_);
        resume = resumeGemini_;
        scratch = scratch_;
        former = formerFolders_;
    }
    cfg.projectKey = claudeProjectKey(cfg.projectDir);
    cfg.offered = [tools = &session_->tools(), lane = artLane_, agents = !cfg.agents.empty()](std::string_view role, std::string_view tool) {
        if (isAgentTool(tool)) {
            return role == kOrchestratorRole && agents;
        }
        if (isFileTool(tool)) { // where these roles may read; art and the reviewer keep to what they are handed
            return role == kOrchestratorRole || role == "engine";
        }
        if (isWebTool(tool)) { // the roles that research on the web; the reviewer looks at what it is given
            return role != kReviewerRole;
        }
        return roleMayCall(role, tool, *tools) && (!isArtTool(tool) || lane->offers(tool));
    };
    cfg.ledger = ledger_;
    cfg.onUsage = [this](const RateLimitInfo& info) { takeUsage(AssistantKind::Gemini, kGeminiAccount, info); };
    std::error_code ec;
    const fs::path temp = fs::weakly_canonical(fs::temp_directory_path(ec), ec);
    cfg.runParentDir = api::attachParentDir(temp);
    cfg.runRoot = temp / "avgen-gemini";
    const std::lock_guard lock(claudeMutex_);
    std::string conversationId = resume;
    if (gemini_) {
        const GeminiSessionConfig& old = gemini_->config();
        if (old.same(cfg) && (resume.empty() || resume == gemini_->conversation())) {
            return {};
        }
        // As Claude's: another model or setting continues the conversation, and so does the first project opened after a chat
        // that began without one.
        const bool adopting = !scratch.empty() && old.projectDir == scratch && cfg.projectDir != scratch;
        const bool sameProject = old.projectDir == cfg.projectDir || std::ranges::find(former, old.projectDir) != former.end();
        if ((sameProject || adopting) && resume.empty()) {
            conversationId = gemini_->conversation();
        }
        const auto shown = [](const GeminiSessionConfig& c) { // as the person chose them: a model, and an effort
            std::vector<AgentRole> agents = c.agents;
            for (AgentRole& r : agents) {
                r.model = geminiModelName(r.model);
            }
            return std::tuple{geminiModelName(c.model), c.model.substr(c.model.rfind('-') + 1), std::move(agents)};
        };
        const auto [oldModel, oldEffort, oldAgents] = shown(old);
        const auto [newModel, newEffort, newAgents] = shown(cfg);
        if (auto lines = configChangeNotices(oldModel, oldEffort, oldAgents, newModel, newEffort, newAgents); !lines.empty()) {
            const std::lock_guard config(configMutex_);
            configNotices_.insert(configNotices_.end(), lines.begin(), lines.end());
        }
        gemini_->stop();
        gemini_.reset();
    }
    gemini_ = std::make_unique<GeminiSession>(*session_, runner_->hook(), std::move(cfg));
    gemini_->setConversation(conversationId, !conversationId.empty());
    {
        const std::lock_guard config(configMutex_);
        resumeGemini_.clear(); // taken
    }
    return {};
}

Result<void> ControlPlane::ensureClaude() {
    ClaudeSessionConfig cfg;
    std::string resume;
    fs::path scratch;
    std::vector<fs::path> former;
    {
        const std::lock_guard lock(configMutex_);
        ensureScratchLocked();
        cfg.executable = setup_.executable;
        cfg.configDir = setup_.configDir;
        cfg.account = setup_.account;
        cfg.transcriptsDir = setup_.transcriptsDir;
        cfg.projectDir = project_.empty() ? scratch_ : project_;
        cfg.model = setup_.model;
        cfg.effort = setup_.effort;
        cfg.relayExecutable = relay_;
        cfg.relayArguments = relayArguments_;
        cfg.extraEnvironment = setup_.extraEnvironment;
        cfg.offerProjectLifecycle = agentMayChangeProject_;
        cfg.agents = agentRoles(artLane_->status().apps, agentPlan_, !pluginDir_.empty()); // ADR-3091: the art text names only the apps that can run
        cfg.pluginDir = pluginDir_;
        cfg.maxConcurrentAgents = agentPlan_.maxConcurrent;
        // ADR-3085: checked now, at each launch: a folder made, removed or re-linked since the setting changed is seen.
        ReadAccess access = readAccessLocked();
        if (!project_.empty() && tooWideForAgents(project_, access.shared)) {
            return fail("{}", kProjectNeedsFolder);
        }
        for (const std::string& why : access.refused) {
            log::warn("ai: the assistant may not read {}", why);
        }
        cfg.readableFolders = std::move(access.folders);
        cfg.deniedReads = std::move(access.denied);
        cfg.studioData = studioDataPaths(fileAccessEnv_);
        resume = resume_;
        scratch = scratch_;
        former = formerFolders_;
    }
    cfg.projectKey = claudeProjectKey(cfg.projectDir);
    cfg.roleText = claudeRoleText() + readableFoldersRoleText(cfg.readableFolders) +
                   delegationRoleText(cfg.agents, cfg.maxConcurrentAgents) +
                   (cfg.agents.empty() ? std::string{} : orchestratorSkillText(cfg.pluginDir)); // the plugin goes with delegation
    // ADR-2413: what each role's connection is offered. The session outlives the Claude session built here.
    cfg.offered = [tools = &session_->tools(), lane = artLane_](std::string_view role, std::string_view tool) {
        // ADR-2419, ADR-3091: an application's tool only while that application can run (found, licensed, the sandbox there).
        return roleMayCall(role, tool, *tools) && (!isArtTool(tool) || lane->offers(tool));
    };
    cfg.ledger = ledger_;
    std::error_code ec;
    cfg.runParentDir = api::attachParentDir(fs::temp_directory_path(ec));
    if (auto valid = cfg.validate(); !valid) {
        return valid;
    }
    const std::lock_guard lock(claudeMutex_);
    std::string conversationId = resume;
    bool existing = !resume.empty(); // the journal named it: it has (or had) a transcript
    std::optional<fs::path> transcript;
    if (claude_) {
        const ClaudeSessionConfig& old = claude_->config();
        const bool sameProject =
            old.projectDir == cfg.projectDir || std::ranges::find(former, old.projectDir) != former.end();
        // A conversation begun before any project was open (in the scratch folder) is ADOPTED by the first project
        // that opens: the same Claude session, resumed from its transcript's absolute path -- not a fresh one
        // (114's C0.3 finding: the first request of a New-project flow would otherwise be forgotten). A move from one
        // real project to another still starts afresh (unless the journal names that project's own conversation).
        const bool adopting = !scratch.empty() && old.projectDir == scratch && cfg.projectDir != scratch;
        const bool same = old.projectDir == cfg.projectDir && old.executable == cfg.executable && old.configDir == cfg.configDir &&
                          old.transcriptsDir == cfg.transcriptsDir && old.model == cfg.model && old.effort == cfg.effort &&
                          old.relayExecutable == cfg.relayExecutable &&
                          old.relayArguments == cfg.relayArguments && old.extraEnvironment == cfg.extraEnvironment &&
                          old.offerProjectLifecycle == cfg.offerProjectLifecycle && old.agents == cfg.agents &&
                          old.maxConcurrentAgents == cfg.maxConcurrentAgents && old.pluginDir == cfg.pluginDir &&
                          old.readableFolders == cfg.readableFolders && old.deniedReads == cfg.deniedReads &&
                          old.studioData == cfg.studioData;
        if (same && (resume.empty() || resume == claude_->conversation())) {
            return {};
        }
        if ((sameProject || adopting) && resume.empty()) {
            // The same project on another account (or other settings), or the scratch conversation adopted by the
            // project that has just opened: the same conversation, resumed from its transcript's absolute path
            // wherever that is (the Claude accounts plan, section 4 (b), V5).
            conversationId = claude_->conversation();
            transcript = claude_->transcriptFor(conversationId);
            existing = claude_->established();
        }
        // ADR-3082: a model or effort the person changed since the last message takes effect now, on this message; the
        // chat says so once (never at startup: the first session has nothing to differ from).
        if (auto lines = configChangeNotices(old.model, old.effort, old.agents, cfg.model, cfg.effort, cfg.agents);
            !lines.empty()) {
            const std::lock_guard config(configMutex_);
            configNotices_.insert(configNotices_.end(), lines.begin(), lines.end());
        }
        claude_->stop();
        claude_.reset();
    }
    if (!transcript && existing) { // begun before the project's folder was renamed or moved (ADR-3414)
        for (const fs::path& folder : former) {
            const std::string key = claudeProjectKey(folder);
            const std::string file = conversationId + ".jsonl";
            for (const fs::path& at : {cfg.transcriptsDir.empty() ? fs::path{} : cfg.transcriptsDir / key / file,
                                       cfg.configDir / "projects" / key / file}) {
                if (!at.empty() && fs::is_regular_file(at, ec)) {
                    transcript = at;
                }
            }
        }
    }
    claude_ = std::make_unique<ClaudeSession>(*session_, runner_->hook(), std::move(cfg));
    claude_->setConversation(conversationId, existing);
    if (transcript) {
        claude_->rememberTranscript(*transcript);
    }
    {
        const std::lock_guard config(configMutex_);
        resume_.clear(); // taken
    }
    return {};
}

void ControlPlane::endChildIfDue() {
    std::unique_lock lock(claudeMutex_, std::try_to_lock);
    if (!lock.owns_lock() || taskActive()) {
        return;
    }
    if (gemini_ && gemini_->running()) {
        bool due = std::chrono::steady_clock::now() - gemini_->lastActivity() > idleClose_;
        {
            const std::lock_guard config(configMutex_);
            due = due || assistant_ != AssistantKind::Gemini || gemini_->config().projectDir != (project_.empty() ? scratch_ : project_) ||
                  gemini_->config().executable != geminiSetup_.executable;
        }
        if (due) {
            gemini_->closeInputThenEnd(std::chrono::seconds{3});
        }
    }
    if (!claude_ || !claude_->running()) {
        return;
    }
    bool due = std::chrono::steady_clock::now() - claude_->lastActivity() > idleClose_;
    {
        const std::lock_guard config(configMutex_);
        const fs::path folder = project_.empty() ? scratch_ : project_;
        due = due || assistant_ != AssistantKind::Claude || claude_->config().projectDir != folder ||
              claude_->config().configDir != setup_.configDir;
    }
    if (due) {
        // Non-blocking: the child finishes and exits; the next message resumes (or another project starts afresh).
        claude_->closeInput();
    }
}

std::shared_ptr<AgentTask> ControlPlane::submit(std::string prompt) {
    return start(std::make_shared<AgentTask>(std::move(prompt)), false);
}

std::shared_ptr<AgentTask> ControlPlane::submit(std::string prompt, std::string briefing, TurnSource source) {
    auto task = std::make_shared<AgentTask>(std::move(prompt));
    task->setSource(std::move(source));
    if (!briefing.empty()) {
        task->setBriefing(std::move(briefing));
    }
    return start(std::move(task), false);
}

std::shared_ptr<AgentTask> ControlPlane::start(std::shared_ptr<AgentTask> task, bool resume) {
    if (jobs_ == nullptr) {
        log::warn("ai: no job system, so a task cannot be submitted from here");
        return nullptr;
    }
    if (!resume) {
        const std::lock_guard lock(taskMutex_);
        if (current_ && !current_->finished()) {
            return nullptr; // one task at a time; a paused one holds the place
        }
        task->setAssistant(assistant());
        current_ = task;
        history_.push_back(task);
    }
    app::JobRequest request;
    request.type = "ai.task";
    request.name = task->prompt().substr(0, 60);
    request.cancellable = true;
    // The iteration is driven inside this body, on a worker: the only things it reaches on the main thread are the
    // session's queue and the Claude child's pipes.
    request.body = [this, task, resume](app::JobContext& jobCtx) -> Result<void> {
        bodiesInside_.fetch_add(1, std::memory_order_acq_rel);
        const struct Leave {
            std::atomic<int>& n;
            ~Leave() { n.fetch_sub(1, std::memory_order_acq_rel); }
        } leave{bodiesInside_};
        jobCtx.setStages({"Preparing", "Thinking", "Working", "Validating"});
        jobCtx.beginStage(0);
        std::atomic<bool> watching{true};
        std::thread watcher([&] {
            while (watching.load(std::memory_order_relaxed)) {
                if (jobCtx.shouldCancel()) {
                    task->requestCancel();
                    return;
                }
                std::this_thread::sleep_for(kPoll);
            }
        });
        runIteration(*task, resume);
        watching.store(false, std::memory_order_relaxed);
        watcher.join();
        if (task->finished()) {
            const TaskOutcome outcome = task->outcome();
            jobCtx.log(outcome.success ? "completed" : ("failed: " + outcome.error));
            if (!outcome.success && !outcome.cancelled && !outcome.rejected) {
                return fail("{}", outcome.error);
            }
        }
        return {};
    };
    (void)jobs_->submit(std::move(request));
    return task;
}

void ControlPlane::runTaskBlocking(AgentTask& task) {
    {
        const std::lock_guard lock(taskMutex_);
        if (!current_ || current_.get() != &task) {
            task.setAssistant(assistant());
            current_ = borrowed(task); // a caller driving a task it made itself
        }
    }
    runIteration(task, false);
}

std::optional<std::string> ControlPlane::compose(AgentTask& task, const TurnSource& source, const std::string& text,
                                                 const std::string& briefing) {
    json ambient = json::object();
    if (!session_->onHost([&](app::Engine& engine) { ambient = ambientContext(engine); }, task.cancel())) {
        return std::nullopt;
    }
    return composeUserTurn(source, briefing.empty() ? text : text + "\n\n" + briefing, ambient);
}

std::string ControlPlane::deliver(std::string text, std::string briefing, TurnSource source) {
    const std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr || text.empty() || task->cancel().cancelled()) {
        return {};
    }
    const std::lock_guard lock(driveMutex_);
    const auto it = drives_.find(task.get());
    if (it == drives_.end()) {
        return {};
    }
    Drive& d = *it->second;
    const std::lock_guard door(d.door);
    if (!d.open) {
        return {};
    }
    std::string id = newClaudeSessionId(); // any fresh UUID
    task->addMessage(id, text);
    d.outbox.push_back(Drive::Message{id, std::move(text), std::move(briefing), std::move(source)});
    return id;
}

bool ControlPlane::takesMessages() const {
    const std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr || task->cancel().cancelled()) {
        return false;
    }
    const std::lock_guard lock(driveMutex_);
    const auto it = drives_.find(task.get());
    if (it == drives_.end()) {
        return false;
    }
    const std::lock_guard door(it->second->door);
    return it->second->open;
}

void ControlPlane::runIteration(AgentTask& task, bool resume) {
    std::shared_ptr<Drive> d;
    if (resume) {
        const std::lock_guard lock(driveMutex_);
        if (const auto it = drives_.find(&task); it != drives_.end()) {
            d = it->second;
        }
    }
    if (!d) {
        d = std::make_shared<Drive>();
        d->kind = task.assistant();
        const AssistantWords& w = assistantWords(d->kind);
        const auto failNow = [&](std::string message, bool cancelled) {
            TaskOutcome outcome;
            outcome.cancelled = cancelled;
            outcome.error = std::move(message);
            Activity a;
            a.kind = ActivityKind::TaskFinished;
            a.title = cancelled ? "Cancelled" : "Failed";
            a.detail = outcome.error;
            a.success = false;
            task.append(std::move(a));
            task.finish(std::move(outcome));
        };
        if (const std::string missing = unconfiguredReason(d->kind); !missing.empty()) {
            // Section 46: the "not configured" path is a clean, informative stop.
            task.setState(TaskState::Failed);
            failNow(d->kind == AssistantKind::Gemini
                        ? fmt::format("Nothing was sent to Gemini: {}. Open {}.", missing, w.settings)
                        : fmt::format("AI assistant is not configured: {}. Open Settings -> Claude to sign in to a Claude "
                                      "account.",
                                      missing),
                    false);
            return;
        }
        task.setState(TaskState::Preparing);
        Activity started;
        started.kind = ActivityKind::TaskStarted;
        started.title = "Task started";
        started.detail = task.prompt();
        task.append(std::move(started));
        // The ambient context, gathered on the host thread because it reads engine state (section 38). It changes,
        // so it goes in each user message; the role text is fixed and Claude Code records it once.
        auto message = compose(task, task.source(), task.prompt(), task.briefing());
        if (!message) {
            failNow("cancelled before the task started", true);
            return;
        }
        d->message = handoverText(d->kind) + *message;
        ledger_->reset(); // ADR-2413: the iteration's delegations count from here
        runner_->begin(borrowed(task));
    }
    {
        // Registered while it runs (U-4): a resume from a hold finds the drive either way, and says which.
        const std::lock_guard lock(driveMutex_);
        drives_[&task] = d;
    }
    drive(task, *d);
    const std::lock_guard lock(driveMutex_);
    if (task.state() == TaskState::Paused || d->parked) {
        drives_[&task] = d;
    } else {
        drives_.erase(&task);
    }
}

namespace {
// Everyone's tokens in the iteration.
Usage spent(const DelegationLedger& ledger) {
    Usage all;
    for (const auto& [role, t] : ledger.totals()) {
        all += Usage{t.inputTokens, t.outputTokens, t.cachedInputTokens, t.cacheWriteTokens};
    }
    return all;
}
} // namespace

void ControlPlane::drive(AgentTask& task, Drive& d) {
    using Flow = RequestFlow::Status;
    const AssistantWords& w = assistantWords(d.kind);
    const bool gemini = d.kind == AssistantKind::Gemini;
    ClaudeConversation& record = gemini ? geminiConversation_ : conversation_; // taskMutex_
    const std::string stoppedEarly = std::string(w.program) + " could not start, so nothing was left half-applied";
    // No more messages for this request. Those nobody read are the person's again, before the task says it has ended.
    const auto closeDoor = [&] {
        const std::lock_guard door(d.door);
        d.open = false;
        for (const auto& [id, m] : d.written) {
            task.setMessageState(id, TaskMessage::State::Returned);
        }
        for (const Drive::Message& m : d.outbox) {
            task.setMessageState(m.id, TaskMessage::State::Returned);
        }
        d.written.clear();
        d.outbox.clear();
        task.setTurnRunning(false);
    };
    const auto finishFailed = [&](std::string message, bool cancelled) {
        closeDoor();
        d.outcome.success = false;
        d.outcome.cancelled = cancelled;
        d.outcome.error = std::move(message);
        d.outcome.summary = d.finalText;
        d.outcome.usage = spent(*ledger_);
        Activity a;
        a.kind = ActivityKind::TaskFinished;
        a.title = cancelled ? "Cancelled" : "Failed";
        a.detail = d.outcome.error;
        a.success = false;
        task.append(std::move(a));
        task.finish(d.outcome);
    };
    AssistantSession* claude = nullptr; // what this request runs on
    const auto rollBackAndFail = [&](std::string message, const std::string& why) {
        task.setState(TaskState::RollingBack);
        // ADR-2413: no agent outlives its iteration. ADR-3272: left alone, an agent works on after the main thread has
        // failed, and a message not read yet would be answered after the person has it back. So the child goes first.
        const bool agents = !ledger_->stopAll().empty();
        if (claude != nullptr && claude->running() && (agents || !d.flow.unread().empty())) {
            claude->interrupt();
            claude->stop();
        }
        syncDelegations(task, d);
        runner_->close(false, d.outcome, why);
        finishFailed(std::move(message), false);
    };
    const auto flushText = [&](bool plan) {
        if (d.pendingText.empty()) {
            return;
        }
        Activity a;
        // The model's first text before its first tool call is its plan (section 9), shown as such.
        a.kind = plan && !d.sawPlan ? ActivityKind::Plan : ActivityKind::ModelText;
        a.title = a.kind == ActivityKind::Plan ? "Plan" : "Note";
        a.detail = d.pendingText;
        d.sawPlan = d.sawPlan || plan;
        task.append(std::move(a));
        d.finalText = d.pendingText;
        d.pendingText.clear();
        d.pendingMessage.clear();
    };

    std::uint64_t launch = 0;
    const auto noteNews = [&] {
        const RequestFlow::News news = d.flow.takeNews();
        for (const std::string& id : news.delivered) {
            task.setMessageState(id, TaskMessage::State::Delivered);
        }
        const std::lock_guard door(d.door);
        for (const std::string& id : news.read) {
            task.setMessageState(id, TaskMessage::State::Read);
            if (const auto w = d.written.find(id); w != d.written.end()) {
                const Drive::Message& m = w->second;
                d.othersUnanswered = d.othersUnanswered || m.source.kind != TurnSource::Kind::Person;
                d.unanswered.push_back(sourcedText(m.source, m.briefing.empty() ? m.text : m.text + "\n\n" + m.briefing));
                d.written.erase(w);
            }
        }
    };
    const auto pausePath = [&](TaskPause::Reason why, const std::string& words) {
        {
            const std::lock_guard door(d.door);
            d.open = false;
        }
        runner_->hold(w.limit);
        const std::vector<std::string> ended = ledger_->stopAll(); // the child ends; a running agent does not survive the pause
        for (const Delegation& agent : ledger_->delegations()) {
            // One the limit ended is named too, whether its notice came before the pause or not.
            const bool wasRunning = std::find(ended.begin(), ended.end(), agent.id) != ended.end();
            if ((agent.endedByLimit && d.limited.insert(agent.id).second) || (wasRunning && !agent.endedByLimit)) {
                d.stopped.push_back(agent.description.empty() ? agent.role : agent.role + " (" + agent.description + ")");
            }
        }
        syncDelegations(task, d);
        TaskPause p;
        const bool signIn = why == TaskPause::Reason::SignIn;
        const bool limit = why == TaskPause::Reason::UsageLimit;
        p.reason = why;
        p.account = claude != nullptr ? claude->account() : gemini ? std::string(kGeminiAccount) : this->claude().account; // the one it ran on
        p.message = !words.empty() ? words
                    : signIn       ? std::string(w.signIn)
                    : limit        ? std::string(w.limit)
                                   : std::string(w.program) + " reported an error";
        if (limit) {
            const std::lock_guard lock(taskMutex_);
            if (const auto rl = rateLimits_.find(p.account); rl != rateLimits_.end()) {
                p.resetsAt = rl->second.resetsAt;
                p.rateLimitType = rl->second.rateLimitType;
            }
        }
        p.cutOff = runner_->takeCutOff();
        Activity a;
        a.kind = ActivityKind::Note;
        a.title = signIn ? "Paused: sign in needed" : limit ? std::string("Paused: usage limit") : fmt::format("Paused: {} stopped with an error", w.program);
        a.detail = p.message;
        a.success = false;
        task.append(std::move(a));
        task.setPause(std::move(p));
        // The child's input closes and it ends. The transaction stays open in Studio, on the assistant's session, so
        // the iteration can continue on another account and still be one undo.
        if (claude != nullptr && claude->running() && (!ended.empty() || !d.flow.unread().empty())) {
            // Its agents would work on, each report starting a turn that fails the same way. A message it had not read may be
            // picked up in the moment before it ends: its last lines say which were, and only the others go back to the person.
            claude->interrupt();
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (std::chrono::steady_clock::now() < until) {
                if (auto e = claude->nextEvent(kPoll); e && e->child == launch) {
                    if (e->kind == AssistantEvent::Kind::Exited) {
                        break;
                    }
                    d.flow.observe(e->stream, std::chrono::steady_clock::now());
                }
            }
            noteNews();
        }
        closeDoor(); // what was not read goes with the resumed request
        if (claude != nullptr) {
            claude->closeInputThenEnd(gemini ? this->gemini().limitGrace : this->claude().limitGrace);
        }
        task.holdOutcome(d.outcome);
        task.setState(TaskState::Paused);
    };

    const auto pauseFor = [&](Interruption why, const StreamEvent& event) {
        pausePath(why == Interruption::SignIn ? TaskPause::Reason::SignIn : TaskPause::Reason::UsageLimit,
                  event.resultText.empty() ? event.text : event.resultText);
    };
    // ADR-3273: Claude Code failed or is gone. What the request has done is the person's to keep or undo, and it can go on from
    // there. With nothing changed and no agent started there is nothing to keep: it has failed, and the words can be sent again.
    const auto failPart = [&](const std::string& message, const std::string& why) {
        if (!task.cancel().cancelled() && (runner_->transactionOpen() || !ledger_->delegations().empty())) {
            flushText(false);
            pausePath(TaskPause::Reason::Error, message);
        } else {
            rollBackAndFail(message, why);
        }
    };

    if (auto ready = gemini ? ensureGemini() : ensureClaude(); !ready) {
        failPart(ready.error().message, stoppedEarly);
        return;
    }
    {
        const std::lock_guard lock(claudeMutex_);
        claude = gemini ? static_cast<AssistantSession*>(gemini_.get()) : claude_.get();
    }
    claude->discardEvents();
    task.setState(TaskState::WaitingForModel);
    // OQ6: an established conversation whose transcript is gone (another machine, deleted, a moved project) starts a
    // new session, briefed from the journal. Studio is told the context came across as a summary.
    const auto primeAfresh = [&](const char* why) {
        const std::string lost = claude->conversation();
        claude->setConversation({}, false);
        log::info("{}: the conversation {} cannot be resumed ({}); starting {} briefed from the journal", w.id, lost, why,
                  claude->conversation());
        task.setContextSummarised();
        Activity a;
        a.kind = ActivityKind::Note;
        a.title = "Context carried as a summary";
        a.detail = fmt::format("{}'s record of this project's conversation could not be used ({}), so a new "
                               "conversation was started and told what happened before from AV Gen's journal: a "
                               "summary, not word for word",
                               w.program, why);
        task.append(std::move(a));
        {
            const std::lock_guard lock(taskMutex_);
            record.summarised = true;
            record.replaced = lost;
        }
        return primerText(d.kind); // takes the locks it needs itself
    };
    d.flow = RequestFlow{};
    d.messageId = newClaudeSessionId();
    {
        const std::lock_guard door(d.door);
        d.open = true;
    }
    std::string message = d.message;
    if (claude->transcriptLost()) {
        message = primeAfresh("its transcript is missing") + message;
    }
    if (!claude->running()) {
        runner_->expectInit(); // a new child: its calls wait until its init line is read and accepted
    }
    if (auto sent = claude->send(message, d.messageId); !sent) {
        failPart(sent.error().message, stoppedEarly);
        return;
    }
    d.flow.sent(d.messageId, std::chrono::steady_clock::now());
    task.setTurnRunning(true);
    launch = claude->launches();
    bool resumedLaunch = claude->lastLaunchResumed();
    bool sawInit = false;
    bool retried = false;
    const std::string account = claude->account();
    {
        const std::lock_guard lock(taskMutex_);
        if (record.claudeSession != claude->conversation() || record.account != account) {
            record.claudeSession = claude->conversation();
            record.account = account;
            ++record.generation;
        }
    }
    std::optional<Interruption> pending;
    StreamEvent pendingEvent;

    const auto cancelPath = [&] {
        // Stop: the running call is cancelled (the task's token reaches it), the iteration rolls back, then SIGINT
        // ends the child's turn; a child that does not answer within seconds is stopped (the next message resumes).
        closeDoor();
        const bool keep = task.keepOnStop(); // U-4: Stop from a hold may keep what was done
        task.setState(keep ? TaskState::Validating : TaskState::RollingBack);
        // ADR-2413: Stop ends every delegation. SIGINT below ends the child's whole turn and with it the agents and their
        // relays (Piece 0, check 8); the ledger says so now, so the outcome and the thread show them stopped.
        ledger_->stopAll();
        syncDelegations(task, d);
        runner_->close(keep, d.outcome, "cancelled, so every change made by this task was undone together");
        claude->interrupt();
        // The child is done when it has EXITED, not when its turn's `result` arrived: a SIGINT makes `claude -p` end
        // the turn and then exit a moment later (measured 2026-12-06: result at +0.05 s, exit 0 at +0.4 s). A message
        // sent in that gap was written to a child that was leaving, and failed with "stopped before it answered". So
        // after the result it gets 1.5 s to go, then its process group is stopped; the next message resumes either way.
        // With only agents at work there is no `result` at all, just the exit (ADR-3272).
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        bool exited = false;
        bool turnEnded = false;
        while (!exited && std::chrono::steady_clock::now() < deadline) {
            if (auto e = claude->nextEvent(kPoll); e && e->child == launch) {
                exited = e->kind == AssistantEvent::Kind::Exited;
                if (!turnEnded && e->kind == AssistantEvent::Kind::Stream && e->stream.kind == StreamKind::Result) {
                    turnEnded = true;
                    deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds{1500});
                }
            }
        }
        if (!exited) {
            claude->stop();
        }
        if (keep) {
            d.outcome.success = true;
            d.outcome.cancelled = false;
            d.outcome.summary = d.finalText.empty()
                                    ? fmt::format("Stopped; {} tool call(s) kept.", d.outcome.toolCalls)
                                    : d.finalText;
            Activity a;
            a.kind = ActivityKind::TaskFinished;
            a.title = "Stopped, changes kept";
            a.detail = d.outcome.summary;
            task.append(std::move(a));
            task.finish(d.outcome);
            return;
        }
        finishFailed("cancelled", true);
    };
    // Writes what the person sent since the last look. False when a message could not be composed (the task was cancelled).
    const auto writeMessages = [&] {
        for (;;) {
            Drive::Message next;
            {
                const std::lock_guard door(d.door);
                if (d.outbox.empty()) {
                    break;
                }
                next = d.outbox.front();
            }
            const auto text = compose(task, next.source, next.text, next.briefing);
            if (!text || !claude->sendMore(*text, next.id)) {
                break; // cancelled, or the child is gone: both are seen below, and the message is still in the outbox
            }
            d.flow.sent(next.id, std::chrono::steady_clock::now());
            const std::lock_guard door(d.door);
            d.outbox.pop_front();
            const std::string id = next.id;
            d.written.emplace(id, std::move(next));
        }
        claude->flushInput();
    };
    // The request may end only with nothing the person sent still waiting.
    const auto shutDoor = [&] {
        const std::lock_guard door(d.door);
        if (!d.outbox.empty()) {
            return false;
        }
        d.open = false;
        return true;
    };

    bool done = false;
    bool ending = false; // its input is closed: it answers what it was given, and exits
    while (!done) {
        if (task.cancel().cancelled()) {
            cancelPath();
            return;
        }
        if (!ending) {
            writeMessages();
        }
        const Flow flow = d.flow.status(std::chrono::steady_clock::now());
        if (pending && flow != Flow::Turn) {
            pauseFor(*pending, pendingEvent); // a limit an agent met while no turn runs
            return;
        }
        if (flow == Flow::Finished && shutDoor()) {
            done = true;
            break;
        }
        if (flow == Flow::Quiet && shutDoor()) {
            // What is missing will not come by waiting. With its input closed the child answers everything it was given and
            // exits, so its exit settles what its lines did not.
            // (One the pipe never took is not given to it: the child is ended, and the person has the words back.)
            if (ending || claude->hasUnwritten()) {
                claude->stop();
                done = true;
                break;
            }
            log::info("{}: nothing heard for a while with {} message(s) unread; closing the child's input", w.id, d.flow.unread().size());
            ending = true;
            claude->closeInput();
            d.flow.waitAgain(std::chrono::steady_clock::now());
        }
        auto event = claude->nextEvent(kPoll);
        if (!event || event->child != launch) {
            continue;
        }
        if (event->kind == AssistantEvent::Kind::Exited) {
            if (!sawInit && resumedLaunch && !retried && !pending) {
                // Claude Code refused the resume before it started (a transcript it cannot read, "No conversation
                // found"): once, a new session briefed from the journal.
                retried = true;
                message = primeAfresh(gemini ? "Gemini refused to resume it" : "Claude Code refused to resume it") + d.message;
                runner_->expectInit();
                if (auto sent = claude->send(message, d.messageId); !sent) {
                    failPart(sent.error().message, stoppedEarly);
                    return;
                }
                d.flow = RequestFlow{};
                d.flow.sent(d.messageId, std::chrono::steady_clock::now());
                {
                    // Nothing the refused child was given was read: the person's messages go to the new one, in their order.
                    const std::lock_guard door(d.door);
                    std::vector<TaskMessage> order = task.messages();
                    for (auto m = order.rbegin(); m != order.rend(); ++m) {
                        if (const auto w = d.written.find(m->id); w != d.written.end()) {
                            d.outbox.push_front(std::move(w->second));
                            d.written.erase(w);
                        }
                    }
                }
                launch = claude->launches();
                resumedLaunch = claude->lastLaunchResumed();
                const std::lock_guard lock(taskMutex_);
                record.claudeSession = claude->conversation();
                ++record.generation;
                continue;
            }
            if (pending) {
                pauseFor(*pending, pendingEvent);
                return;
            }
            if (ending && event->exitStatus == 0 && !d.flow.turnOpen()) {
                d.flow.allRead();
                noteNews();
            }
            if (flow != Flow::Turn && !d.flow.turnOpen() && (ending || d.flow.outstanding() == 0)) {
                break; // it had finished its work and given its reply: commit (a message it had not read is returned)
            }
            std::string tail = claude->stderrTail();
            if (tail.size() > 600) {
                tail = tail.substr(tail.size() - 600);
            }
            failPart(fmt::format("{} stopped before it answered (exit {}){}{}", w.program, event->exitStatus,
                                        tail.empty() ? "" : ": ", tail),
                            std::string(w.program) + " stopped part-way through, so nothing was left half-applied");
            return;
        }
        const StreamEvent& e = event->stream;
        d.flow.observe(e, std::chrono::steady_clock::now());
        task.setTurnRunning(d.flow.turnOpen());
        noteNews();
        if (const Interruption i = classifyInterruption(e); i != Interruption::None && !pending) {
            pending = i;
            pendingEvent = e;
        }
        // ADR-2413 (Piece 0, check 9): a usage limit inside a subagent is not a `result` or an `api_retry`. Claude Code
        // retries silently, then the agent fails and the main thread carries on to a success. A delegation that retried on
        // a rate limit and failed is the account's usage limit: the same pause, at the iteration's `result`.
        if (e.kind == StreamKind::Task && e.subtype == "task_notification" && e.taskStatus == "failed" && !pending) {
            if (const auto delegation = ledger_->find(e.taskToolUseId); delegation && delegation->rateLimited) {
                pending = Interruption::UsageLimit;
                pendingEvent = e;
                pendingEvent.resultText = e.taskSummary.empty() ? std::string(w.limit)
                                                                : e.taskSummary;
            }
        }
        syncDelegations(task, d);
        switch (e.kind) {
        case StreamKind::Init: {
            // (Gemini's own check is the session's: GeminiLaunch::checkInit.)
            if (const auto v = parseCliVersion(e.version); !gemini && (!v || *v < kMinimumClaudeVersion)) {
                claude->stop();
                failPart(fmt::format("Claude Code {} is older than {}.{}.{}, the oldest AV Gen runs: update it",
                                            e.version.empty() ? std::string("(unknown version)") : e.version,
                                            kMinimumClaudeVersion.major, kMinimumClaudeVersion.minor,
                                            kMinimumClaudeVersion.patch),
                                "Claude Code is too old, so nothing was changed");
                return;
            }
            runner_->admit();
            claude->markEstablished();
            if (sawInit) {
                break; // every turn begins with this line; a launch is reported once
            }
            sawInit = true;
            if (gemini) {
                log::info("gemini: {} answers", e.model);
            } else {
                std::string servers;
                for (const auto& [name, status] : e.mcpServers) {
                    servers += (servers.empty() ? "" : ", ") + name + " " + status;
                }
                const auto ours = std::count_if(e.tools.begin(), e.tools.end(), [](const std::string& t) {
                    return t.starts_with(std::string("mcp__") + kClaudeMcpServer + "__");
                });
                log::info("claude: Claude Code {} ({}): {} tool(s), {} of them AV Gen's; MCP: {}", e.version, e.model,
                          e.tools.size(), ours, servers.empty() ? std::string("none") : servers);
            }
            for (const auto& [name, status] : e.mcpServers) {
                if (name == kClaudeMcpServer && status != "connected") {
                    Activity a;
                    a.kind = ActivityKind::Note;
                    a.title = "AV Gen's tools did not connect";
                    a.detail = fmt::format("Claude Code reports the '{}' server as {}", name, status);
                    a.success = false;
                    task.append(std::move(a));
                }
            }
            if (!e.sessionId.empty()) {
                const std::lock_guard lock(taskMutex_);
                if (record.claudeSession != e.sessionId) {
                    record.claudeSession = e.sessionId;
                    ++record.generation;
                }
            }
            break;
        }
        case StreamKind::Assistant:
            if (e.parentToolUseId.empty()) {
                if (e.messageId.empty() || e.messageId != d.pendingMessage) {
                    // A new top-level message: held text is a note, unless this message is its tool calls.
                    flushText(false);
                    ++d.turn;
                    runner_->setTurn(d.turn);
                }
                if (!e.text.empty()) {
                    flushText(false);
                    d.pendingText = e.text;
                    d.pendingMessage = e.messageId;
                }
                if (!e.toolUses.empty()) {
                    flushText(true);
                }
            }
            break;
        case StreamKind::RateLimit: {
            takeUsage(d.kind, account, e.rateLimit);
            break;
        }
        case StreamKind::ApiRetry: {
            Activity a;
            a.kind = ActivityKind::Note;
            a.title = fmt::format("{} is retrying", w.program);
            a.detail = e.retryError.empty() ? fmt::format("a request to {} failed", w.name) : e.retryError;
            task.append(std::move(a));
            break;
        }
        case StreamKind::PermissionDenied: {
            Activity a;
            a.kind = ActivityKind::Note;
            a.title = "A tool was refused";
            a.detail = e.raw.dump().substr(0, 300);
            a.success = false;
            task.append(std::move(a));
            break;
        }
        case StreamKind::Result: {
            flushText(false);
            d.outcome.usage = spent(*ledger_);
            d.outcome.iterations += e.numTurns;
            if (pending) {
                // A usage limit or a needed sign-in is a pause, never a failure (plan section 6).
                pauseFor(*pending, e.resultText.empty() ? pendingEvent : e);
                return;
            }
            if (e.isError) {
                for (const json& denial : e.permissionDenials) {
                    log::warn("{}: a tool was refused: {}", w.id, denial.dump().substr(0, 300));
                }
                failPart(e.resultText.empty() ? std::string(w.program) + " reported an error" : e.resultText,
                                std::string(w.program) + " failed part-way through, so nothing was left half-applied");
                return;
            }
            if (!e.resultText.empty()) {
                d.finalText = e.resultText;
                task.addReply(e.resultText);
                d.stopped.clear();
                d.unanswered.clear();
                d.othersUnanswered = false;
            }
            break; // a turn has ended; the request ends when nothing is outstanding (ai/request_flow)
        }
        default: break;
        }
    }

    if (ledger_->outstanding() > 0) {
        Activity a;
        a.kind = ActivityKind::Note;
        a.title = "An agent did not report back";
        a.detail = "the request ended while an agent had not said it was finished; it was stopped";
        a.success = false;
        task.append(std::move(a));
        ledger_->stopAll();
        syncDelegations(task, d);
        // Nothing it may still do reaches the project after the request has ended; the next message resumes the conversation.
        claude->interrupt();
        claude->stop();
    }
    closeDoor();

    // U-4: the turn ended while a show held the agent's writes, and some were refused: nothing is committed and the task
    // is not done. It waits (transaction open) for the person to resume it, or stop it, keeping or undoing the work.
    {
        const std::lock_guard lock(driveMutex_);
        if (runner_->showHeldWithRefusals()) {
            d.parked = true;
            d.outcome.summary = d.finalText;
            task.holdOutcome(d.outcome);
            Activity a;
            a.kind = ActivityKind::Hold;
            a.title = "Held: the request was cut short by a show";
            a.detail = "its changes so far are not committed; resume it when the show ends, or stop it";
            a.data = json{{"reason", "show"}, {"parked", true}};
            task.append(std::move(a));
            runner_->refreshHold();
            return;
        }
    }
    // Success: read the resulting state back and commit (sections 18 and 33).
    task.setState(TaskState::Validating);
    runner_->close(true, d.outcome, {});
    d.outcome.success = true;
    d.outcome.summary =
        d.finalText.empty() ? fmt::format("Finished after {} tool call(s).", d.outcome.toolCalls) : d.finalText;
    // ADR-2771: what the engine measured stayed in the project; the change list shows it, the reply is the model's own.
    d.outcome.persistentChanges = persistentChanges(d.outcome.affected);
    {
        Activity a;
        a.kind = ActivityKind::TaskFinished;
        a.title = "Done";
        a.detail = d.outcome.summary;
        task.append(std::move(a));
    }
    log::info("ai: {} finished: {} tool call(s), {} turn(s), {} parameter(s) changed, {} in / {} out tokens", task.id(),
              d.outcome.toolCalls, d.outcome.iterations, d.outcome.changedTargets.size(),
              d.outcome.usage.inputTokens + d.outcome.usage.cacheWriteTokens,
              d.outcome.usage.outputTokens);
    if (const auto proposal = task.proposal()) {
        // A plan is proposed: the task waits for the person, having changed nothing the plan describes. The state is
        // published LAST (release), so a reader that sees AwaitingApproval also sees the proposal and the outcome.
        task.holdOutcome(d.outcome);
        Activity a;
        a.kind = ActivityKind::Plan;
        a.title = "Proposed: " + proposal->planId;
        a.detail = proposal->diff;
        task.append(std::move(a));
        task.setState(TaskState::AwaitingApproval);
        return;
    }
    task.finish(d.outcome);
}

std::shared_ptr<AgentTask> ControlPlane::currentTask() const {
    const std::lock_guard lock(taskMutex_);
    return current_;
}

bool ControlPlane::approveCurrentTask() {
    std::shared_ptr<AgentTask> task = currentTask();
    return task != nullptr && runner_->approve(*task);
}

bool ControlPlane::rejectCurrentTask() {
    std::shared_ptr<AgentTask> task = currentTask();
    return task != nullptr && runner_->reject(*task);
}

bool ControlPlane::reviseCurrentProposal(ToolContext::Proposal proposal, std::string note) {
    std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr || task->state() != TaskState::AwaitingApproval) {
        return false;
    }
    Activity a;
    a.kind = ActivityKind::Plan;
    a.title = "Revised proposal";
    a.detail = note + "\n" + proposal.diff;
    task->setProposal(std::move(proposal));
    task->append(std::move(a));
    return true;
}

std::shared_ptr<AgentTask> ControlPlane::modifyCurrentTask(std::string followUp) {
    std::shared_ptr<AgentTask> waiting = currentTask();
    if (waiting == nullptr || waiting->state() != TaskState::AwaitingApproval || followUp.empty()) {
        return nullptr;
    }
    const auto proposal = waiting->proposal();
    if (!proposal) {
        return nullptr;
    }
    auto task = std::make_shared<AgentTask>(followUp);
    task->setBriefing(fmt::format(
        "This modifies the proposal waiting for approval. Revise that plan -- keep its id '{}' -- and "
        "propose it again with director.propose_plan; change only what the request above asks.\n"
        "The original request: {}\nThe waiting plan:\n{}",
        proposal->planId, waiting->originalRequest(), proposal->plan.dump()));
    task->setOriginalRequest(waiting->originalRequest());
    if (!runner_->reject(*waiting, "superseded: modified by \"" + followUp + "\"")) {
        return nullptr;
    }
    return start(std::move(task), false);
}

std::shared_ptr<AgentTask> ControlPlane::regenerateCurrentTask() {
    std::shared_ptr<AgentTask> waiting = currentTask();
    if (waiting == nullptr || waiting->state() != TaskState::AwaitingApproval) {
        return nullptr;
    }
    const std::string declined = waiting->proposal() ? waiting->proposal()->planId : std::string();
    auto task = std::make_shared<AgentTask>(waiting->originalRequest());
    task->setBriefing(fmt::format("The person asked for this again: the last proposal ('{}') was not what they wanted. "
                                  "Propose afresh.",
                                  declined) +
                      // Another program's words are in its briefing: asked again, it is still that program's request.
                      (waiting->source().kind == TurnSource::Kind::Person ? std::string() : "\n\n" + waiting->briefing()));
    task->setSource(waiting->source());
    if (!runner_->reject(*waiting, "superseded: regenerated")) {
        return nullptr;
    }
    return start(std::move(task), false);
}

bool ControlPlane::resumeHeld(const std::shared_ptr<AgentTask>& task) {
    const std::optional<TaskHold> hold = task->hold();
    if (!hold || hold->decision) {
        return false; // a decision resumes by its answer
    }
    // The host's show now, not the last frame's: this runs on the main thread.
    const bool stillRunning = host_->showState().active;
    if (stillRunning) {
        return false;
    }
    std::shared_ptr<Drive> d;
    bool parked = false;
    {
        const std::lock_guard lock(driveMutex_);
        if (const auto it = drives_.find(task.get()); it != drives_.end()) {
            d = it->second;
        }
        parked = d && d->parked;
        if (!runner_->resumeFromShow(false)) {
            return false;
        }
        if (parked) {
            d->parked = false;
        }
    }
    Activity a;
    a.kind = ActivityKind::Hold;
    a.title = "Resumed";
    a.detail = "the show is over; the request continues";
    a.data = json{{"reason", "show"}, {"resumed", true}};
    task->append(std::move(a));
    if (!parked) {
        return true; // the model's turn is still running; its next write goes through
    }
    std::vector<std::string> refused = hold->refused;
    for (std::string& r : runner_->takeRefused()) {
        refused.push_back(std::move(r));
    }
    std::string list;
    for (const std::string& r : refused) {
        list += (list.empty() ? "" : ", ") + r;
    }
    d->message = fmt::format("A show was running, so your changes were held; it has ended and the person resumed this "
                             "request. These calls were refused: {}. Continue the request.",
                             list.empty() ? std::string("none") : list);
    task->setHold(std::nullopt);
    task->setState(TaskState::WaitingForModel);
    return start(task, true) != nullptr;
}

bool ControlPlane::resumeCurrentTask() {
    std::shared_ptr<AgentTask> task = currentTask();
    if (task != nullptr && task->state() == TaskState::Held) {
        return resumeHeld(task);
    }
    if (task == nullptr || task->state() != TaskState::Paused) {
        return false;
    }
    std::shared_ptr<Drive> d;
    {
        const std::lock_guard lock(driveMutex_);
        if (const auto it = drives_.find(task.get()); it != drives_.end()) {
            d = it->second;
        }
    }
    if (!d) {
        return false;
    }
    const std::optional<TaskPause> pause = task->pause();
    std::vector<std::string> cut = pause ? pause->cutOff : std::vector<std::string>{};
    for (std::string& c : runner_->takeCutOff()) {
        cut.push_back(std::move(c));
    }
    std::string list;
    for (const std::string& c : cut) {
        list += (list.empty() ? "" : ", ") + c;
    }
    const bool signIn = pause && pause->reason == TaskPause::Reason::SignIn;
    const bool failed = pause && pause->reason == TaskPause::Reason::Error;
    const bool gemini = d->kind == AssistantKind::Gemini;
    d->message = fmt::format("{}; continue the request.{}",
                             signIn ? (gemini ? "The Google account was signed in again" : "The Claude account was signed in again")
                             : failed ? std::string(assistantWords(d->kind).program) + " stopped with an error"
                             : gemini ? std::string("The usage limit is over")
                                      : std::string("Your account changed after a usage limit"),
                             cut.empty() ? std::string(" No tool calls were cut off.")
                                         : " These tool calls were cut off: " + list + ".");
    if (!d->stopped.empty()) {
        std::string agents;
        for (const std::string& a : d->stopped) {
            agents += (agents.empty() ? "" : ", ") + a;
        }
        d->message += " These agents were stopped before they finished: " + agents +
                      ". What they finished is kept; start one again only for what is still missing, and tell the person.";
    }
    if (!d->unanswered.empty()) {
        d->message += d->othersUnanswered ? " These messages came meanwhile and may not have had an answer:"
                                         : " The person wrote this meanwhile and may not have had an answer:";
        for (const std::string& words : d->unanswered) {
            d->message += "\n\n" + words;
        }
    }
    task->setPause(std::nullopt);
    runner_->release();
    runner_->refreshHold();
    Activity a;
    a.kind = ActivityKind::Note;
    a.title = "Resumed";
    const std::string account = gemini ? std::string() : claude().account;
    a.detail = gemini ? std::string("the request continues") : account.empty() ? std::string("on the current account") : "on account " + account;
    task->append(std::move(a));
    task->setState(TaskState::WaitingForModel);
    return start(task, true) != nullptr;
}

bool ControlPlane::stopCurrentTask(bool keepChanges) {
    std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr || task->finished()) {
        return false;
    }
    if (task->state() == TaskState::AwaitingApproval) {
        // A proposal has changed nothing: declining it is the whole of stopping it, whichever was asked.
        return runner_->reject(*task, "stopped while awaiting approval");
    }
    if (task->state() != TaskState::Paused && task->state() != TaskState::Held) {
        // Working: the iteration's own cancel path ends it, keeping or undoing. The task is not finished yet when this
        // returns; it holds the writer until it is. Once it is ending, the first choice stands.
        if (!task->cancel().cancelled()) {
            task->setKeepOnStop(keepChanges);
        }
        task->requestCancel();
        return true;
    }
    const bool held = task->state() == TaskState::Held;
    std::shared_ptr<Drive> d;
    {
        const std::lock_guard lock(driveMutex_);
        if (const auto it = drives_.find(task.get()); it != drives_.end()) {
            if (held && !it->second->parked) {
                // The model's turn is still running: the iteration's own cancel path ends it, keeping or undoing.
                task->setKeepOnStop(keepChanges);
                task->requestCancel();
                return true;
            }
            d = it->second;
            drives_.erase(it);
        }
    }
    if (held && d == nullptr) {
        task->setKeepOnStop(keepChanges);
        task->requestCancel();
        return true;
    }
    TaskOutcome outcome = d ? d->outcome : task->outcome();
    const std::optional<TaskPause> pause = task->pause();
    const std::string after = pause && pause->reason == TaskPause::Reason::Error    ? "after an error"
                              : pause && pause->reason == TaskPause::Reason::SignIn ? "while signed out"
                                                                                    : "after a usage limit";
    runner_->close(keepChanges, outcome, held ? std::string("stopped while held, and undone as one") : "stopped " + after + ", and undone as one");
    outcome.success = keepChanges;
    outcome.cancelled = !keepChanges;
    outcome.summary = d ? d->finalText : std::string();
    if (!keepChanges) {
        outcome.error = held ? std::string("stopped and undone while held") : "stopped and undone " + after;
    } else if (outcome.summary.empty()) {
        outcome.summary = fmt::format("Stopped {}; {} tool call(s) kept.", held ? std::string("while held") : after,
                                      outcome.toolCalls);
    }
    if (keepChanges) {
        outcome.persistentChanges = persistentChanges(outcome.affected);
    }
    Activity a;
    a.kind = ActivityKind::TaskFinished;
    a.title = keepChanges ? "Stopped, changes kept" : "Stopped, undone";
    a.detail = keepChanges ? outcome.summary : outcome.error;
    task->append(std::move(a));
    task->finish(std::move(outcome));
    return true;
}

void ControlPlane::cancelCurrentTask() {
    std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr) {
        return;
    }
    // Cancelling a task that waits for approval declines it; one that is Paused is stopped, undone.
    if (task->state() == TaskState::AwaitingApproval) {
        (void)runner_->reject(*task, "cancelled while awaiting approval");
        return;
    }
    if (task->state() == TaskState::Paused) {
        (void)stopCurrentTask(false);
        return;
    }
    if (task->state() == TaskState::Held) {
        (void)stopCurrentTask(false); // Stop works from a hold; the person chose to undo, or `stopCurrentTask(true)` keeps
        return;
    }
    if (!task->finished()) {
        task->requestCancel();
    }
}

std::optional<Decision> ControlPlane::pendingDecision() const { return runner_->pendingDecision(); }

bool ControlPlane::answerDecision(const std::string& id, const std::string& option, std::string* why) {
    return runner_->answerDecision(id, option, why);
}

void ControlPlane::setDecisionSink(std::function<void(const DecisionRecord&)> sink) {
    runner_->setDecisionSink(std::move(sink));
}

void ControlPlane::syncDelegations(AgentTask& task, Drive& d) {
    for (const Delegation& delegation : ledger_->delegations()) {
        if (d.announced.insert(delegation.id).second) {
            Activity a;
            a.kind = ActivityKind::DelegationStarted;
            a.title = delegation.description.empty() ? "Delegated to " + delegation.role : delegation.description;
            a.detail = "handed to the " + delegation.role + (delegation.role == kReviewerRole ? "" : " agent");
            a.agent = delegation.role;
            a.delegation = delegation.id;
            a.data = delegation.toJson();
            task.append(std::move(a));
        }
        if (delegation.state != Delegation::State::Running && d.finished.insert(delegation.id).second) {
            Activity a;
            a.kind = ActivityKind::DelegationFinished;
            a.title = delegation.description.empty() ? delegation.role + " finished" : delegation.description;
            a.detail = std::string(delegationStateName(delegation.state)) + ", " + std::to_string(delegation.toolCalls) +
                       " call(s)";
            a.success = delegation.state == Delegation::State::Completed;
            a.durationMs = (delegation.endedAt - delegation.startedAt) * 1000.0;
            a.agent = delegation.role;
            a.delegation = delegation.id;
            a.data = delegation.toJson();
            task.append(std::move(a));
        }
    }
}

json ControlPlane::liveByAgent(double orchestratorSeconds) const {
    std::map<std::string, AgentTotals> totals = ledger_->totals();
    totals[kOrchestratorRole];
    json out = json::object();
    for (auto& [role, t] : totals) {
        out[role] = json{{"toolCalls", t.toolCalls},
                         {"tokens", tokensJson(t)},
                         {"seconds", role == kOrchestratorRole ? orchestratorSeconds : t.seconds}};
    }
    return out;
}

json ControlPlane::assistantInfo() const {
    const std::shared_ptr<AgentTask> task = currentTask();
    if (task == nullptr) {
        return nullptr;
    }
    const std::optional<TaskHold> hold = task->hold();
    // ADR-2413: who is doing what. The orchestrator, then each delegated role: idle, working or held.
    const bool active = !task->finished() && task->state() != TaskState::AwaitingApproval;
    const bool held = hold.has_value() || task->state() == TaskState::Held;
    const std::vector<Delegation> delegations = ledger_->delegations();
    const auto roleEntry = [&](const std::string& role) {
        const Delegation* running = nullptr;
        for (const Delegation& d : delegations) {
            if (d.role == role && d.state == Delegation::State::Running && running == nullptr) {
                running = &d;
            }
        }
        const bool working = role == kOrchestratorRole ? active : running != nullptr;
        return json{{"role", role},
                    {"state", !working ? "idle" : held ? "held" : "working"},
                    {"delegation", running != nullptr ? json(running->id) : json(nullptr)},
                    {"step", running != nullptr ? running->toolCalls : 0},
                    {"since", running != nullptr ? json(running->startedAt) : json(nullptr)}};
    };
    json agents = json::array({roleEntry(kOrchestratorRole)});
    const std::vector<AgentRole> roles = task->assistant() == AssistantKind::Gemini ? agentRoles(ArtApps{}, gemini().agents) : agentRolesNow();
    for (const AgentRole& role : roles) {
        agents.push_back(roleEntry(role.name));
    }
    return json{{"task", {{"id", task->id()}, {"state", taskStateName(task->state())}, {"prompt", task->prompt()}}},
                {"agents", std::move(agents)},
                {"held", hold.has_value()},
                {"hold", hold ? hold->toJson() : json(nullptr)},
                {"decision", hold && hold->decision ? hold->decision->toJson() : json(nullptr)}};
}

void ControlPlane::clearHistory() {
    const std::lock_guard lock(taskMutex_);
    // The running task is kept: clearing a conversation must not orphan a worker still mutating the project.
    history_.erase(std::remove_if(history_.begin(), history_.end(),
                                  [](const std::shared_ptr<AgentTask>& t) { return t && t->finished(); }),
                   history_.end());
}

std::size_t ControlPlane::pump(double budgetMs) {
    // U-4: the show, once per frame, on the host thread. A show that opens holds a running task before its next write.
    if (runner_->taskBound()) {
        runner_->noteShow(host_->showState());
    }
    const std::size_t ran = session_->pump(budgetMs);
    endChildIfDue();
    return ran;
}

void ControlPlane::shutdown() {
    std::shared_ptr<AgentTask> running = currentTask();
    cancelCurrentTask(); // a paused task is stopped and undone: its transaction is the session's, which is closing
    // Release every worker waiting on the main thread before the engine goes away, or one will wait for a pump that
    // is never coming and take the shutdown with it.
    host_->queue().shutdown();
    // Then wait for the running task, bounded: the job body captures `this`.
    if (running && !running->finished() && running->state() != TaskState::AwaitingApproval) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
        while (!running->finished() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        if (!running->finished()) {
            log::error("ai: task {} did not stop within 15s of shutdown", running->id());
        }
    }
    // The task finishing is not the job body returning: the body still erases its drive and joins its watcher.
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
        while (bodiesInside_.load(std::memory_order_acquire) > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
    }
    const std::lock_guard lock(claudeMutex_);
    if (claude_) {
        claude_->stop(); // the child ends on quit
    }
    if (gemini_) {
        gemini_->stop();
    }
}

} // namespace avgen::ai
