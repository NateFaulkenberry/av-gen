# ADR-3450: The usage share is read per window

Status: accepted. Amends ADR-2450.

## Context

The Claude usage bar never filled. Claude Code 2.1.357 sends the shares in `rate_limit_info.unifiedWindows`, one entry per
window (`five_hour`, `seven_day`), and no top-level `utilization`, which is all that was read. ADR-2450 took the weekly share
from a `seven_day*` report only.

## Decision

- A report's share is its top-level `utilization` (the older shape), else that of the window `rateLimitType` names. Both
  windows are kept; the account's usage file already holds the raw record.
- The meter shows the named window, or the weekly one when that is what warns or refuses. The tooltip gives both with their
  reset times.
- The weekly share of an iteration, and the weekly guard, read the `seven_day` window whichever window the report names.
- A window whose reset time has passed has no share. A missing, odd or out-of-range value (outside 0..1) is unknown.

Antigravity's usage has no windows and reads as before.
