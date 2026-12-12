#!/usr/bin/env python3
"""Run inside the Docker build environment; no real Docker commands are issued."""
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest


SCRIPT = Path(os.environ.get("HOGAN_GUARD_SCRIPT", Path(__file__).resolve().parents[1] / "scripts/guard-campaign-disk.sh"))


class GuardTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.launcher = subprocess.Popen(["/bin/sleep", "30"])
        self.guard = None
        self.stub("sudo", 'test "$1" = -n\nshift\nexec "$@"')
        self.stub("du", 'printf "%s\\tdata\\n" "$GUARD_TEST_TOTAL"\nexit "$GUARD_TEST_SCAN_STATUS"')
        self.stub("df", 'printf "Filesystem Blocks Used Available Use Mounted\\nmock 999999999 0 %s 0 /data\\n" "$GUARD_TEST_FREE"')
        self.stub("docker", 'printf "%s\\n" "$*" > "$GUARD_TEST_STOP"')

    def stub(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
        path.chmod(0o755)

    def start(self, total="8", scan_status="0", free="100000000"):
        env = dict(os.environ, PATH=str(self.bin) + ":" + os.environ["PATH"],
                   GUARD_TEST_TOTAL=total, GUARD_TEST_SCAN_STATUS=scan_status,
                   GUARD_TEST_FREE=free, GUARD_TEST_STOP=str(self.root / "stopped"),
                   DIRECT_REPRO_EVIDENCE_MAX_BYTES="1048576",
                   DIRECT_REPRO_MIN_FREE_KIB="1000",
                   DIRECT_REPRO_GUARD_INTERVAL_SECONDS="0.02")
        self.guard = subprocess.Popen(["bash", str(SCRIPT), str(self.root),
                                       str(self.launcher.pid), "test-campaign"], env=env,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def tearDown(self):
        for proc in (self.guard, self.launcher):
            if proc is not None:
                if proc.poll() is None:
                    proc.terminate()
                proc.communicate(timeout=3)
        self.tmp.cleanup()

    def test_partial_scan_continues(self):
        self.start(scan_status="1")
        log = self.root / "disk-guard.log"
        deadline = time.monotonic() + 3
        while not log.exists() and self.guard.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertIsNone(self.guard.poll(), "a partial du scan killed the watchdog")
        self.assertIn("scan_status=1", log.read_text())
        self.assertFalse((self.root / "stopped").exists())
        self.assertIsNone(self.launcher.poll())
        self.launcher.terminate()
        self.launcher.wait(timeout=3)
        self.guard.communicate(timeout=3)
        self.assertEqual(self.guard.returncode, 0)

    def stopped(self, expected_status, expected_code):
        _, errors = self.guard.communicate(timeout=3)
        self.assertEqual(self.guard.returncode, expected_code, errors.decode())
        self.assertEqual(self.launcher.wait(timeout=3), -signal.SIGTERM)
        self.assertEqual((self.root / "stopped").read_text(), "rm -f test-campaign\n")
        self.assertIn("RESULT=" + expected_status, (self.root / "status").read_text())

    def test_missing_size_stops_campaign(self):
        self.start(total="unknown", scan_status="1")
        self.stopped("DISK_GUARD_ERROR", 1)

    def test_missing_free_space_stops_campaign(self):
        self.start(free="unknown")
        self.stopped("DISK_GUARD_ERROR", 1)

    def test_evidence_limit_stops_campaign(self):
        self.start(total="2048")
        self.stopped("DISK_GUARD", 0)

    def test_free_space_limit_stops_campaign(self):
        self.start(free="500")
        self.stopped("DISK_GUARD", 0)


if __name__ == "__main__":
    unittest.main()
