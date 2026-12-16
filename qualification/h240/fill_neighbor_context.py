"""Add Pegasus metal fill to one routed coupon and run the matching cell-level Calibre deck."""
import argparse
from pathlib import Path
import subprocess
from catalog_settings import CatalogSettings

from check_layout import check
from configure_fixture_fill import configure
from fixture_drc_input import flatten
from fixture_names import fixture_top


def run(kit, routed, output, previous):
    top = fixture_top(routed.parent)
    source = previous if previous else routed/'routed/context.gds'
    if not source.is_file():
        raise FileNotFoundError(source)
    output.mkdir(parents=True, exist_ok=False)
    work = output/'pegasus'
    work.mkdir()
    (work/'context.gds').symlink_to(source.resolve())
    configure(kit/'rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a', work/'fill.pvl',
              routed/'routed.def', m0_only=previous is not None, use_pr_boundary=True, top=top)
    with (work/'fill.log').open('wb') as log:
        subprocess.run(CatalogSettings.load().fill_command(), cwd=work,
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    flatten(source, output/'context.gds', work/'BEOL.gds', top_name=top)
    return check(kit.resolve(), output.resolve(), (output/'checks').resolve(), 'context', top)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('kit', 'routed_job', 'output'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--add-m0-to', type=Path, metavar='FILLED_GDS',
                        help='add only dummy M0 to a previously filled stream as a controlled comparison')
    args = parser.parse_args()
    raise SystemExit(run(args.kit, args.routed_job, args.output, args.add_m0_to))
