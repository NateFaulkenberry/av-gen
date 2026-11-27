#include "ui/session/operator_session.hpp"

#include "api/version.hpp"

#include <cstdlib>

namespace avgen::ui::session {

std::filesystem::path defaultProjectsFolder(const std::filesystem::path& home) {
    if (home.empty()) {
        return {};
    }
    return (home / "Documents" / std::string(kDefaultProjectsFolderName)).lexically_normal();
}

std::filesystem::path defaultProjectsFolder() {
    const char* home = std::getenv("HOME");
    return home != nullptr && home[0] != '\0' ? defaultProjectsFolder(std::filesystem::path(home))
                                               : std::filesystem::path{};
}

Result<std::filesystem::path> ensureFolder(const std::filesystem::path& folder) {
    if (folder.empty()) {
        return fail("there is no default projects folder (no home folder)");
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec || !std::filesystem::is_directory(folder, ec)) {
        return fail("cannot make the folder " + folder.string());
    }
    return folder;
}

api::SessionOptions operatorSessionOptions(const OperatorRoots& roots) {
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, std::string(kOperatorClientName), api::kEngineVersion};
    o.policy = api::HostPolicy::Live;
    o.permissions.openProjectFolder = true;
    o.permissions.readRoots = roots.readRoots;
    if (!roots.projectsFolder.empty()) {
        o.permissions.writeRoots.push_back(roots.projectsFolder);
    }
    o.permissions.subprocess = roots.subprocess;
    o.permissions.liveControl = roots.liveControl;
    return o;
}

Result<std::unique_ptr<OperatorSession>> OperatorSession::create(api::Host& host, app::Engine& engine,
                                                                 app::EditSystem& edits, api::SessionOptions options) {
    auto made = api::Session::create(std::move(options), host);
    if (!made) {
        return std::unexpected(made.error());
    }
    std::unique_ptr<OperatorSession> out(new OperatorSession());
    out->session_ = std::move(*made);
    out->sink_ = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, out->session_->transactionSink());
    if (auto r = out->session_->setTransactionSink(out->sink_.get()); !r) {
        return std::unexpected(r.error());
    }
    return out;
}

OperatorSession::~OperatorSession() {
    if (session_) {
        session_->close();
        (void)session_->setTransactionSink(nullptr);
    }
}

} // namespace avgen::ui::session
