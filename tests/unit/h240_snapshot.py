"""Exercise the installed CLI, including corrupt and context-mismatched snapshots."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests/fixtures/h240_nand2"


class CandidateSnapshot(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        shutil.copy(FIXTURE / "nand2.cdl", self.work)
        self.config = json.loads((FIXTURE / "nand2.json").read_text())
        self.config["para"]["H240_SECONDS"] = 10

    def invoke(self, *, command_prefix=(), **options):
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("T7GEN_", "STDGEN_", "MGEN_"))}
        env.update(T7GEN_SEED="1", T7GEN_LAYOUT_WORKERS="1", T7GEN_ROUTE_THREADS="1")
        env.update(options)
        (self.work / "config.json").write_text(json.dumps(self.config))
        return subprocess.run([*command_prefix, ROOT / "bin/T7Gen", "config.json", "0"], cwd=self.work,
                              capture_output=True, env=env, text=True, timeout=20)

    def test_legacy_settings_and_precedence(self):
        run = self.invoke(MGEN_SNAPSHOT_DIR="legacy", STDGEN_SEED="9")
        self.assertEqual(run.returncode, 0, run.stderr)
        snapshot, = (self.work / "legacy").glob("*.json")
        env = json.loads(snapshot.read_bytes())["environment"]
        self.assertEqual(env["T7GEN_SEED"], "1")
        self.assertNotIn("STDGEN_SEED", env)
        self.assertIn("verified single-row", self.invoke(MGEN_RECHECK=snapshot).stdout)
        self.assertEqual(self.invoke(T7GEN_SNAPSHOT_DIR="new", MGEN_SNAPSHOT_DIR="old").returncode, 0)
        self.assertTrue((self.work / "new").exists())
        self.assertFalse((self.work / "old").exists())

    def test_single_and_identity(self):
        plain = self.invoke()
        self.assertEqual(plain.returncode, 0, plain.stderr)
        self.assertFalse((self.work / "snapshots").exists())
        self.assertTrue((self.work / "T7GEN_NAND2.gds2").stat().st_size)
        self.assertEqual(self.invoke(T7GEN_SNAPSHOT_DIR="snapshots").returncode, 0)
        snapshot, = (self.work / "snapshots").glob("*.json")
        self.assertIn("verified single-row", self.invoke(T7GEN_RECHECK=snapshot).stdout)
        cdl = self.work / "nand2.cdl"
        cdl.write_text(cdl.read_text().replace("mid", "internal"))
        self.assertNotEqual(self.invoke(T7GEN_RECHECK=snapshot).returncode, 0)
        shutil.copy(FIXTURE / "nand2.cdl", self.work)
        self.config["para"]["H240_SECONDS"] += 1
        self.assertNotEqual(self.invoke(T7GEN_RECHECK=snapshot).returncode, 0)
        snapshot.write_bytes(snapshot.read_bytes()[:-1])
        self.assertIn("SHA-256", self.invoke(T7GEN_RECHECK=snapshot).stderr)

    @unittest.skipUnless(shutil.which("prlimit"), "requires Linux prlimit")
    def test_interrupted_publish(self):
        self.config["para"]["NUM_ROWS"] = 2
        directory = self.work / "snapshots"
        interrupted = self.invoke(command_prefix=("prlimit", "--core=0", "--fsize=512", "--"),
                                  T7GEN_SNAPSHOT_DIR=directory)
        self.assertEqual(interrupted.returncode, -signal.SIGXFSZ, interrupted.stderr)
        partial, = directory.glob(".pending-*")
        self.assertEqual(partial.stat().st_size, 512)
        self.assertFalse(list(directory.glob("*.json")))
        self.assertNotEqual(self.invoke(T7GEN_RECHECK=partial).returncode, 0)
        # A retry can publish and verify complete objects alongside an orphan.
        self.invoke(T7GEN_SNAPSHOT_DIR=directory)
        published = list(directory.glob("*.json"))
        self.assertTrue(published)
        self.assertEqual(self.invoke(T7GEN_RECHECK=published[0]).returncode, 0)

    def test_partial_forest(self):
        self.config["para"]["NUM_ROWS"] = 2
        capture = self.invoke(T7GEN_SNAPSHOT_DIR="snapshots")
        files = sorted((self.work / "snapshots").glob("*.json"))
        self.assertTrue(files, capture.stderr)
        snapshot = next(f for f in files if json.loads(f.read_bytes())["resources"]["missing"])
        self.assertIn("snapshot verified", self.invoke(T7GEN_RECHECK=snapshot).stdout)
        retry = self.invoke(T7GEN_RECHECK=snapshot, T7GEN_RETRY_MS="100", T7GEN_SNAPSHOT_DIR="retry")
        self.assertEqual(retry.returncode, 0, retry.stderr)
        child, = (self.work / "retry").glob("*.json")
        self.assertEqual(json.loads(child.read_bytes())["parent"], snapshot.stem)
        self.assertIn("snapshot verified", self.invoke(T7GEN_RECHECK=child).stdout)

        # Rehash modified records to exercise semantic checks past the digest gate.
        for field, change in [
            ("metal cap", lambda j: j["input"].update(cap=3)),
            ("technology", lambda j: j["input"].update(technology="other")),
            ("coordinate", lambda j: j["placement"]["n"][0].update(x=-2)),
            ("forest", lambda j: j["routes"].pop()),
            ("access", lambda j: j["prepared"]["jobs"].pop()),
            ("owners", lambda j: j["resources"].update(occupied=None)),
        ]:
            with self.subTest(field=field):
                record = json.loads(snapshot.read_bytes())
                change(record)
                data = json.dumps(record).encode()
                bad = self.work / (hashlib.sha256(data).hexdigest() + ".json")
                bad.write_bytes(data)
                result = self.invoke(T7GEN_RECHECK=bad)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("snapshot mismatch", result.stderr)


if __name__ == "__main__":
    unittest.main()
