#pragma once

// The answer to one Session call, as Studio's project surfaces read it (ADR-2272). ImGui-free.
//
// The Session's envelope is `{success, result?, error?: {code, message, recovery?, details?}}` (ai::ToolResult::
// toJson). The codes are the wire names (`CONFLICT`, `PERMISSION_DENIED`, ...), kept as strings: the UI reads what
// the engine sends and never has a second enum of its own to drift.

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>

namespace avgen::ui::studio {

struct ToolError {
    std::string code;     // the wire name, e.g. "CONFLICT"
    std::string message;
    std::string recovery; // what to do instead; empty when the engine gave none
    nlohmann::json details = nullptr; // null, or {path, pointer, field, findings, retryAfterMs, ...}

    // The `details.path` the engine named, or "".
    [[nodiscard]] std::string detailPath() const {
        if (details.is_object()) {
            if (const auto it = details.find("path"); it != details.end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
        return {};
    }
    [[nodiscard]] bool is(const char* wire) const { return code == wire; }
};

struct CallOutcome {
    nlohmann::json result = nlohmann::json::object();
    std::optional<ToolError> error;

    [[nodiscard]] bool ok() const { return !error.has_value(); }

    [[nodiscard]] static CallOutcome success(nlohmann::json result = nlohmann::json::object()) {
        CallOutcome o;
        o.result = std::move(result);
        return o;
    }
    [[nodiscard]] static CallOutcome failure(std::string code, std::string message, std::string recovery = {},
                                             nlohmann::json details = nullptr) {
        CallOutcome o;
        o.error = ToolError{std::move(code), std::move(message), std::move(recovery), std::move(details)};
        return o;
    }
    // From the Session's envelope. Anything that is not one reads as an INTERNAL failure saying so, never as a
    // success.
    [[nodiscard]] static CallOutcome fromEnvelope(const nlohmann::json& envelope) {
        if (!envelope.is_object() || !envelope.contains("success") || !envelope.at("success").is_boolean()) {
            return failure("INTERNAL", "the engine's answer was not a tool result");
        }
        if (envelope.at("success").get<bool>()) {
            return success(envelope.value("result", nlohmann::json::object()));
        }
        const nlohmann::json e = envelope.value("error", nlohmann::json::object());
        return failure(e.value("code", std::string("INTERNAL")), e.value("message", std::string("the call failed")),
                       e.value("recovery", std::string{}), e.value("details", nlohmann::json(nullptr)));
    }
};

} // namespace avgen::ui::studio
