"""Join every real contact of a qualified DUT with original-library instances to filled DRC."""
import argparse
from collections import defaultdict
import csv
import gzip
import re
from pathlib import Path

import klayout.db as db

from fixture_names import fixture_top
from qualification_report import result
from routed_neighbor_report import Index, positions
from library_placement_checks import TapFlanks


def contact_side(a, b):
    if a.right == b.left:
        if a.top == b.bottom:
            return 'upper_right'
        if a.bottom == b.top:
            return 'lower_right'
        return 'right'
    if a.left == b.right:
        if a.top == b.bottom:
            return 'upper_left'
        if a.bottom == b.top:
            return 'lower_left'
        return 'left'
    return 'above' if a.top == b.bottom else 'below'


def scan(folder):
    with (folder/'jobs.csv').open() as f:
        jobs = list(csv.DictReader(f))
    with (folder/'masters.csv').open() as f:
        catalog = {r['master']: r['site'] for r in csv.DictReader(f)}
    columns = ('group', 'job', 'dut', 'neighbor', 'master', 'side', 'target_orient',
               'neighbor_orient', 'target_x_parity', 'target_y_parity', 'dx_sites',
               'dy_rows', 'dut_x', 'dut_y', 'seam', 'local_markers', 'rules')
    with gzip.open(folder/'observed-contacts.csv.gz', 'wt', newline='') as f:
        writer = csv.writer(f)
        writer.writerow(columns)
        for job in jobs:
            if job['complete'] != 'True' or job['checkPlace'] != 'True' or job['dut_xor'] != '0':
                raise ValueError('unverified fixture '+job['path'])
            d = Path(job['path'])
            target = (d.parent/'top').read_text().strip()
            geo = TapFlanks(d.parent/'leaves.gds')
            final_def = d/'routed.def'
            pos = positions(final_def)
            row_spans = defaultdict(list)
            for site, lx, ly, count, step in re.findall(
                    r'^ROW \S+ (\S+) (\d+) (\d+) \w+ DO (\d+) BY 1 STEP (\d+) 0',
                    final_def.read_text(), re.M):
                if int(step) == 114:
                    row_spans[site, int(ly)].append((int(lx), int(lx)+int(count)*114))
            _, hits = result(d/'filled/checks/context', fixture_top(d.parent), job['deck_sha256'])
            index = Index(hits)
            # Every inclusive rectangle touching a grid boundary enters both adjoining searches.
            grid = defaultdict(list)
            boxes = {}
            def bins(b):
                for x in range(b.left//2280, b.right//2280+1):
                    for y in range(b.bottom//480, b.top//480+1):
                        yield x, y

            for inst, (master, x, y, orient) in pos.items():
                _, width, height = geo.outline(master, orient)
                box = db.Box(x, y, x+width, y+height)
                boxes[inst] = box
                if master != target and master.removeprefix('REF_') in catalog:
                    for key in bins(box):
                        grid[key].append(inst)
            for dut, (master, x, y, orient) in pos.items():
                if master != target:
                    continue
                b = boxes[dut]
                near = {inst for key in bins(b) for inst in grid[key]}
                for inst in sorted(near):
                    other = boxes[inst]
                    seam = b & other
                    if seam.empty():
                        continue
                    if seam.width() and seam.height():
                        raise ValueError(f'overlap in {d}: {dut}, {inst}')
                    neighbor, nx, ny, no = pos[inst]
                    site = catalog[neighbor.removeprefix('REF_')]
                    if site in ('bcore', 'bcoreExt') and not any(
                            left <= nx and other.right <= right and (nx-left)%114 == 0
                            for left, right in row_spans[site, ny]):
                        continue
                    drc_box = db.Box(10*seam.left, 10*seam.bottom, 10*seam.right, 10*seam.top)
                    markers = index.query(drc_box)
                    writer.writerow((job['group'], job['job'], dut, inst, neighbor.removeprefix('REF_'),
                                     contact_side(b, other), orient, no, x//114%2, y//480%2,
                                     (nx-x)//114, (ny-y)//480, x, y, str(drc_box),
                                     sum(v[1] for v in markers.values()),
                                     ' '.join(sorted({k[0] for k in markers}))))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('qualification_folder', type=Path)
    scan(parser.parse_args().qualification_folder)
