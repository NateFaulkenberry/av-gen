# ADR-2176: a session and its jobs are named beyond the process; the client is who it said it was

- Status: Accepted (2026-11-26), eng/engine-api-api3 (API level 3, phase B; 04-job-result-lifecycle.md P2-a,
  clean-room S8 finding 4)
- Code: `api/session.{hpp,cpp}` (`uid()`, `sessionUid`, `client()` under a lock, `identifyClient`), `api/jobs.{hpp,cpp}`
  (`JobTable::setIdPrefix`), `api/jsonrpc_server.cpp` (both `initialize`s name the client; `session.uid` in the
  answer), `api/render_tools.cpp` (a capture's staging folder is named by the job's number)
- Tests: `tests/unit/test_api_jobs.cpp`, `tests/unit/test_api_serve.cpp` (`[adr2176]`)

## Context

`job-N` restarted at 1 in every session and process, and `Session::id()` is a per-process counter, so once results
outlive the session (ADR-2177) two processes' `job-1` collide in any index. And `session.info.client` reported
`{name: "json-rpc", version: ""}` though `initialize` had been given a name: the adapter echoed it in its own answer
and never told the session.

## Decision

1. `Session::uid()` is `s-<UTC start, yyyymmddThhmmssZ>-<pid>-<per-process id>`: unique across sessions in a process
   (the id), across processes (the pid, and the second), with no random source (`core/rng.hpp` bans one). It is in
   `session.info`, `initialize`'s `session`, and every job's provenance.
2. Job ids are `<uid>/job-N`. The field stays a string, so no `job.*` input changes; `job.status` on another
   session's id is `NOT_FOUND` with "output.list finds results from other sessions" as recovery.
3. `initialize`'s `clientInfo {name, version}` names the session's client (`identifyClient`); the kind is the
   transport's and never changes. `client()` returns a copy under a lock (the adapter writes from its reader thread).

## Consequences

- A client that parsed `job-N` must not (migration notes). Ids are longer.
