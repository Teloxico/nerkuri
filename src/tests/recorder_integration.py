"""Black-box tests. All data and credentials belong to temporary test vaults."""
import csv
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import tempfile
import unittest

EXE = str(Path(sys.argv.pop(1)).resolve())
PW = b"test journal fixture only\n"


class Recorder(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.vault = self.root / "private \u00e9 ; label"
        self.db = self.vault / "archive.db"
        self.pin = self.invoke("init", "--password-stdin", password=PW)["pin"]
        self.assertRegex(self.pin, r"^[0-9a-f]{96}$")

    def cmd(self, action, *args):
        base = [EXE, action, "--vault", str(self.vault)]
        if action != "init":
            base += ["--pin", self.pin]
        return base + list(map(str, args))

    def invoke(self, *args, password=b"", ok=True):
        p = subprocess.run(self.cmd(*args), input=password, capture_output=True,
                           cwd=self.root, timeout=45)
        self.assertNotIn(PW.strip(), p.stderr + p.stdout)
        self.assertNotIn(os.fsencode(self.root), p.stderr)
        if ok:
            self.assertEqual(p.returncode, 0, p.stderr)
            return dict(line.split("=", 1) for line in p.stdout.decode().splitlines() if "=" in line)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertEqual(p.stdout, b"")
        self.assertTrue(p.stderr)

    def export(self, name, fmt="jsonl", *args, password=PW, ok=True):
        path = self.root / name
        result = self.invoke("export", "--password-stdin", "--format", fmt,
                             "--output", path, *args, password=password, ok=ok)
        self.assertEqual(list(self.root.glob(".rm-export-*")), [])
        if ok:
            if os.name == "posix":
                self.assertEqual(path.stat().st_mode & 0o077, 0)
            with path.open(encoding="utf-8", newline="") as f:
                rows = list(csv.DictReader(f)) if fmt == "csv" else [json.loads(x) for x in f]
            self.assertEqual(int(result["rows"]), len(rows))
            return rows

    def receipt(self):
        value = self.invoke("verify")["receipt"]
        self.assertTrue(re.fullmatch(r"[0-9]+:[0-9a-f]{96}", value))
        return value

    def record(self, *args):
        return self.invoke("record", "--duration-ms", 380, "--metrics", "memory", *args)

    def test_locked_recording_and_export(self):
        key = self.vault / "reader.key"
        offline = key.rename(self.root / "offline")
        result = self.record()
        self.assertEqual(self.receipt(), result["receipt"])
        self.export("absent", ok=False)
        offline.rename(key)
        self.export("wrong", password=b"incorrect test credential\n", ok=False)
        for name in ("absent", "wrong"):
            self.assertFalse((self.root / name).exists())
        rows = self.export("all.jsonl")
        self.assertGreater(len(rows), 0)
        self.assertEqual(len(rows), int(result["rows"]))
        self.assertEqual({row["group"] for row in rows}, {"memory"})
        self.assertEqual(len(self.export("all.csv", "csv")), len(rows))
        original = (self.root / "all.csv").read_bytes()
        self.export("all.csv", "csv", ok=False)
        self.assertEqual((self.root / "all.csv").read_bytes(), original)

    def test_refuses_linked_wal(self):
        original = self.record()["receipt"]
        alias = self.vault / "archive.db-wal"
        # A vault key already has valid owner-only permissions. Only the
        # extra link should disqualify the file as a SQLite sidecar.
        key = self.vault / "reader.key"
        original_key = key.read_bytes()
        os.link(key, alias)
        self.invoke("verify", ok=False)
        self.invoke("record", "--duration-ms", 200, ok=False)
        self.assertTrue(alias.samefile(key))
        self.assertEqual(key.read_bytes(), original_key)
        alias.unlink()
        self.assertEqual(self.receipt(), original)

    def test_rollback_and_modified_batch(self):
        first = self.record()["receipt"]
        snapshot = self.db.read_bytes()
        latest = self.record()["receipt"]
        self.assertNotEqual(first, latest)
        self.db.write_bytes(snapshot)
        self.assertEqual(self.receipt(), first)
        self.invoke("verify", "--expect", latest, ok=False)
        conn = sqlite3.connect(self.db)
        try:
            with conn:
                conn.execute("UPDATE batches SET payload=zeroblob(length(payload)) WHERE seq=1")
        finally:
            conn.close()
        self.invoke("verify", ok=False)
        self.export("invalid", ok=False)
        self.assertFalse((self.root / "invalid").exists())


if __name__ == "__main__":
    unittest.main()
