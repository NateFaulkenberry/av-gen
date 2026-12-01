#include "api/trace_coverage.hpp"

#include "api/warning_codes.hpp"

#include <optional>
#include <string>

namespace avgen::api {

namespace {

std::optional<FindingCode> codeFor(pathtrace::Support support) {
    switch (support) {
    case pathtrace::Support::Full: return std::nullopt;
    case pathtrace::Support::Degraded: return FindingCode::TraceDegraded;
    case pathtrace::Support::Unsupported: return FindingCode::TraceUnsupported;
    case pathtrace::Support::Composited: return FindingCode::TraceComposited;
    }
    return std::nullopt;
}

} // namespace

nlohmann::json traceCoverageJson(const pathtrace::CapabilityReport& report) {
    using nlohmann::json;
    json rows = json::array();
    json findings = json::array();
    for (const pathtrace::Capability& c : report.entries) {
        const auto code = codeFor(c.support);
        rows.push_back(json{{"feature", c.feature},
                            {"support", std::string(pathtrace::supportName(c.support))},
                            {"detail", c.detail},
                            {"count", c.count},
                            {"code", code ? json(std::string(findingCode(*code).code)) : json(nullptr)}});
        if (code) {
            const FindingCodeInfo& info = findingCode(*code);
            findings.push_back(json{{"severity", std::string(findingSeverityName(info.severity))},
                                    {"code", std::string(info.code)},
                                    {"feature", c.feature},
                                    {"message", c.detail},
                                    {"count", c.count}});
        }
    }
    json caveats = json::array();
    const FindingCodeInfo& caveat = findingCode(FindingCode::TraceCaveat);
    for (const std::string& text : report.caveats) {
        caveats.push_back(text);
        findings.push_back(json{{"severity", std::string(findingSeverityName(caveat.severity))},
                                {"code", std::string(caveat.code)},
                                {"feature", nullptr},
                                {"message", text},
                                {"count", 0}});
    }
    return json{{"rows", std::move(rows)}, {"caveats", std::move(caveats)}, {"findings", std::move(findings)}};
}

} // namespace avgen::api
