"""Extract the same-library control or prepare the generated cell and its MY abutment."""
import argparse
from pathlib import Path
import re
import shutil
import klayout.db as db

LIB = "tcbn07_bwph240l8p57pd_base_svt_120a"
REF = "ND2D1BWP240H8P57PDSVT"


def prepare(pdk, out, generated, cdl, context):
    out.mkdir(parents=True,exist_ok=True)
    lib=pdk/'standard_cells'/LIB
    top='MGEN_NAND2' if generated else REF
    if generated:
        shutil.copyfile(cdl,out/'single.cdl')
    else:
        spice=next(lib.glob('**/spice/*/*.spi')).read_text()
        record=re.search(r'^\.subckt '+REF+r' .*?^\.ends\b[^\n]*',spice,re.M|re.I|re.S).group()
        (out/'single.cdl').write_text(record+'\n')
    ly=db.Layout()
    if generated:
        ly.read(str(generated))
        cell=ly.cell(top)
        if cell is None or cell!=ly.top_cell():
            raise ValueError('expected generated MGEN_NAND2 top cell')
    else:
        src=db.Layout()
        src.read(str(next(lib.glob('**/gds/*/*.gds'))))
        ly.dbu=src.dbu
        cell=ly.create_cell(top)
        cell.copy_tree(src.cell(top))
    if generated:
        shutil.copyfile(generated,out/'single.gds')
    else:
        ly.write(str(out/'single.gds'))
    bounds=cell.bbox(ly.layer(108,0))
    if bounds.empty() or bounds.left!=0 or bounds.bottom!=0:
        raise ValueError('unexpected placement boundary')
    pair=ly.create_cell('MIRROR_PAIR')
    pair.insert(db.CellInstArray(cell.cell_index(),db.Trans()))
    pair.insert(db.CellInstArray(cell.cell_index(),db.Trans(db.Trans.M90,2*bounds.width(),0)))
    ly.write(str(out/'mirror.gds'))
    if context:
        # Alternate MX between rows so rails of the same net abut. Flatten
        # only this diagnostic to get unambiguous top-level marker coordinates.
        array=ly.create_cell('NAND2_CONTEXT')
        for row in range(5):
            for col in range(6):
                flip_x,flip_y=col%2,row%2
                orient=((db.Trans.R0,db.Trans.M90),(db.Trans.M0,db.Trans.R180))[flip_y][flip_x]
                t=db.Trans(orient,(col+flip_x)*bounds.width(),(row+flip_y)*bounds.height())
                array.insert(db.CellInstArray(cell.cell_index(),t))
        array.flatten(-1,False)
        opts=db.SaveLayoutOptions()
        opts.select_cell(array.cell_index())
        ly.write(str(out/'context.gds'),opts)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('pdk',type=Path)
    p.add_argument('out',type=Path)
    p.add_argument('--generated',type=Path)
    p.add_argument('--cdl',type=Path)
    p.add_argument('--context',action='store_true')
    a=p.parse_args()
    if bool(a.generated) != bool(a.cdl):
        p.error('--generated and its input --cdl must be provided together')
    prepare(a.pdk,a.out,a.generated,a.cdl,a.context)
