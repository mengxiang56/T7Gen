"""Configure 001.13a Pegasus fill for the H240 routing fixture."""
import argparse
import re
from pathlib import Path
from fixture_names import TOP


def configure(deck, output, routed_def=None, *, m0_only=False, use_pr_boundary=False, top=TOP):
    text = deck.read_text()
    for field, old, new in [('layout_path', 'GDSFILENAME', 'context.gds'),
                            ('layout_primary', 'TOPCELLNAME', top)]:
        text, count = re.subn(rf'^{field} "{old}";', f'{field} "{new}";', text, flags=re.M)
        if count != 1:
            raise ValueError(f'unexpected {field} definition in {deck}')
    keep = {'FILL_LONGSHAPE', 'FILL_DM0', 'FILL_DM1', 'FILL_DM2', 'FILL_DM3', 'FILL_DM4'}
    # M5 is the highest signal layer allowed by route_fixture.tcl. Fill it
    # when used; track definitions and library via definitions are not wires.
    if routed_def is not None and re.search(r'\b(?:ROUTED|FIXED|COVER|NEW)\s+M5\b',
                                             routed_def.read_text()):
        keep.add('FILL_DM5')
    if m0_only:
        keep = {'FILL_LONGSHAPE', 'FILL_DM0'}

    def option(match):
        return match[0] if match[1] in keep else '//' + match[0]

    marker = '/* SWITCH DEFINITION END */'
    switches, rest = text.split(marker)
    if use_pr_boundary:
        old = '//#define UseprBoundary '
        if switches.count(old) != 1:
            raise ValueError('unexpected Pegasus prBoundary option')
        switches = switches.replace(old, '#define UseprBoundary ')
    enabled = set(re.findall(r'^#define (\w+)', switches, re.M))
    if not keep.issubset(enabled):
        raise ValueError('required dummy-metal fill options missing')
    switches = re.sub(r'^#define (FILL_\w+|FULL_CHIP|WITH_SEALRING)\b', option, switches, flags=re.M)
    output.write_text(switches + marker + rest)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('deck', type=Path)
    parser.add_argument('output', type=Path, default=Path('fill.pvl'), nargs='?')
    parser.add_argument('--routed-def', type=Path)
    args = parser.parse_args()
    configure(args.deck, args.output, args.routed_def)
