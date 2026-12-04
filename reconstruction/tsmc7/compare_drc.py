"""Compare Calibre ASCII markers from the N7 control and MGen on the same grid."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import klayout.db as db


def markers(path):
    lines = path.read_text().splitlines()
    units = int(lines[0].split()[-1])
    by_rule = defaultdict(Counter)
    rule = None
    for i,line in enumerate(lines[:-1]):
        if re.match(r'^\d+ \d+ \d+ [A-Za-z]{3} ',lines[i+1]):
            rule = line
        shape = re.fullmatch(r'([pe]) \d+ (\d+)',line)
        if shape:
            coordinates = [tuple(map(int,s.split())) for s in lines[i+1:i+1+int(shape[2])]]
            if shape[1]=='e':
                coordinates = sorted(min((x,y,z,w),(z,w,x,y)) for x,y,z,w in coordinates)
            else:
                # Ignore vertex order and choice of first polygon vertex.
                poly = db.Polygon([db.Point(*p) for p in coordinates])
                coordinates = [(p.x,p.y) for p in poly.each_point_hull()]
            by_rule[rule][(shape[1],tuple(coordinates))] += 1
    return units, by_rule


def seam_count(items, roi):
    result = 0
    for (kind,coords),count in items.items():
        if kind=='p':
            shape = db.Region(db.Polygon([db.Point(*p) for p in coords]))
        else:
            shape = db.Edges()
            for segment in coords:
                shape.insert(db.Edge(*segment))
        if not (shape & roi).is_empty():
            result += count
    return result


def compare(reference, generated, case):
    u,a=markers(reference/'DRC_RES.db')
    v,b=markers(generated/'DRC_RES.db')
    if u != v:
        raise ValueError('marker grids differ')
    # A 1-nm-wide strip inside the row; exclude the horizontal rail boundaries.
    seam={'mirror':(228,0,240),'context':(684,480,720)}.get(case)
    roi=None
    if seam:
        x,y0,y1=seam
        roi=db.Region(db.Box(*(round(n*u/1000) for n in (x-.5,y0+1,x+.5,y1-1))))
    table={}
    for rule in sorted(a.keys() | b.keys()):
        left,right=a[rule],b[rule]
        table[rule]=dict(reference=sum(left.values()),generated=sum(right.values()),
                         added=sum((right-left).values()),removed=sum((left-right).values()))
        if roi is not None:
            table[rule].update(reference_seam=seam_count(left,roi),generated_seam=seam_count(right,roi))
    return table


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('results',type=Path)
    a=p.parse_args()
    table={case:compare(a.results/'reference'/case,a.results/'generated'/case,case)
           for case in ['single','mirror','context']}
    (a.results/'drc-markers.json').write_text(json.dumps(table,indent=2)+'\n')
