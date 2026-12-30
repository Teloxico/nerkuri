"""Exercise local-only paths inside disposable working directories."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

EXE = str(Path(sys.argv.pop(1)).resolve())


class MonitorCLI(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.cwd = Path(temp.name)

    def invoke(self, *args, ok=True):
        p = subprocess.run([EXE, *args], capture_output=True, cwd=self.cwd, timeout=25)
        self.assertEqual(p.returncode == 0, ok, args)
        return p.stdout

    def test_rejects_ambiguous_arguments_before_starting(self):
        for args in [("--interval", "--no-db"), ("--interval", "3ms"),
                     ("--interval", "0"), ("--report", "--no-db"),
                     ("--export", "." ,"--no-db"), ("--export", "--json"),
                     ("--json", "--report", "."), ("--no-anonymize",)]:
            self.invoke(*args, ok=False)
        self.assertEqual(list(self.cwd.iterdir()), [])

    def test_snapshot_and_shared_report(self):
        snapshot = json.loads(self.invoke("--json", "--no-db", "--no-gpu"))
        self.assertIn("cpu", snapshot)
        self.assertEqual(snapshot["gpu_count"], 0)
        self.assertEqual(snapshot["gpu_adapters"], [])
        self.assertNotIn("observed_tcp_by_pid", snapshot)
        self.assertEqual(list(self.cwd.iterdir()), [])
        self.invoke("--report", ".", "--no-gpu")
        expected = self.cwd / "resource_issue_1.md"
        self.assertEqual(list(self.cwd.iterdir()), [expected])
        report = expected.read_text(encoding="utf8")
        self.assertIn("## Issue codes", report)
        self.assertIn("## Latest incident trigger", report)
        for marker in ["hostname", "kernel", "ip address", "processes", "serial", "gateway", "network interfaces"]:
            self.assertNotIn(marker, report.lower())


if __name__ == "__main__":
    unittest.main()
