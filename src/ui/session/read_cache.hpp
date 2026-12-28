#pragma once

// `ReadCache`: Session reads keyed on revisions (ADR-2266; plan sections 5.3 and 8 rule 4).
//
// A panel asks for a read every frame it is drawn; the cache answers from memory and calls the engine only when the
// answer can have changed:
//
//   Refetch::OnScene     structure (the outline, node kinds): refetched when `revisions.scene` moves
//   Refetch::OnProject   values (a node's facts, a parameter): refetched when `revisions.project` moves, debounced by
//                        250 ms so a drag elsewhere does not re-read every frame
//   Refetch::OnOpen      facts that change only with the project (its asset catalogue): refetched on another project
//   Refetch::Watched     OnProject, and again every `watchInterval`: light reads of state that can change with no
//                        revision moving (whether a live input has set the project's song aside)
//
// Another project open (the GENERATION moves) drops every entry: a value from the last project is wrong and
// plausible, which is worse than none. While a refetch is in flight the stale value is still returned, marked stale.
// The calls go through the client like any other (heavy reads are deferred by the client).
//
// UI thread only.

#include "ui/session/session_client.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace avgen::ui::session {

enum class Refetch : std::uint8_t { OnScene, OnProject, OnOpen, Watched };

struct RevisionKey {
    std::uint64_t generation = 0; // the open project (studio store's `session.generation`)
    std::uint64_t project = 0;
    std::uint64_t scene = 0;
    friend bool operator==(const RevisionKey&, const RevisionKey&) = default;
};

class ReadCache {
public:
    using Clock = std::chrono::steady_clock;
    struct Options {
        std::chrono::milliseconds valuesDebounce{250};
        std::chrono::milliseconds watchInterval{500};
        std::size_t capacity = 256;
    };

    struct Read {
        const nlohmann::json* value = nullptr; // the last successful result, or null
        bool fresh = false;                    // valid for the current revisions
        bool pending = false;                  // a fetch is in flight
        std::uint64_t serial = 0;              // moves each time a new result lands
        std::optional<ai::ToolError> error;    // the last fetch's refusal (the value, if any, is older)
    };

    ReadCache(SessionClient& client, Options options);
    explicit ReadCache(SessionClient& client) : ReadCache(client, Options{}) {}

    // Once per frame: the revisions the poller last saw, and the time.
    void update(const RevisionKey& key, Clock::time_point now);
    // The cached answer, fetching when it is missing or stale (and not debounced). Never blocks.
    Read read(const ToolId& tool, const nlohmann::json& args, Refetch rule);
    void clear();

    [[nodiscard]] std::size_t size() const { return entries_.size(); }
    [[nodiscard]] std::uint64_t fetches() const { return fetches_; }
    [[nodiscard]] const RevisionKey& key() const { return key_; }

private:
    struct Entry {
        std::optional<nlohmann::json> value;
        RevisionKey fetchedFor;
        bool pending = false;
        std::optional<ai::ToolError> error;
        std::optional<RevisionKey> failedFor; // a refused read is not retried until the revisions move
        std::uint64_t lastUsed = 0;
        std::uint64_t serial = 0;
        Clock::time_point askedAt{};
    };
    [[nodiscard]] bool stale(const Entry& e, Refetch rule) const;
    void evictIfFull();

    SessionClient* client_;
    Options options_;
    RevisionKey key_;
    Clock::time_point now_{};
    Clock::time_point projectMovedAt_{};
    std::uint64_t use_ = 0;
    std::uint64_t fetches_ = 0;
    std::map<std::string, Entry, std::less<>> entries_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace avgen::ui::session
