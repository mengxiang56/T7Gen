"""Evaluate an H240 fixture from its final placement, routing and filled Calibre database."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re

from library_placement_checks import TapFlanks
from fixture_names import fixture_top
from qualification_report import bbox, result, verify_stream, VOLTAGE_NOTICE
from routed_neighbor_report import check_routes, positions

OD_RULES = ('H240.OD.S.1.10', 'H240.OD.S.29')


def last_count(pattern, text):
    matches = re.findall(pattern, text)
    if not matches:
        raise ValueError('missing check in EDA output: ' + pattern)
    return int(matches[-1])


def selected_fillers(job, placed):
    by_origin = {(x, y): (inst, master, orient) for inst, (master, x, y, orient) in placed.items()}
    selections = []
    for slot in json.loads((job / 'released-fillers.json').read_text()).values():
        origin = (slot.get('guard_x', slot['x']), slot['y'])
        inst, actual, orient = by_origin.get(origin, ('', '', ''))
        if 'guard' in slot:
            valid = inst == slot['guard'] and actual == 'FILL2BWP240H8P57PDSVT'
        else:
            valid = bool(re.fullmatch(r'FILL1(?:NOBCM)?BWP\w+', actual)) and orient == slot['orient']
        selections.append(dict(**slot, selected=actual, instance=inst, final_orient=orient, valid_slot=valid))
    return selections


def audit(job, filled, fill_work, geometry, target, deck):
    placed = positions(job / 'routed.def')
    if not any(master == target for master, x, y, orient in placed.values()):
        raise ValueError(f'{target} is absent from {job}')
    verify_stream(job / 'routed.gds', placed)
    routes = check_routes(job)
    report = (job / 'placement.rpt').read_text()
    log = (job / 'fixture.log').read_text()
    placement_ok = '## No violations found ##' in report
    unplaced = last_count(r'Number of Unplaced Instances = (\d+)', report)
    tap_count = last_count(r'Finished verifyWellTap, (\d+) violations found', log)
    filler_gaps = last_count(r'Total number of gaps found:\s*(\d+)', log)
    tap_flanks = geometry.conflicts(placed, target)
    selections = selected_fillers(job, placed)

    switches = (fill_work / 'fill.pvl').read_text().split('/* SWITCH DEFINITION END */')[0]
    for switch in ('FILL_DM0', 'UseprBoundary'):
        if not re.search(r'^#define\s+' + switch + r'\b', switches, re.M):
            raise ValueError('missing fill option ' + switch)
    if 'Pegasus finished normally' not in (fill_work / 'fill.log').read_text():
        raise ValueError('incomplete fill')

    drc = filled / 'checks/context'
    units, markers = result(drc, fixture_top(job.parent), deck)
    rules = dict(re.findall(r'^RULECHECK (\S+)\s+\.+ TOTAL Result Count =\s*(\d+)',
                            (drc / 'DRC.rep').read_text(), re.M))
    if units != 20000 or len(rules) != 7277:
        raise ValueError('unexpected H240 rule coverage')
    od = {rule: int(rules[rule]) for rule in OD_RULES}
    od_locations = [dict(rule=rule, box=str(bbox(shape)), count=count)
                    for (rule, shape), count in markers.items() if rule in od]
    counts = Counter()
    for (rule, shape), count in markers.items():
        counts[rule] += count
    violations = sum(counts.values()) - counts[VOLTAGE_NOTICE]
    physical_fail = (violations or tap_count or tap_flanks or filler_gaps or not placement_ok
                     or not routes['connectivity'] or routes['bad_nets'] or routes['router_drc'] != 0)
    incomplete = unplaced or any(not slot['valid_slot'] for slot in selections)
    code = 1 if physical_fail else (3 if incomplete else 0)
    return dict(exit_code=code, counts=counts, physical_markers=violations, od=od,
                od_locations=od_locations, marker_units_per_um=units, tap_flanks=tap_flanks,
                verifyWellTap=tap_count, checkFiller=filler_gaps, checkPlace=placement_ok, unplaced=unplaced,
                filler_selection=selections, dm0=True, checks=len(rules), **routes)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('job', 'filled', 'fill_work', 'leaves', 'top', 'deck', 'output'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    data = audit(args.job, args.filled, args.fill_work, TapFlanks(args.leaves), args.top.read_text().strip(),
                 hashlib.sha256(args.deck.read_bytes()).hexdigest())
    args.output.write_text(json.dumps(data, indent=2) + '\n')
    raise SystemExit(data['exit_code'])
