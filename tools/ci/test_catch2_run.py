#!/usr/bin/env python3
"""A shard that never ends is stopped, named and reported; stopping it never ends the run without results."""
import argparse
import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import catch2_run  # noqa: E402

# A stand-in for a test binary: writes an XML report it never closes, then either ends or sleeps and ignores SIGTERM.
STUCK = """#!/bin/bash
for a in "$@"; do case "$a" in xml::out=*) out="${a#xml::out=}";; esac; done
printf '<Catch2TestRun><TestCase name="first"/><TestCase name="a &quot;film&quot; is written">' > "$out"
case "$*" in *stuck*) trap '' TERM; for i in $(seq 1 600); do sleep 0.1; done;; esac
exit 0
"""


class StuckShard(unittest.TestCase):
    def run_two(self):
        with tempfile.TemporaryDirectory() as d:
            binary = Path(d) / "fake"
            binary.write_text(STUCK)
            binary.chmod(0o755)
            args = argparse.Namespace(binary=str(binary), out=str(Path(d) / "out"), tmp_base=d + "/t", seed=1, cwd=None,
                                      timeout_min=0.03)
            said = io.StringIO()
            with contextlib.redirect_stdout(said), mock.patch.object(catch2_run, "GRACE_S", 1), \
                    mock.patch.object(catch2_run.time, "sleep", lambda _s: real_sleep(0.05)):
                results = catch2_run.run_shards(args, [{"args": ["fine"]}, {"args": ["stuck"]}])
            return results, said.getvalue()

    def check(self, results, said):
        self.assertEqual([r["timed_out"] for r in results], [False, True])
        self.assertEqual(results[0]["returncode"], 0)
        self.assertNotEqual(results[1]["returncode"], 0)
        self.assertIn('shard 1 ran out of time in: a "film" is written', said)

    def test_a_stuck_shard_is_named_and_stopped(self):
        with mock.patch.object(catch2_run, "record_stacks", lambda *_a: None):
            self.check(*self.run_two())

    def test_a_refused_group_signal_does_not_end_the_run(self):
        def refused(_pid, _sig):
            raise PermissionError(1, "Operation not permitted")
        with mock.patch.object(catch2_run, "record_stacks", lambda *_a: None), mock.patch.object(os, "killpg", refused):
            self.check(*self.run_two())


real_sleep = catch2_run.time.sleep
if __name__ == "__main__":
    unittest.main()
