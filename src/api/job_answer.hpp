#pragma once

// ADR-3420: what an agent is told about a job. The job table keeps the whole record, and every client inside AV Gen reads
// that; an agent's connection answers job.wait and job.status with this: the record with a verdict and without its long
// lists, which `leftOut` names and session.read_answer reads.

#include <nlohmann/json.hpp>

namespace avgen::api {

// {jobRan (true, false, or null while it runs: only whether the job itself ran to its end), checked?, problems: {count,
// worst: [text]}, notJudged?, numbers, files: {count, first: [path]}}. The problems are in order of how much they matter and
// `count` is all of them, alike ones (the same warning about many routes) as one. Of a rehearsal, problems also has
// `playing`: how many are about the playing, which come before every warning about the scene.
[[nodiscard]] nlohmann::json jobVerdict(const nlohmann::json& record);

// ADR-3456: messages that differ only in their numbers and names, as one line with how many there are. Others as they are.
[[nodiscard]] nlohmann::json alikeAsOne(const nlohmann::json& messages);

// The envelope of a job.* call that answers one record (`JobRecord::toJson()`), made short. Any other envelope as it is.
[[nodiscard]] nlohmann::json agentJobAnswer(nlohmann::json envelope);

// An envelope as the compact JSON an agent reads. A job's comes in the order it is read in: the summary, the verdict, what
// was found, and the job's own details last. Any other as `dump` writes it.
[[nodiscard]] std::string agentJson(const nlohmann::json& envelope);

} // namespace avgen::api
