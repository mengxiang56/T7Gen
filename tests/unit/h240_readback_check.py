"""Synthetic extraction and isolation fixtures on the 0.5 nm grid. No PDK required."""
from pathlib import Path
import sys
import tempfile
import unittest

import klayout.db as db

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from h240_readback import check, geometry_frontier, packing_rank, row_packing, same_circuit


def fixture(path, ref=False, filler=None, disconnected=False, upper=0):
    layout = db.Layout()
    layout.dbu = 0.0005
    cell = layout.create_cell("FILL3BWP240H8P57PDSVT" if ref else "x")

    def box(layer, dt, *bounds):
        cell.shapes(layout.layer(layer, dt)).insert(db.Box(*bounds))

    def label(dt, net, x, y):
        cell.shapes(layout.layer(202, dt)).insert(db.Text(net, db.Trans(x, y)))

    width = 684 if filler else 342
    box(108, 0, 0, 0, width, 480)
    box(3, 0, 0, 240, width, 480)
    for x in range(171, width, 342):
        for dx in (-114, 0, 114):
            box(17, 0, x + dx - 8, 16, x + dx + 8, 464)
        for y in (64, 340):
            if filler == "single" and y == 64 and x == 513:
                box(206, 28, x - 8, y, x + 8, y + 76)
                continue
            box(6, 0, x - 122, y, x + 122, y + 76)
            for dx in (-114, 114):
                box(206, 28, x + dx - 8, y, x + dx + 8, y + 76)
            for dx in (-50, 50):
                box(84, 0, x + dx - 8, y, x + dx + 8, y + 76)
    if filler == "edge":
        box(17, 11, 342, 0, 366, 16)
    if filler == "contact":
        box(84, 2, 502, 230, 524, 250)
    if not ref:
        box(84, 0, 113, 100, 129, 380)
        box(84, 2, 160, 230, 182, 250)
        for net, x, y in (("A", 171, 240), ("Z", 121, 100), ("VDD", 221, 380), ("VSS", 221, 100)):
            if not (disconnected and net == "A"):
                box(179, 270 if net == "A" else 250, x - 4, y - 4, x + 4, y + 4)
            box(180, 255, x - 10, y - 10, x + 10, y + 10)
            if net != "A" or not upper:
                label(180, net, x, y)
        if upper:
            # The gate pin must travel across M3/M4 to a remote M1 label.
            # Separately extend VDD to M3 without joining the signal path.
            far = 171 if upper == 3 else 281
            for x, y in ((171, 240), (far, 320), (221, 380)):
                for layer, dt in ((31, 255), (51, 250), (32, 255), (52, 290)):
                    box(layer, dt, x - 6, y - 6, x + 6, y + 6)
                if y != 320:
                    box(159, 250, x - 4, y - 4, x + 4, y + 4)
            box(33, 316, 215, 374, 227, 386)
            if upper == 3:
                box(33, 315, 165, 234, 177, 326)
            else:
                box(33, 315, 165, 234, 177, 286)
                box(33, 316, 275, 274, 287, 326)
                for x in (171, 281):
                    box(53, 330, x - 4, 276, x + 4, 284)
                box(34, 330, 165, 274, 287, 286)
            label(31, "A", far, 320)
        label(2, "VBB", 50, 0)
        label(3, "VPP", 50, 480)
    layout.write(str(path))


