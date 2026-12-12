# ADR-2531: a replay spells its instants as k over the rate

Status: accepted

## Context

ADR-2383 left a follow-up: at a non-integral rate such as 30000/1001 the film's clock spells frame k as `k / fps`, while
ADR-2239's replay (`EntityWorld::seekExact` and the signal pipeline's `runTo`) spelled its instants as `k * dt` with
`dt = 1 / fps`. Those are different doubles for about 42% of frames at 30000/1001 and 60000/1001 (and `1 / (1 / fps)` is
not `fps` there either), so a range render at an NTSC rate could land an ulp beside a render from 0.

## Decision

The engine remembers the seek grid's rate as well as its step (`Engine::setSeekFrameRate`), `SeekBudget::rate` carries it
to the entity replay, and both replays spell instant k as `k / rate`. A caller that gives no rate (tests driving
`seekExact` directly) keeps the old spelling. Integral rates are unchanged bit for bit (`k / 24.0` was already
`k / rateRound`).

## Consequences

- Test: `tests/integration/test_route_seek.cpp`, the ADR-2239 case now also plays and seeks at 30000/1001 and 24000/1001.
- Only renders at a non-integral frame rate can change, and only in the last bit of a replayed instant.
