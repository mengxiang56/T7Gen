"""Prepare placed, routed and Pegasus-filled H240 inputs for flat Calibre DRC."""
import argparse
import re
from pathlib import Path

import klayout.db as db

from fixture_names import TOP
from surround import ORIENT, read_def

DUMMY_METAL = {(180, 252), (180, 253), (180, 258), (180, 259),
               (31, 252), (31, 253), (31, 258), (31, 259),
               (32, 252), (32, 253), (32, 258), (32, 259),
               (33, 312), (33, 313), (33, 318), (33, 319), (34, 331), (34, 337), (35, 361), (35, 367)}


def placed_top(layout, placement, top_name=TOP):
    """Build the placement-only control from DEF and the actual leaf GDS."""
    insts, die = read_def(placement)
    top = layout.create_cell(top_name)
    coverage = db.Region()
    total_area = 0
    duts = []
    for name, master, x, y, orientation in insts:
        cell = layout.cell(master)
        if cell is None:
            raise ValueError(f'missing physical master {master}')
        bounds = cell.bbox(layout.layer(108, 0))
        oriented = db.Trans(ORIENT[orientation]).trans(bounds)
        transform = db.Trans(ORIENT[orientation], x-oriented.left, y-oriented.bottom)
        footprint = transform.trans(bounds)
        coverage.insert(footprint)
        total_area += footprint.area()
        top.insert(db.CellInstArray(cell.cell_index(), transform))
        if name.startswith('dut_'):
            duts.append((int(name[4:]), x, y, orientation, bounds.width(), bounds.height()))
    if total_area != die.area() or not (coverage ^ db.Region(die)).is_empty():
        raise ValueError('physical placement has overlaps, gaps or out-of-bounds instances')
    if len(duts) != 30:
        raise ValueError('expected a 6 by 5 fixture')
    duts.sort()
    allowed={'N','FN','FS','S'}
    policy=placement.parent/'placement-policy.tcl'
    if policy.exists():
        match=re.search(r'^set dut_orientations \{([^}]*)\}$',policy.read_text(),re.M)
        if not match: raise ValueError('missing DUT orientation policy')
        allowed=set(match[1].split())
    for i, (index, x, y, orient, width, height) in enumerate(duts):
        row, col = divmod(i, 6)
        stride=height+(480 if (height//480)%2 and 'FS' not in allowed else 0)
        base='FS' if row*(stride//480)%2 else 'N'
        flip={'N':'FN','FS':'S'}[base]
        expected=(i,duts[0][1]+col*width,duts[0][2]+row*stride,
                  flip if col%2 and flip in allowed else base)
        if (index, x, y, orient) != expected:
            raise ValueError(f'incorrect DUT position or orientation at {index}')
    return top


def flatten(source, output, fill=None, placement=None, *, top_name=TOP):
    layout = db.Layout()
    layout.read(str(source))
    cell = placed_top(layout, placement, top_name) if placement else layout.cell(top_name)
    if cell is None:
        raise ValueError('missing fixture top')
    cell.flatten(-1, True)
    if fill is not None:
        dummy = db.Layout()
        dummy.read(str(fill))
        if abs(layout.dbu-dummy.dbu) > 1e-12:
            raise ValueError('inconsistent fill DBU')
        count = 0
        for i in dummy.layer_indexes():
            shapes = db.Region(dummy.top_cell().begin_shapes_rec(i))
            if shapes.is_empty():
                continue
            info = dummy.get_info(i)
            if (info.layer, info.datatype) not in DUMMY_METAL:
                raise ValueError(f'unexpected fill layer {info}')
            out = cell.shapes(layout.layer(info))
            if not out.is_empty():
                raise ValueError('metal fill already present')
            out.insert(shapes)
            count += shapes.count()
        if not count:
            raise ValueError('empty fill')
    output.parent.mkdir(parents=True, exist_ok=True)
    opts = db.SaveLayoutOptions()
    opts.select_cell(cell.cell_index())
    layout.write(str(output), opts)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--top', default=TOP, help='name of the checked block')
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--fill', type=Path)
    group.add_argument('--placement', type=Path, help='place physical leaves using a DEF')
    args = parser.parse_args()
    flatten(args.source, args.output, args.fill, args.placement, top_name=args.top)
