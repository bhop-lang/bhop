#!/usr/bin/env python3
"""Harmless safety checks; never launch a compiler or weaken limit verification.

Run: python3 tools/test_run_bounded.py
Unsupported hosts must refuse before a side-effect marker can be created.
Capable hosts additionally exercise output/status and timeout/group cleanup.
"""
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest

from run_bounded import LimitsUnavailable, run_bounded, verify_address_space_limit


class RunnerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            verify_address_space_limit()
            cls.capable = True
        except LimitsUnavailable:
            cls.capable = False

    def test_refusal_precedes_command_side_effects(self):
        if self.capable:
            self.skipTest("hard limits available; refusal path not applicable")
        with tempfile.TemporaryDirectory() as tmp:
            marker = pathlib.Path(tmp) / "launched"
            command = [sys.executable,
                       str(pathlib.Path(__file__).with_name("run_bounded.py")), "--",
                       sys.executable, "-c",
                       "import pathlib,sys; pathlib.Path(sys.argv[1]).touch()", str(marker)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 125, result)
            self.assertIn("refusing to launch", result.stderr)
            self.assertFalse(marker.exists())

    def require_limits(self):
        if not self.capable:
            self.skipTest("hard RLIMIT_AS unavailable; no workload launched")

    def test_status_and_output(self):
        self.require_limits()
        result = run_bounded([sys.executable, "-c",
                              "import sys; print('out'); print('err', file=sys.stderr); sys.exit(7)"],
                             memory_mib=256, cpu_seconds=2, wall_seconds=5)
        self.assertEqual(result["returncode"], 7)
        self.assertFalse(result["timed_out"])
        self.assertEqual(result["stdout"], "out\n")
        self.assertEqual(result["stderr"], "err\n")

    def test_timeout_kills_descendants(self):
        self.require_limits()
        with tempfile.TemporaryDirectory() as tmp:
            marker = pathlib.Path(tmp) / "survived"
            child = ("import pathlib,sys,time; time.sleep(3); "
                     "pathlib.Path(sys.argv[1]).touch()")
            parent = ("import subprocess,sys,time; "
                      "subprocess.Popen([sys.executable,'-c',sys.argv[1],sys.argv[2]]); "
                      "print('spawned',flush=True); time.sleep(10)")
            result = run_bounded([sys.executable, "-c", parent, child, str(marker)],
                                 memory_mib=256, cpu_seconds=2, wall_seconds=1)
            self.assertTrue(result["timed_out"])
            self.assertIn("spawned", result["stdout"])
            time.sleep(3)
            self.assertFalse(marker.exists(), "descendant survived the process-group kill")


if __name__ == "__main__":
    unittest.main()
