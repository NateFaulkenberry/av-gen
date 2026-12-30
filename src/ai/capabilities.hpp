#pragma once

// The capability registry (ADR-094, spec §24, §54).
//
// ## Why this is generated rather than written
//
// §24 asks for a machine-readable registry of what AV Gen supports, and adds: *"This registry is
// the source of truth used to construct tool definitions. Do not duplicate tool descriptions in
// several unrelated places."*
//
// The literal reading -- author capabilities, generate tools from them -- would put every tool's
// name, description and schema in a data table and its behaviour in a function, and the two would
// drift the first time somebody edited one. The intent is single-sourcing, so the dependency is
// inverted: a tool's definition is the source of truth, and the capability document is *derived*
// from the registry. Editing `engine_tools.cpp` updates both, and there is no second copy to
// forget.
//
// ## The half that is not derived, and why it matters more
//
// A registry built only from the tools would answer "what can you do" and never "what does this
// engine have that you cannot reach". That second answer is what §54 is about: where an operation
// cannot yet be safely exposed, *say so* rather than papering over it. So the domain records below
// are authored, and several of them exist specifically to report absence -- terrain, water,
// entity creation and deletion, navigation -- each with the reason and the smallest engine
// abstraction that would be needed.
//
// An agent that knows a thing is unavailable stops trying to do it and says so to the user. An
// agent that does not know finds a plausible-looking parameter and produces a change nobody asked
// for.

#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

namespace avgen::app {
class Engine;
} // namespace avgen::app

namespace avgen::ai {

struct DomainCapability {
    std::string id;
    std::string title;
    std::string description;
    bool available = true;
    std::string unavailableReason; // why, and what would be needed -- never just "no"
};

// The authored half: one record per engine domain, whether or not it has tools.
[[nodiscard]] const std::vector<DomainCapability>& domainCapabilities();

// The whole document: domains, their availability, and the tools each one actually has, folded
// together from the registry. `engine` is probed for the things that are only knowable at runtime
// (is there a composition, is audio loaded, is there a light rig).
[[nodiscard]] nlohmann::json capabilityDocument(const ToolRegistry& registry,
                                                const app::Engine& engine);

// capability.list's answer. With no `domain`: the document with each domain's operations as names, under `reads`
// and `edits` (the descriptions are in tools/list already, and with them the document outgrew one reply). With a
// `domain`: only that domain, its operations whole. Null when `domain` names none.
[[nodiscard]] nlohmann::json capabilityAnswer(const ToolRegistry& registry, const app::Engine& engine,
                                              const std::string& domain);

// One page of that document: as many of its domains from `offset` as keep it inside `budget` characters (at least one),
// `offset` and `nextOffset` (null on the last page), and `moreDomains`, the ids the later pages hold, so that whoever
// reads one page knows what else there is. Everything beside the domains is on the first page only. A build with more
// tools gets a second page, never an answer over one reply.
inline constexpr std::size_t kCapabilityPageChars = 22'500;
[[nodiscard]] nlohmann::json capabilityPage(nlohmann::json document, std::size_t offset,
                                            std::size_t budget = kCapabilityPageChars);

} // namespace avgen::ai
