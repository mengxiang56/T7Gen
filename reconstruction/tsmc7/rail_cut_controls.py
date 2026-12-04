"""Build and read paired Calibre test coupons for centered H240 PG VIA0 sites."""
import argparse
import csv
import gzip
from collections import defaultdict
from itertools import combinations
from pathlib import Path

import klayout.db as db

from edge_via_sites import linked
from library_placement_checks import TapFlanks
from qualification_report import bbox, result


def table(path, records):
    if not records:
        raise ValueError('no candidate edge witnesses')
    with path.open('w', newline='') as stream:
        writer = csv.DictWriter(stream, records[0])
        writer.writeheader()
        writer.writerows(records)


def prepare(leaves, master, observations, output):
    library = TapFlanks(leaves)
    _, width, height = library.outline(master, 'N')
    layout = db.Layout()
    layout.dbu = library.layout.dbu
    top = layout.create_cell('MGEN_CONTEXT')
    via = layout.layer(159, 250)
    source_via = library.layout.layer(159, 250)
    sites = defaultdict(set)
    cuts = {}
    records = []
    with gzip.open(observations, 'rt') as stream:
        for row in csv.DictReader(stream):
            if row['side'] not in ('above', 'below'):
                continue
            name = row['master'] if row['master'] != master else 'REF_'+master
            orient, dut_orient = row['neighbor_orient'], row['target_orient']
            dx, dy = int(row['dx_sites'])*114, int(row['dy_rows'])*480
            neighbor = library.outline(name, orient)[0]
            target = library.outline(master, dut_orient)[0]
            if (name, orient) not in cuts:
                polygons = db.Region(library.layout.cell(name).begin_shapes_rec(source_via)).transformed(neighbor)
                cuts[name, orient] = [p.bbox().center() for p in polygons.each() if p.is_box()
                                      and p.bbox().width() == p.bbox().height() == 40]
            inverse = target.inverted()
            local = [inverse*db.Point(dx+p.x, dy+p.y) for p in cuts[name, orient]]
            upper = (row['side'] == 'above') != (dut_orient in ('FS', 'S'))
            for x in range(114, width, 114):
                point = (x, height if upper else 0)
                edge = 'top' if upper else 'bottom'
                known = sites[edge, x]
                # One positive control already excludes a site. Keep several
                # independent masters to distinguish a library-wide constraint.
                if len(known) >= 6 or name in known:
                    continue
                near = [(p.x, p.y) for p in local if linked(point, (p.x, p.y))]
                if not any(linked(a,b) and linked(b,c) and linked(c,a) for a,b,c in combinations(near, 3)):
                    continue
                known.add(name)
                cell = layout.cell(name)
                if cell is None:
                    cell = layout.create_cell(name)
                    cell.copy_tree(library.layout.cell(name))
                center = target*db.Point(*point)
                for control in (0, 1):
                    j = 2*len(records)+control
                    ox, oy = (j%16+1)*30000-center.x, (j//16+1)*30000-center.y
                    top.insert(db.CellInstArray(cell.cell_index(), db.Trans(ox+dx, oy+dy)*neighbor))
                    if not control:
                        top.shapes(via).insert(db.Box(ox+center.x-20, oy+center.y-20,
                                                      ox+center.x+20, oy+center.y+20))
                records.append(dict(edge=edge, x_nm=x//2, master=name, orient=orient, dut_orient=dut_orient,
                                    dx_sites=row['dx_sites'], dy_rows=row['dy_rows']))
    output.mkdir(parents=True, exist_ok=False)
    top.flatten(-1, True)
    layout.write(str(output/'context.gds'))
    table(output/'sites.csv', records)


def collect(sites, checks, deck, output):
    units, markers = result(checks, 'MGEN_CONTEXT', deck)
    if units != 20000:
        raise ValueError('unexpected Calibre units')
    boxes = [(bbox(shape), count) for (rule, shape), count in markers.items() if rule == 'VIA0.T0.1']
    with sites.open() as stream:
        records = list(csv.DictReader(stream))
    for i, row in enumerate(records):
        for k, name in enumerate(('with_cut', 'control')):
            j = 2*i+k
            x, y = (j%16+1)*300000, (j//16+1)*300000
            window = db.Box(x-201, y-201, x+201, y+201)
            row[name] = sum(count for box, count in boxes if box.overlaps(window))
    table(output, records)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    prep = sub.add_parser('prepare')
    prep.add_argument('leaves', type=Path)
    prep.add_argument('master')
    prep.add_argument('observations', type=Path)
    prep.add_argument('output', type=Path)
    read = sub.add_parser('collect')
    read.add_argument('sites', type=Path)
    read.add_argument('checks', type=Path)
    read.add_argument('original_deck_sha256')
    read.add_argument('output', type=Path)
    args = parser.parse_args()
    if args.command == 'prepare':
        prepare(args.leaves, args.master, args.observations, args.output)
    else:
        collect(args.sites, args.checks, args.original_deck_sha256, args.output)
