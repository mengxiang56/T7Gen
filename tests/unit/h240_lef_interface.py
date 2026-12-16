"""Port provenance checks for custom H240 abstracts."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'runtime' / 'h240_lef'))
from prepare_routed_fixture import logical_interface


KIT = os.getenv('T7GEN_TEST_H240_KIT', os.getenv('MGEN_TEST_H240_KIT'))


class CustomInterface(unittest.TestCase):
    @unittest.skipUnless(KIT, 'requires installed T7Gen and H240 kit')
    def test_export_from_selected_record(self):
        fixture = ROOT / 'tests' / 'fixtures' / 'h240_nand2'
        cfg = json.loads((fixture / 'nand2.json').read_text())
        cfg['paths'].update(cdlPath=str(fixture / 'nand2.cdl'),
                            h240LefKit=str(Path(KIT).resolve()),
                            h240PoweredVerilog='powered ports.v')
        module = ('module T7GEN_NAND2 (A1, A2, ZN, VDD, VSS, VPP, VBB);\n'
                  'input A1, A2; output ZN; inout VDD, VSS, VPP, VBB;\nendmodule\n')
        for good in (True, False):
            with self.subTest(good=good), tempfile.TemporaryDirectory() as directory:
                d = Path(directory)
                (d / 'cell.json').write_text(json.dumps(cfg))
                (d / 'powered ports.v').write_text(module if good else module.replace('ZN', 'Q'))
                p = subprocess.run([ROOT / 'bin' / 'T7Gen', 'cell.json', '0'], cwd=d,
                                   capture_output=True, text=True, timeout=30)
                self.assertTrue((d / 'T7GEN_NAND2.gds2').is_file(), p.stderr)
                lef = d / 'T7GEN_NAND2.lef'
                if good:
                    self.assertEqual(p.returncode, 0, p.stderr)
                    self.assertRegex(lef.read_text(), r'PIN ZN\s+DIRECTION OUTPUT')
                else:
                    self.assertNotEqual(p.returncode, 0)
                    self.assertIn('module header differ', p.stderr)
                    self.assertFalse(lef.exists())

    def test_interface(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cdl = root / 'input.cdl'
            verilog = root / 'ports.v'
            cdl.write_text('.SUBCKT mac_slice a z\n+ VDD VSS\n.ENDS\n')
            module = ('module mac_slice (z, a, VDD, VSS);\n'
                      '  input a; output z; // output old;\n'
                      '  inout VDD, VSS;\nendmodule\n')

            def read(text):
                verilog.write_text(text)
                return logical_interface(root, 'mac_slice', cdl, powered_verilog=verilog)

            self.assertEqual(read(module), {'a': 'INPUT', 'z': 'OUTPUT', 'VDD': 'INOUT', 'VSS': 'INOUT'})
            # T7Gen passes the ordered ports of the selected CDL record directly.
            self.assertEqual(list(logical_interface(root, 'mac_slice', None,
                             ['z', 'a', 'VSS', 'VDD'], verilog).items()),
                             [('z', 'OUTPUT'), ('a', 'INPUT'), ('VSS', 'INOUT'), ('VDD', 'INOUT')])
            with self.assertRaisesRegex(ValueError, 'module header differ'):
                logical_interface(root, 'mac_slice', None, ['z', 'a', 'VSS'], verilog)
            for bad in (module.replace('mac_slice', 'unknown'), module + module,
                        module.replace('(z, a', '(a, a'), module.replace('output z;', ''),
                        module.replace('input a;', 'input a; output a;')):
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    read(bad)


if __name__ == '__main__':
    unittest.main()
