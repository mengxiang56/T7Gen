"""Names shared by T7DRC generation, measurement and archived fixture replay."""
import re

TOP = 'T7GEN_CONTEXT'
ROUTE_MARKERS = ('T7GEN_ROUTE_MARKER\t', 'STDGEN_ROUTE_MARKER\t')


def fixture_top(group):
    # A resumed group runs its original Tcl and Verilog. Determine the expected
    # name from that template, never from the report being checked.
    template = group / 'surround.tcl'
    if not template.exists():
        return TOP
    names = re.findall(r'^set init_top_cell (\S+)[ \t]*$', template.read_text(), re.M)
    if len(names) != 1 or names[0] not in (TOP, 'MGEN_CONTEXT'):
        raise ValueError(f'Unexpected fixture top in {template}')
    return names[0]


if __name__ == '__main__':
    from pathlib import Path
    print(fixture_top(Path.cwd()))
