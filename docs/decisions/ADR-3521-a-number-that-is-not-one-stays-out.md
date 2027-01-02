# ADR-3521: a number that is not one stays out

Status: accepted

## Context

- A NaN sent over OSC reached a parameter. A clamp does not stop it, because no comparison with a NaN is true. It was then
  saved as `null` and read back as the default; in a whole-number parameter it is undefined behavior.
- A route's `exp` curve with an amount over about 88 divided infinity by infinity; an `scurve` with a very small amount divided
  zero by zero. With smoothing after it, the route stayed NaN for good.
- A spring with a high frequency and much damping ran off to infinity: the step of ADR-1041 is stable only while
  2a + b < 4, with a = 2 zeta w h and b = (w h)^2. The loader accepts springs past that (50 Hz with a damping of 1.5).

## Decision

- An OSC argument that is not finite is not a number (`OscMessage::number`, `hasNumber`). A direct command that has one is
  refused whole, so that its later values do not move up one place.
- `Parameter` refuses a value that is not finite after the clamp, and keeps what it has. Every base and final value is written
  there. An infinity still goes to the end of a closed range, as before.
- A curve that cannot be computed is computed another way: `exp` as e^(amount (x - 1)), `scurve` as the straight line it tends
  to. A result past the largest float stops there.
- A spring past the limit takes its damping at the end of the step. That settles for every damping the loader accepts and every
  frequency up to 50 Hz (two solvers found no exception).

**What was fine before is the same, bit for bit.** The new arithmetic runs only where the old one gave no number or ran off.
`tests/unit/test_checked_numbers.cpp` compares both, over 20 amounts and 308 springs.

## Not changed

`Parameter<int>` is set through a float. Above 2^23 (8,388,608) a float has no halves, so the rounding can be off by one, and
above 2^24 not every whole number has a float. No parameter has values near that today. One that needs them must not go
through `setBaseComponent`.
