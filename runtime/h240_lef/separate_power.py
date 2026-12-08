"""Check split H240 M0 power entries before permitting isolated-supply LVS."""
import re
from pathlib import Path

import klayout.db as db


def entries(layout, cell):
    boundary = cell.bbox(layout.layer(108, 0))
    if abs(layout.dbu-.0005)>1e-12 or boundary.left or boundary.bottom or (boundary.height()<960 or boundary.height()%480):
        raise ValueError('unsupported separated M0 footprint')
    rail_count = boundary.height()//480 + 1
    regions = {}
    for mask in (1, 2):
        metal = db.Region(cell.begin_shapes_rec(layout.layer(180, 254+mask)))
        cuts = db.Region(cell.begin_shapes_rec(layout.layer(180, 108+mask)))
        regions[mask] = metal - cuts
    vias = db.Region(cell.begin_shapes_rec(layout.layer(159, 250)))
    if any(p.bbox().bottom < 100 or p.bbox().top > boundary.top-100 for p in vias.each()):
        raise ValueError('ordinary VIA0 violates the 50 nm upper/lower setback')
    labels = [s.text for s in cell.shapes(layout.layer(202, 180)).each()
              if s.is_text() and s.text.string in ('VSS','VDD')]
    result = []
    for i in range(rail_count):
        net, mask = ('VDD',2) if i%2 else ('VSS',1)
        box = db.Box(0,i*480-60,boundary.right,i*480+60)
        strip = db.Region(box)
        if not (strip-regions[mask]).is_empty() or not (strip & (regions[3-mask]+vias)).is_empty():
            raise ValueError(f'{net} rail {i} has a cut, overlap or PG via')
        names = [t.string for t in labels if box.contains(db.Point(t.x,t.y))]
        if names != [net]:
            raise ValueError(f'{net} rail {i} has labels {names}')
        result.append((net,mask,box))
    if len(labels) != rail_count:
        raise ValueError('extra supply label outside of its rail')
    return result


def verify_abstract(macro, rails):
    def rects(body):
        return [(int(mask) if mask else None, db.Box(*(round(float(x)*2000) for x in coords.split())))
                for mask,coords in re.findall(r'RECT (?:MASK ([12]) )?([^;]+) ;',body)]
    obs = re.search(r'^    OBS\n(.*?)^    END$',macro,re.M|re.S)
    m0_obstacles = []
    if obs:
        for layer,body in re.findall(r'LAYER (\w+)[^;]*;\s*(.*?)(?=\s*LAYER |\Z)',obs[1],re.S):
            if layer=='M0':
                m0_obstacles.extend(box for _,box in rects(body))
    for name,use in [('VDD','POWER'),('VSS','GROUND')]:
        pin = re.search(r'^    PIN '+name+r'\n(.*?)^    END '+name+r'$',macro,re.M|re.S)
        if not pin or not all(term in pin[1] for term in ('SHAPE ABUTMENT ;','USE '+use+' ;')):
            raise ValueError(f'{name}: missing abutment supply')
        expected = [(mask,box) for net,mask,box in rails if net==name]
        if (pin[1].count('PORT\n')!=1 or re.findall(r'LAYER (\w+) ;',pin[1])!=['M0'] or
                sorted(rects(pin[1]),key=lambda s:s[1].bottom)!=expected):
            raise ValueError(f'{name}: abstract disagrees with GDS')
        if any(a.overlaps(b) for _,a in expected for b in m0_obstacles):
            raise ValueError(f'{name}: M0 OBS intersects supply')


def local_lvs_inputs(source, rows_file, output):
    """Make a text-only LVS view with distinct physical rail names and a row-aware CDL."""
    layout = db.Layout()
    layout.read(str(source/'single.gds'))
    cell = layout.top_cell()
    rails = entries(layout,cell)
    names = {box.center().y:f'{net}_ROW_{i}' for i,(net,_,box) in enumerate(rails)}
    for shape in cell.shapes(layout.layer(202,180)).each():
        if shape.is_text() and shape.text.string in ('VDD','VSS'):
            label=shape.text
            label.string=names[label.y]
            shape.text=label
    lines = (source/'single.cdl').read_text().splitlines()
    devices = dict(line.split() for line in Path(rows_file).read_text().splitlines())
    seen=set()
    for i,line in enumerate(lines):
        fields=line.split()
        if not fields: continue
        if fields[0].lower()=='.subckt':
            lines[i]=' '.join(fields[:2]+[k for k in fields[2:] if k not in ('VSS','VDD')]+list(names.values()))
        elif fields[0] in devices:
            row=int(devices[fields[0]])
            for j in (1,2,3):
                if fields[j] in ('VDD','VSS'):
                    index=row+int((fields[j]=='VDD') != bool(row%2))
                    fields[j]=names[index*480]
            seen.add(fields[0]);lines[i]=' '.join(fields)
        elif fields[0][0].upper()=='M':
            raise ValueError(f'unassigned functional device {fields[0]}')
    if seen!=set(devices): raise ValueError('CDL/placement device mismatch')
    output.mkdir()
    layout.write(str(output/'single.gds'))
    (output/'single.cdl').write_text('\n'.join(lines)+'\n')
