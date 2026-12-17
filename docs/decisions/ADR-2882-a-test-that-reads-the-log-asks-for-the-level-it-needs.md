# ADR-2882: a test that reads the log asks for the level it needs

Status: accepted (2026-12-17), eng/engine-followups-1217

## Context

`an overflowing pool withholds the newest spawns, says so, ...` (ADR-2393) passed alone and failed in the full GPU suite on its
`'withheld'` log line. It pushed an `ostream_sink` (level warn) onto the default logger and read it back. Six GPU test files
call `log::init(log::Level::Error)` in a static initialiser; `log::init` replaces the process's default logger and sets its
level, so in the full binary the default logger drops every warning before it reaches any sink. Run alone, no such file is
reached first and the logger keeps spdlog's default (info). The same holds for the lab's `saturated` pool test, which reads a
warning the same way.

## Decision

`tests/support/log_capture.hpp`: `avgen::test::LogCapture` pushes a capturing sink, lowers the default logger's level to the one
asked for (never raises it), and on destruction removes its own sink (not "the last sink") and restores the level, so a failed
`REQUIRE` cannot leak either. Both warning-reading pool tests use it.

## Consequences

The two tests no longer depend on which test files were linked in before them or which ran first. Product code is unchanged.
