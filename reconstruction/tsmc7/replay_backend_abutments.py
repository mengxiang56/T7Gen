"""Build an isolated native-Calibre coupon for previously observed directed cell pairs."""
import argparse
import csv
from pathlib import Path

import klayout.db as db

from prepare_trial import LIB
from surround import ORIENT

POSE = ('neighbor', 'dut_orientation', 'neighbor_orientation', 'dut_x_parity',
        'dut_row_parity', 'dx_sites', 'dy_rows')


def build(pdk, source, restrictions, out):
    layout = db.Layout()
    layout.read(str(source))
    dut = layout.top_cell()
    short = dut.name.removesuffix('BWP240H8P57PDSVT')
    lib = db.Layout()
    original, = (pdk/'standard_cells'/LIB).glob('**/gds/*/*.gds')
    lib.read(str(original))
    if lib.dbu != .0005 or layout.dbu != lib.dbu:
        raise ValueError('unexpected H240 database unit')
    with restrictions.open() as f:
        ordered = dict.fromkeys(tuple(row[k] for k in POSE) for row in csv.DictReader(f) if row['cell']==short)
    if not ordered:
        raise ValueError('no previously measured pose for '+short)
    top = layout.create_cell('MGEN_CONTEXT')
    outline = layout.layer(108,0)
    positions = []
    # Keep the published coupon pitch and x/row parities so the tool can
    # compare native rule geometries for two versions of the same cell.
    for idx, pose in enumerate(ordered):
        neighbor, do, no, xp, yp, dx, dy = pose
        leaf = layout.cell(neighbor)
        if leaf is None:
            ref = lib.cell(neighbor.removeprefix('REF_'))
            if ref is None:
                raise ValueError('unknown original master '+neighbor)
            leaf = layout.create_cell(neighbor)
            leaf.copy_tree(ref)
        x = ((idx%12)*128+48+int(xp))*114
        y = ((idx//12)*20+8+int(yp))*480
        for cell,xx,yy,orient in [(dut,x,y,do),(leaf,x+int(dx)*114,y+int(dy)*480,no)]:
            box = db.Trans(ORIENT[orient])*cell.bbox(outline)
            top.insert(db.CellInstArray(cell.cell_index(), db.Trans(ORIENT[orient],xx-box.left,yy-box.bottom)))
        positions.append((idx,x,y,*pose))
    top.flatten(-1,True)
    opt = db.SaveLayoutOptions()
    opt.select_cell(top.cell_index())
    out.mkdir(parents=True,exist_ok=True)
    layout.write(str(out/'context.gds'),opt)
    with (out/'poses.csv').open('w') as f:
        w = csv.writer(f)
        w.writerow(('index','dut_x_dbu','dut_y_dbu',*POSE))
        w.writerows(positions)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('pdk','gds','restrictions','output'):
        p.add_argument(k,type=Path)
    a=p.parse_args()
    build(a.pdk,a.gds,a.restrictions,a.output)
