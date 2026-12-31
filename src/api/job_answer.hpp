#pragma once

// ADR-3420: what an agent is told about a job. The job table keeps the whole record, and every client inside AV Gen reads
// that; an agent's connection answers job.wait and job.status with this: the record with a verdict and without its long
// lists, which `leftOut` names and session.read_answer reads.

#include <nlohmann/json.hpp>

namespace avgen::api {

// {worked (null while it runs), checked?, problems: {count, worst: [text]}, numbers, files: {count, first: [path]}}.
// The problems are in order of how much they matter; `count` is all of them.
[[nodiscard]] nlohmann::json jobVerdict(const nlohmann::json& record);

// The envelope of a job.* call that answers one record (`JobRecord::toJson()`), made short. Any other envelope as it is.
[[nodiscard]] nlohmann::json agentJobAnswer(nlohmann::json envelope);

} // namespace avgen::api
