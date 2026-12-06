#!/usr/bin/env python3
"""Name the test cases that called into the frameworks tools/gate/framework_probe.c watches (ADR-2390).

    probe-report.py PROBE.log SHARD.xml [PROBE2.log SHARD2.xml ...]

PROBE.log is what the interposer wrote for ONE process, SHARD.xml is that process's Catch2 XML report (the cases run
one after another, so a case's start is the process's start plus the durations before it). Prints each watched call
with the case(s) it fell in, then a one-line verdict: how many calls, from how many cases. Exit 0 always; the caller
decides what a non-empty list means. Times are matched to within 0.5 s, so a call at a case boundary names both
neighbours; confirm any name by running that case alone under the probe.
"""
import sys
import xml.etree.ElementTree as ET


def cases(xml_path):
    out, t = [], 0.0
    for _, el in ET.iterparse(xml_path, events=("end",)):
        if el.tag == "TestCase":
            r = el.find("OverallResult")
            d = float(r.get("durationInSeconds", "0")) if r is not None else 0.0
            out.append((el.get("name"), t, t + d))
            t += d
            el.clear()
    return out


def main(argv):
    if len(argv) < 3 or len(argv) % 2 == 0:
        print(__doc__)
        return 2
    calls, hit = 0, {}
    for log, xml in zip(argv[1::2], argv[2::2]):
        rows = [l.split() for l in open(log) if l.strip()]
        start = next((float(r[0]) for r in rows if r[2] == "PROCESS_START"), None)
        if start is None:
            print(f"{log}: no PROCESS_START line (the probe was not loaded?)")
            continue
        cs = cases(xml)
        for r in rows:
            if r[2] == "PROCESS_START":
                continue
            calls += 1
            t = float(r[0]) - start
            names = [n for n, a, b in cs if a - 0.5 <= t <= b + 0.5] or [f"(no case at +{t:.1f} s)"]
            for n in names:
                hit.setdefault(n, set()).add(r[2])
    for n, syms in sorted(hit.items()):
        print(f"{n}\t{', '.join(sorted(syms))}")
    print(f"{calls} watched call(s) from {len(hit)} case(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
