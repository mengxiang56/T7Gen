"""Regression tests for replay of gate-invalid (but measured) H240 fixtures."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

H240 = Path(__file__).resolve().parents[2]/'qualification/h240'
sys.path.insert(0, str(H240))
try:
    import full_catalog
    from fixture_names import TOP, ROUTE_MARKERS, fixture_top
    from catalog_flow import repair
finally:
    sys.path.pop(0)


class FixtureNames(unittest.TestCase):
    def test_fixture_identity(self):
        self.assertEqual(fixture_top(H240), TOP)
        self.assertEqual(TOP, 'T7GEN_CONTEXT')
        with TemporaryDirectory() as tmp:
            group = Path(tmp)
            script = group/'surround.tcl'
            script.write_text('set init_top_cell MGEN_CONTEXT\n')
            self.assertEqual(fixture_top(group), 'MGEN_CONTEXT')
            for lines in ('set init_top_cell unrelated', script.read_text() + 'set init_top_cell ' + TOP):
                script.write_text(lines)
                with self.assertRaises(ValueError):
                    fixture_top(group)

    def test_route_marker_format(self):
        for prefix in ('T7GEN', 'STDGEN'):
            self.assertTrue(f'{prefix}_ROUTE_MARKER\tGeometry'.startswith(ROUTE_MARKERS))
            self.assertFalse(f'{prefix}_ROUTE_MARKERS 1'.startswith(ROUTE_MARKERS))


class Geometry:
    def outline(self, master, orient):
        width = 1368 if master == 'TAPCELL' else 228
        return None, width, 480

    def conflicts(self, placed, target):
        left = placed['q_0_0'][1] < placed['q_0_1'][1]
        face = 'left' if left else 'right'
        if 'guard_final_q_0_1_' + face in placed:
            return []
        return [dict(tap='q_0_1', master=target, side=face, gap_nm=0)]


class GuardTest(unittest.TestCase):
    def inputs(self, left, obstacle='FILLER_1'):
        filler = 'FILL2BWP240H8P57PDSVT'
        far = 'right' if left else 'left'
        placed = {
            'q_0_0': ('dut', 228 if left else 1824, 0, 'N'),
            'q_0_1': ('TAPCELL', 456, 0, 'N'),
            'guard_q_0_1_' + far: (filler, 1824 if left else 228, 0, 'N'),
            obstacle: (filler, 2052 if left else 0, 0, 'N'),
        }
        text = 'COMPONENTS 4 ;\n'
        for i, (m, x, y, o) in placed.items():
            text += f'- {i} {m} + SOURCE DIST + PLACED ( {x} {y} ) {o} ;\n'
        return text + 'END COMPONENTS\n', placed

    def test_mirrored_guards_preserve_dut_and_tap_phase(self):
        for left in (True, False):
            with self.subTest(left=left):
                text, placed = self.inputs(left)
                fixed, edits = repair.shift_taps(text, placed, Geometry(), 'dut')
                self.assertEqual(edits[0]['dx'], 228 if left else -228)
                self.assertEqual(placed['q_0_1'][1], 456)
                self.assertIn(text.splitlines()[1], fixed)
                self.assertIn('COMPONENTS 4 ;', fixed)
                self.assertEqual(fixed.count('\n- '), 4)
                self.assertNotIn('FILLER_1', fixed)
                self.assertIn('guard_final_q_0_1_', fixed)
                self.assertIn(f'TAPCELL + SOURCE DIST + PLACED ( {684 if left else 228} 0 ) N', fixed)

    def test_never_displace_a_request_or_another_welltap(self):
        for name in ('q_1_1', 'WELLTAP_1', 'guard_other'):
            with self.assertRaisesRegex(ValueError, 'Cannot move'):
                repair.shift_taps(*self.inputs(True, name), Geometry(), 'dut')

    def test_missing_opposite_guard_is_fatal(self):
        text, placed = self.inputs(True)
        del placed['guard_q_0_1_right']
        with self.assertRaisesRegex(ValueError, 'Missing opposite'):
            repair.shift_taps(text, placed, Geometry(), 'dut')

    def test_fixed_or_partial_filler_is_not_free_space(self):
        text, placed = self.inputs(True)
        with self.assertRaises(ValueError):
            repair.shift_taps(text.replace('PLACED', 'FIXED'), placed, Geometry(), 'dut')
        master, x, y, orient = placed['FILLER_1']
        placed['FILLER_1'] = master, x + 114, y, orient
        with self.assertRaisesRegex(ValueError, 'Insufficient'):
            repair.shift_taps(text, placed, Geometry(), 'dut')


class ReplayTest(unittest.TestCase):
    def setUp(self):
        folder = TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.base = self.root/'main/place-0000'
        self.base.mkdir(parents=True)
        self.child = self.root/'main-replay/place-0000'
        self.child.mkdir(parents=True)
        (self.base/'selected').write_text(str(self.child))
        self.ok = dict(checkPlace=True, verifyWellTap=0, checkFiller=0, tap_flanks=[],
                       connectivity=True, bad_nets=[], nets=2, routed_expected=2, dm0=True, checks=7277)

    def test_welltap_rollback_requires_a_verified_parent(self):
        for d, meta in [(self.child, dict(self.ok, verifyWellTap=1)), (self.base, self.ok)]:
            (d/'library-integration.json').write_text(json.dumps(meta))
        with patch.dict(sys.modules, recover=Mock()):
            with self.assertRaises(ValueError):
                repair.repair(self.base)
            (self.base/'complete').touch()
            repair.repair(self.base)
        self.assertEqual((self.base/'selected').read_text(), str(self.base))

    def test_no_relaxed_checks(self):
        for key, bad in dict(checkPlace=False, checkFiller=1, verifyWellTap=1, tap_flanks=[1],
                             connectivity=False, bad_nets=['n'], nets=1, dm0=False, checks=7276).items():
            with self.subTest(key=key):
                self.assertFalse(repair.viable(dict(self.ok, **{key: bad})))

    def test_resume_skips_only_valid_three_stage_results(self):
        (self.root/'top').write_text('dut')
        dest = self.root/'measured/main-place-0000'
        dest.mkdir(parents=True)
        lib = SimpleNamespace(run=SimpleNamespace(PLAN=self.root), RAW=self.root, jobs=lambda: [self.base])
        for stage in ('placed', 'filled', 'routed', 'clean'):
            with self.subTest(stage=stage):
                meta = dict(path=str(self.child), placed_gate=stage!='placed', filled_gate=stage!='filled')
                extra = dict(routed_gate=stage!='routed', routed_physical=0)
                (dest/'job.json').write_text(json.dumps(meta))
                (dest/'three.json').write_text(json.dumps(extra))
                lib.process = Mock()
                analyze = Mock()
                collect = Mock()
                collect.collect.side_effect = StopIteration
                with patch.object(full_catalog, 'load_module', side_effect=[analyze, collect]):
                    with self.assertRaises(StopIteration):
                        full_catalog.measure_all(lib, 1)
                self.assertEqual(lib.process.call_count, int(stage!='clean'))
                self.assertEqual(analyze.analyze_job.call_count, int(stage!='clean'))
                for name in ('three.json', 'job.json'):
                    self.assertEqual((dest/name).exists(), stage=='clean')
                    if stage!='clean':
                        self.assertTrue((dest/('rejected-'+name)).is_file())


if __name__ == '__main__':
    unittest.main()
