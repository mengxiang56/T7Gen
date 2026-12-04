"""Rank H240 PG landing sites using square VIA0s of actually placed library edges."""
import argparse
import csv
import gzip
from collections import defaultdict
from itertools import combinations
from pathlib import Path
import klayout.db as db

from library_placement_checks import TapFlanks


def linked(a, b):
    dx = max(0, abs(a[0]-b[0])-40)
    dy = max(0, abs(a[1]-b[1])-40)
    if min(dx, dy) < 100:
        return max(dx, dy) < 178
    return dx*dx+dy*dy < 174*174


def characterize(leaves, master, observed, output, calibrated=None):
    library = TapFlanks(leaves)
    ly = library.layout
    _, width, height = library.outline(master, 'N')
    via = ly.layer(159, 250)
    profiles = defaultdict(set)
    cells = {}
    with gzip.open(observed, 'rt') as f:
        placements = {(r['master'], r['target_orient'], r['neighbor_orient'], r['side'],
                       int(r['dx_sites'])*114, int(r['dy_rows'])*480)
                      for r in csv.DictReader(f) if r['side'] in ('above', 'below')}
    for name, target_o, neighbor_o, side, dx, dy in placements:
        if name == master:
            name = 'REF_'+name
        key = name, neighbor_o
        if key not in cells:
            transform, _, _ = library.outline(name, neighbor_o)
            boxes = db.Region(ly.cell(name).begin_shapes_rec(via)).transformed(transform)
            cells[key] = [p.bbox().center() for p in boxes.each()
                          if p.is_box() and p.bbox().width() == p.bbox().height() == 40]
        inverse = library.outline(master, target_o)[0].inverted()
        top = (side == 'above') != (target_o in ('FS', 'S'))
        pts = []
        for p in cells[key]:
            q = inverse * db.Point(dx+p.x, dy+p.y)
            dist = q.y-height if top else -q.y
            if -40 <= dist <= 220 and -220 <= q.x <= width+220:
                pts.append((q.x, dist))
        if pts:
            profiles[int(top)].add(tuple(sorted(pts)))
    if not all(profiles.values()) or len(profiles) != 2:
        raise ValueError('expected both physical edges')
    # Only an isolated edge-cut Calibre replay with a clean neighbor control
    # can exclude a site. Graph motifs by themselves only rank the search.
    exclusions = {}
    if calibrated:
        with calibrated.open() as f:
            for row in csv.DictReader(f):
                if int(row['with_cut']) < 1 or int(row['control']) != 0:
                    continue
                top = row['edge'] == 'top'
                if row['edge'] not in ('bottom', 'top'):
                    raise ValueError('unknown canonical edge')
                side = 'above' if top != (row['dut_orient'] in ('FS', 'S')) else 'below'
                master_key = master if row['master']=='REF_'+master else row['master']
                key = (master_key, row['dut_orient'], row['orient'], side,
                       int(row['dx_sites'])*114, int(row['dy_rows'])*480)
                if key not in placements:
                    raise ValueError(f'witness absent from the placement inventory: {key}')
                pos = int(row['x_nm'])*2
                if pos % 114 or not 0 < pos < width:
                    raise ValueError(f'off-grid rail witness: {pos}')
                exclusions.setdefault((int(top), pos), '/'.join(map(str,key)))
    with output.open('w') as f:
        f.write(f'H240_EDGE_SITES_V{2 if calibrated else 1} {width} {height}\n')
        for face in (0, 1):
            for col in range(width//114-1):
                x = 114*(col+1)
                for inset in (0, 10, 20):
                    risk = 0
                    for shape in profiles[face]:
                        near = [p for p in shape if linked((x, -inset), p)]
                        if any(linked(a,b) and linked(b,c) and linked(a,c)
                               for a,b,c in combinations(near, 3)):
                            risk += 1
                    witness = ' '+exclusions.get((face,x), '-') if calibrated and inset==0 else ' -' if calibrated else ''
                    f.write(f'{face} {2*col} {inset} {risk}{witness}\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('leaves', type=Path)
    p.add_argument('master')
    p.add_argument('observed', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--calibre-witnesses', type=Path, help='matched isolated-cut and neighbor-only Calibre results')
    a = p.parse_args()
    characterize(a.leaves, a.master, a.observed, a.output, a.calibre_witnesses)
