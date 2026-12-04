"""Prepare a new routing run from a physical placement and release forced NOBCM slots."""
import argparse
import json
from pathlib import Path
import re
import shutil

from routed_neighbor_report import positions
from library_placement_checks import TapFlanks, guard_released_slots, retile_reported_auto_taps


def release_requested_fillers(geometry, probe, current, wanted):
    slots = {(x, y): (i, master, orient) for i, (master, x, y, orient) in wanted.items()
             if i.startswith('q_') and master.startswith('FILL1NOBCM')}
    by_origin = {(x, y): (i, m, orient) for i, (m, x, y, orient) in current.items()}
    released = {}
    kept = {}
    for (x, y), (requested, master, orient) in slots.items():
        guard = next(((gx, by_origin[gx, y]) for gx in (x, x-114)
                      if (gx, y) in by_origin and by_origin[gx, y][0].startswith('integration_guard_')
                      and by_origin[gx, y][1]=='FILL2BWP240H8P57PDSVT'), None)
        if guard:
            gx, (guard_name, actual, rotated) = guard
            kept[requested] = dict(requested=requested, master=master, orient=orient, x=x, y=y,
                                   actual=actual, placed_orient=rotated, guard=guard_name, guard_x=gx)
            continue
        if (x, y) not in by_origin:
            raise ValueError(f'review actual filler geometry at {requested} ({x}, {y})')
        inst, actual, rotated = by_origin[x, y]
        if not re.fullmatch(r'FILL1(?:NOBCM)?BWP\w+', actual):
            raise ValueError(f'{requested}: unexpected master in one-site slot: {actual}')
        released[inst] = dict(requested=requested, master=master, orient=orient,
                              actual=actual, x=x, y=y, placed_orient=rotated)
    # Timing-free physical probes can change master in swap_well_taps. Preserve the
    # actual DEF master and every signal binding in the new Verilog.
    probe = re.sub(r'^(\S+) (q_\d+_\d+) ', lambda m: current.get(m[2], (m[1],))[0]+' '+m[2]+' ', probe, flags=re.M)
    for i in released:
        geometry, count = re.subn(r'^- '+re.escape(i)+r' \S+ [^;]*;\n', '', geometry, flags=re.M)
        if count != 1:
            raise ValueError(f'missing component {i}')
        if i.startswith('q_'):
            probe, count = re.subn(r'^\S+ '+re.escape(i)+r' \(\);\n', '', probe, flags=re.M)
            if count != 1:
                raise ValueError(f'expected an unconnected physical filler: {i}')
    geometry = re.sub(r'^COMPONENTS (\d+) ;', lambda m: f'COMPONENTS {int(m[1])-len(released)} ;', geometry, flags=re.M)
    return geometry, probe, released | kept


def prepare(source, requested_def, output, leaves, tap_report=None, od_check=None):
    current = positions(source/'fixture.def')
    wanted = positions(requested_def)
    geometry = re.sub(r'^NETS \d+ ;.*?^END NETS\n', '', (source/'fixture.def').read_text(), flags=re.M|re.S)
    probe = (source/'probe.v').read_text()
    geometry, probe, released = release_requested_fillers(geometry, probe, current, wanted)
    repairs = {}
    od_changes = []
    if released or tap_report or od_check:
        library = TapFlanks(leaves)
        geometry = guard_released_slots(geometry, released, library, current)
        if od_check:
            from retile_od_gaps import retile
            geometry, od_changes = retile(geometry, current, library, od_check)
        if tap_report:
            geometry, repairs = retile_reported_auto_taps(geometry, tap_report, library, current)
    output.mkdir(parents=True, exist_ok=False)
    if od_changes:
        (output/'od-repairs.json').write_text(json.dumps(od_changes, indent=2)+'\n')
    if repairs:
        (output/'tap-repairs.json').write_text(json.dumps(repairs, indent=2)+'\n')
    (output/'frozen-placement.def').write_text(geometry)
    (output/'probe.v').write_text(probe)
    (output/'released-fillers.json').write_text(json.dumps(released, indent=2)+'\n')
    (output/'qualification.tcl').write_text((source/'qualification.tcl').read_text()+'\nset library_integration 1\n')
    shutil.copyfile(source/'plan.json',output/'plan.json')


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for arg in ('source','requested_def','output','leaves'):
        parser.add_argument(arg,type=Path)
    parser.add_argument('--tap-report', type=Path, help='repair diagnosed automatic taps and verify the new placement again')
    parser.add_argument('--od-check', type=Path, help='matching Calibre context check of the source placement; rerun all checks after retile')
    args=parser.parse_args()
    prepare(args.source,args.requested_def,args.output,args.leaves,args.tap_report,args.od_check)
