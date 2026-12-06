#!/usr/bin/env python3
"""List the slowest cases of a Catch2 log taken with `-d yes` (or `--durations yes`).

    tools/gate/slowest.py LOG [LOG ...] [-n 20] [--min-seconds 1.0]

Catch2 prints one `<seconds> s: <name>` line per case (and per section of a case) at the end of a console run.
A section is part of its case, so the percentages are shares of the listed entries, not of wall time. This reads those lines from one or more logs (a sharded run has one log per shard), merges
them, and prints the N slowest with the share of the total they account for. It reads text only and takes no lock.

Exit status: 0 when at least one duration line was found, 1 when none was (the run did not pass `-d yes`, or it
crashed before the end -- a log with no durations is a finding, not an empty list).
"""
import argparse
import re
import sys

LINE = re.compile(r"^\s*(\d+(?:\.\d+)?) s: (.+?)\s*$")


def read(path):
    out = []
    with open(path, errors="replace") as fh:
        for raw in fh:
            m = LINE.match(raw)
            if m:
                out.append((float(m.group(1)), m.group(2)))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("logs", nargs="+")
    ap.add_argument("-n", type=int, default=20)
    ap.add_argument("--min-seconds", type=float, default=0.0)
    args = ap.parse_args()
    rows = []
    for p in args.logs:
        rows += read(p)
    if not rows:
        print("no duration lines found: was the run taken with `-d yes`? did it reach the end?", file=sys.stderr)
        return 1
    rows.sort(key=lambda r: -r[0])
    total = sum(r[0] for r in rows)
    print(f"{len(rows)} timed entries (cases, and sections of cases, as Catch2 lists them), {total:.1f} s in all; the {min(args.n, len(rows))} slowest:")
    shown = 0.0
    for sec, name in rows[: args.n]:
        if sec < args.min_seconds:
            break
        shown += sec
        print(f"{sec:9.3f} s  {100 * sec / total:5.1f}%  {name}")
    print(f"{shown:9.1f} s  {100 * shown / total:5.1f}%  (the {min(args.n, len(rows))} above)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