class Readback(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.cdl = root / "cell.cdl"
        self.stream = root / "cell.gds"
        self.ref = root / "ref.gds"
        self.cdl.write_text(""".subckt x A Z
+ VDD VSS VBB VPP
M1 Z A VDD VPP pch_svt_mac L=8n nfin=2
M2 VSS A Z VBB / nch_svt_mac l=8e-9 nfin=2
.ends x
""")
        fixture(self.ref, ref=True)

    def test_device_matching_and_broken_gate(self):
        fixture(self.stream)
        self.assertTrue(check(self.stream, self.cdl, 1)["strict"])
        self.assertFalse(check(self.stream, self.cdl, 2)["electrical"])
        fixture(self.stream, disconnected=True)
        self.assertFalse(check(self.stream, self.cdl, 1)["electrical"])

    def test_packing_excludes_boundaries_and_inactive_sites(self):
        fixture(self.stream)
        full = check(self.stream, self.cdl, 1)["packing"]
        self.assertEqual((full["capacity"], full["utilization"]), (2, 1.0))
        fixture(self.stream, filler="pair")
        data = check(self.stream, self.cdl, 1)["packing"]
        self.assertEqual((data["capacity"], data["occupied"], data["vacant"]), (8, 2, 6))
        self.assertEqual(data["per_row"][0], dict(row=0, n=1, p=1, useful_cpp=1,
                         empty_columns=3, break_sites=0, slack_sites=6))

    def test_area_rank_across_row_counts(self):
        def sample(rows, cpp):
            sites = [dict(x_nm=85.5, pol=pol, row=r) for pol in "np" for r in range(rows)]
            return dict(packing=row_packing(sites, rows, cpp), row_load=[2]*rows, floating=0)
        self.assertLess(packing_rank(sample(4, 35)), packing_rank(sample(8, 18)))
        self.assertGreater(packing_rank(sample(4, 37)), packing_rank(sample(8, 18)))

    def test_geometry_tradeoff(self):
        def result(path, area, low, high, vias):
            return dict(path=path, packing=dict(row_cpp=area, per_row=[dict(useful_cpp=4, break_sites=0)]),
                        m1_nm=low, m2_nm=high, via_count=vias, floating=0)
        a = result("dense", 8, 8, 4, 3)
        b = result("low", 8, 13, 0, 6)
        c = result("wide", 9, 4, 0, 2)
        d = result("dominated", 9, 13, 1, 1)
        self.assertLess(packing_rank(b), packing_rank(a))
        self.assertLess(packing_rank(a), packing_rank(c))
        self.assertLess(packing_rank(dict(a, via_count=2)), packing_rank(a))
        self.assertEqual(geometry_frontier([a, b, c, d]), ["dense", "low", "wide"])
        self.assertEqual(geometry_frontier([]), [])

    def test_short_row_never_earns_a_bonus_for_an_extra_break(self):
        def rank(split_second):
            sites = [dict(row=r, pol=p, x_nm=85.5 + 57 * (x + 2 * int(
                p == "p" and (not r or split_second) and x >= 5)))
                     for r in range(2) for p in "np" for x in range(10)]
            return packing_rank(dict(packing=row_packing(sites, 2, 14), floating=0))
        self.assertLess(rank(False), rank(True))

    def test_packing_charges_only_minimum_gap_per_break(self):
        sites = [dict(x_nm=85.5+57*x, pol=pol, row=r)
                 for r, xs in enumerate(((0, 4), (2, 3))) for x in xs for pol in "np"]
        data = row_packing(sites, 2, 7)
        self.assertEqual(data["useful_spread"], 2)
        self.assertEqual([r["slack_sites"] for r in data["per_row"]], [2, 6])
        self.assertIsNone(row_packing([], 1, 2))
        sites[0]["x_nm"] += 1
        self.assertIsNone(row_packing(sites, 2, 7))

    def test_fill_attribution_preserves_raw_floating(self):
        for filler, count, category in (("pair", 2, "isolated_fill3"), ("edge", 2, "isolated_fill3_peripheral_cpo"),
                                        ("single", 1, "single_side_review"), ("contact", 2, "review")):
            with self.subTest(filler=filler):
                fixture(self.stream, filler=filler)
                result = check(self.stream, self.cdl, 1, self.ref)
                self.assertTrue(result["electrical"])
                self.assertFalse(result["strict"])
                self.assertEqual(result["floating"], count)
                self.assertEqual(result["attribution"]["counts"], {category: count})
                if count == 1:
                    self.assertTrue(result["floating_sites"][0]["opposite_pode"])

    def test_upper_layers_and_vias(self):
        for cap in (3, 4):
            fixture(self.stream, upper=cap)
            self.assertFalse(check(self.stream, self.cdl, max_metal_layer=cap-1)["electrical"])
            result = check(self.stream, self.cdl, max_metal_layer=cap)
            self.assertTrue(result["strict"])
            self.assertEqual(result["highest_signal_metal"], cap)
            self.assertEqual(result["highest_supply_metal"], 3)
            self.assertEqual(result["m3_nm_by_role"]["supply"], 6)
        layout = db.Layout()
        layout.read(str(self.stream))
        layout.top_cell().shapes(layout.layer(34, 330)).clear()
        layout.write(str(self.stream))
        broken = check(self.stream, self.cdl, max_metal_layer=4)
        self.assertEqual(broken["upper_broken_vias"], 2)
        self.assertFalse(broken["electrical"])

    def test_parallel_fingers_and_terminal_roles(self):
        ports = {"A", "Z", "VSS"}
        expected = [("n", "A", "Z", "inner")] * 2 + [("n", "A", "inner", "VSS")]
        actual = [("n", "A", "VSS", "u")] + [("n", "A", "u", "Z")] * 2
        self.assertTrue(same_circuit(actual, expected, ports))
        self.assertFalse(same_circuit(actual[1:], expected, ports))
        actual[1] = ("n", "Z", "u", "A")
        self.assertFalse(same_circuit(actual, expected, ports))


if __name__ == "__main__":
    unittest.main()
