"""Build the qualified Pegasus runset for the actual routed DEF."""
import argparse
import re
import subprocess
import sys
from pathlib import Path

if not Path(__file__).with_name('configure_fixture_fill.py').is_file():
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'qualification' / 'h240'))

from configure_fixture_fill import configure


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('kit',type=Path)
    p.add_argument('routed_def',type=Path)
    p.add_argument('output',type=Path)
    p.add_argument('top')
    a=p.parse_args()
    if not re.fullmatch(r'[a-zA-Z_][a-zA-Z_0-9$]*',a.top):
        p.error('expected a simple GDS structure name')
    levels = re.findall(r'\b(?:ROUTED|FIXED|COVER|NEW)\s+M(\d+)\b', a.routed_def.read_text())
    if any(int(layer) > 5 for layer in levels):
        p.error('routing above M5 requires the project fill configuration')
    subprocess.run([sys.executable, str(Path(__file__).with_name('placement.py')), str(a.routed_def)], check=True)
    configure(a.kit/'rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a',a.output,a.routed_def,use_pr_boundary=True)
    text=a.output.read_text()
    assert text.count('layout_primary "MGEN_CONTEXT";')==1
    a.output.write_text(text.replace('layout_primary "MGEN_CONTEXT";',f'layout_primary "{a.top}";'))


if __name__ == '__main__':
    main()
