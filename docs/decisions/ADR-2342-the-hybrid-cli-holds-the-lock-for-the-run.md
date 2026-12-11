# ADR-2342: `avgen --hybrid` holds the GPU lock for the whole run

- Status: Accepted (2026-12-02), eng/hybrid-rt-h7 (113's follow-up to ADR-2341)
- Supersedes: ADR-2256's point 3 (the lock let go around each frame's trace)
- Code: `app/hybrid_cli.{hpp,cpp}`

## Decision

- `avgen --hybrid` takes the machine's GPU lock before the device and keeps it until the run ends, the CPU traces
  included. It no longer releases the lock before a frame's trace and takes it back for the raster.
- This is the rule an API hybrid job already follows (ADR-2341). A heavy CPU trace is lock-worthy work: the
  programme runs the CPU suite under the lock and counts timing only below load 8. A lock let go per frame would
  also requeue the run behind the whole ADR-2300 FIFO once a frame.
- Under `tools/gpu-lock.sh` (the standing rule for every GPU run) the wrapper's lock was held throughout anyway, so
  nothing changes there. The change is for anyone who runs `--hybrid` bare.
- If GPU idle time during a trace ever matters, that is a separate lock lane with its own ADR.
