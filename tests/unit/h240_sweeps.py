"""H240 sweep diagnostics. No generator or PDK required."""
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from row_sweep import run_count, save_index
from sweep_records import parse_log, sha256


class SweepRecords(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def parse(self, lines):
        log = self.root / "run.log"
        log.write_text(lines)
        return parse_log(log)

    def test_improvement_history(self):
        result = self.parse("""layout-best printed_cpp=20 row_cpp=80 vias=21 candidate=old
layout-best printed_cpp=18 row_cpp=72 vias=23 candidate=next m1_nm=820 upper_nm=135.5 elapsed_ms=52151
layout-best printed_cpp=18 row_cpp=72 vias=19 candidate=tie m1_nm=790 upper_nm=120 elapsed_ms=68500
route-result trial=23 variant=0 jobs=5 disconnected=0
""")
        events = result["improvements"]
        self.assertEqual([e["width_cpp"] for e in events], [20, 18, 18])
        self.assertEqual([e["wall_s"] for e in events], [None, 52.151, 68.5])
        self.assertEqual(events[1]["upper_nm"], 135.5)
        self.assertEqual(result["malformed"], 0)

    def test_feedback_best_is_not_publication(self):
        result = self.parse("""1.2 native-layout trial=81 source=blocks printed_cpp=35
1.3 native-layout trial=82 source=tiles printed_cpp=22
route-result trial=81 variant=3 seconds=2e-05 jobs=0 disconnected=0
route-result trial=82 variant=3 seconds=2.3E-05 jobs=25 disconnected=2 missing=p,q,
deep-route trial=81 variant=3 prior_missing=2 seconds=7 jobs=25 disconnected=2
228.62744\tfeedback-route trial=81 variant=3 step=0 option=1 prior_missing=2 prior_jobs=25 inherited=21 jobs=25 disconnected=1 accepted=0
feedback-route trial=81 variant=3 step=1 option=0 prior_missing=1 prior_jobs=25 inherited=21 jobs=24 disconnected=1 accepted=0
""")
        self.assertEqual(result["best_connected"], "24/25")
        self.assertEqual(result["best_missing"], 1)
        self.assertEqual(result["full_hits"], 0)
        self.assertEqual(result["access_accepted"], [])
        self.assertEqual(result["best"]["source"], "blocks")
        self.assertEqual(result["best"]["accepted"], 0)
        self.assertEqual(result["best"]["wall_s"], 228.62744)
        self.assertEqual(result["stages"]["screen"]["empty"], 1)
        self.assertEqual(result["stages"]["screen"]["best"]["seconds"], 2.3e-5)
        self.assertEqual(result["stages"]["screen"]["best"]["missing"], ["p", "q"])
        self.assertEqual(result["stages"]["deep"]["attempts"], 1)
        self.assertEqual(result["stages"]["feedback"]["attempts"], 2)
        self.assertEqual(result["feedback"]["improved"], 1)
        self.assertEqual(result["feedback"]["same"], 1)
        self.assertEqual(result["feedback"]["changed_jobs"], 1)

    def test_empty_incomplete_and_concurrent(self):
        empty = self.parse("route-result trial=1 variant=4 jobs=0 disconnected=0")
        self.assertIsNone(empty["best_missing"])
        self.assertEqual(empty["best_connected"], "-")
        result = self.parse("""route-result trial=1 variant=0 jobs=1 disconnected=2
route-result trial=2 variant=4 jobs=3 disconnected=2 deep-route trial=1 variant=3 seconds=1e-4 jobs=2 disconnected=0
access rejected deep-1-3 predicate=blocked
1.7 access accepted sat-2-4
async-sat-result status=0 seconds=0.1
""")
        self.assertEqual(result["malformed"], 1)
        self.assertEqual(result["best"]["stage"], "deep")
        self.assertEqual(result["full_hits"], 1)
        self.assertEqual(result["sat_solved"], 1)
        self.assertEqual(result["access_accepted"][0]["id"], "sat-2-4")
        self.assertEqual(result["first_access_wall_s"], 1.7)
        self.assertEqual(result["access_accepted"][0]["trial"], 2)
        self.assertEqual(result["access_rejects"], 1)
        self.assertEqual(result["reject_reasons"], {"blocked": 1})

    def test_width_mismatch_is_inventory_only(self):
        run = self.root / "r1"
        run.mkdir()
        candidate = dict(primary=True, file="r1/gds/x.gds2", width_nm=228, height_nm=240,
                         area_nm2=54720, geometry="test", width_match=False, lvs="correct")
        save_index(self.root, {"runs": [dict(rows=1, status="width_mismatch", candidates=[candidate])]})
        self.assertIn("x.gds2", (self.root / "candidates.tsv").read_text())
        self.assertNotIn("x.gds2", (self.root / "selection.tsv").read_text())

    def test_launch_record_and_mode(self):
        generator = self.root / "generator"
        generator.write_text("#!/bin/sh\ntest -s run.json || exit 2\necho 'H240 stack trails: 2 orders'\n")
        generator.chmod(0o700)
        cdl = self.root / "source.cdl"
        cdl.write_text(".subckt x a\n.ends x\n")
        worker = self.root / "h240_sat" / "worker.py"
        worker.parent.mkdir()
        worker.write_text("# test")
        cfg = dict(para=dict(H240_FIXED_WIDTH_NM=228), paths=dict(cdlPath="../source.cdl"))
        for mode in ("configured", "enumerate"):
            root = self.root / mode
            root.mkdir()
            (root / "source.cdl").write_bytes(cdl.read_bytes())
            args = SimpleNamespace(mode=mode, seconds=5, seed=3, index=0, generator=generator)
            result = run_count(1, cfg, args, root, "x")
            run = root / "r1"
            launch = json.loads((run / "run.json").read_text())
            self.assertEqual(launch["config_sha256"], sha256(run / "config.json"))
            self.assertEqual(launch["generator_sha256"], sha256(generator))
            self.assertEqual(launch["cdl_sha256"], sha256(cdl))
            self.assertEqual(launch["runtime_sha256"]["h240_sat/worker.py"], sha256(worker))
            self.assertEqual(launch["environment"]["STDGEN_SEED"], "3")
            para = json.loads((run / "config.json").read_text())["para"]
            for key in ("H240_ROUTE_ALTERNATIVES", "H240_KEEP_WIDTH_STEPS"):
                self.assertEqual(para.get(key), 1 if mode == "enumerate" else None)
            self.assertFalse(result["fixed_width_enforced"])
            self.assertEqual(result["log"]["single_paths"], ["H240 stack trails"])
            self.assertEqual(result["status"], "missing_primary")


if __name__ == "__main__":
    unittest.main()
