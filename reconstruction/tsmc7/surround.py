"""Stream the same placed physical masters for both NANDs; emit matched bare controls."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import klayout.db as db
from prepare_trial import LIB, REF

ORIENT = {'N':db.Trans.R0, 'FS':db.Trans.M0, 'FN':db.Trans.M90, 'S':db.Trans.R180}


def read_def(path, allow_unplaced_probes=False):
    text = path.read_text()
    if not re.search(r'UNITS DISTANCE MICRONS 2000\s*;', text):
        raise ValueError('expected 2000 DEF units per micron')
    count, body = re.search(r'^COMPONENTS (\d+) ;(.*?)^END COMPONENTS',text,re.S|re.M).groups()
    die = re.search(r'DIEAREA \( 0 0 \) \( (\d+) (\d+) \)',text)
    insts = []
    unplaced = 0
    for stmt in body.split(';'):
        if not stmt.strip():
            continue
        name,master = re.match(r'\s*- (\S+) (\S+)',stmt).groups()
        xy = re.search(r'\+ (?:PLACED|FIXED|COVER) \( (-?\d+) (-?\d+) \) (\w+)',stmt)
        if not xy and allow_unplaced_probes and re.fullmatch(r'\s*- q_\d+_\d+ \S+\s*(?:\+ UNPLACED\s*)?',stmt):
            unplaced+=1
            continue
        if not xy or re.search(r'\+ MASKSHIFT\s+\d*[1-9]',stmt):
            raise ValueError('unsupported placement: '+stmt)
        insts.append((name,master,int(xy[1]),int(xy[2]),xy[3]))
    if len(insts)+unplaced!=int(count):
        raise ValueError('incomplete component list')
    return insts,db.Box(0,0,int(die[1]),int(die[2]))


def build(def_file,pdk,mgen,output):
    insts,die = read_def(def_file)
    ref=db.Layout()
    ref.read(str(next((pdk/'standard_cells'/LIB).glob('**/gds/*/*.gds'))))
    new=db.Layout()
    new.read(str(mgen))
    if ref.dbu!=0.0005 or new.dbu!=ref.dbu:
        raise ValueError('unexpected GDS unit')
    duts=sorted((p for p in insts if p[1]==REF),key=lambda p:int(p[0].split('_')[-1]))
    if len(duts)!=30:
        raise ValueError('expected 30 NAND2s')
    x0,y0=duts[0][2:4]
    for i,(_,_,x,y,o) in enumerate(duts):
        row,col=divmod(i,6)
        target=(x0+col*456,y0+row*480,(('N','FN'),('FS','S'))[row%2][col%2])
        if (x,y,o)!=target:
            raise ValueError(f'unexpected DUT placement at {i}: {(x,y,o)}, expected {target}')
    masters=Counter(p[1] for p in insts)
    for k in ['BOUNDARYLEFT','BOUNDARYRIGHT','BOUNDARYNCORNER','BOUNDARYNROW','TAPCELL','FILL']:
        if not any(n.startswith(k) for n in masters):
            raise ValueError('missing physical family '+k)
    for variant in ['reference','generated']:
        for kind in ['bare','padded']:
            layout=db.Layout()
            layout.dbu=ref.dbu
            top=layout.create_cell('NAND2_CONTEXT')
            placed=db.Region()
            area=0
            for _,master,x,y,o in insts:
                if kind=='bare' and master!=REF:
                    continue
                is_new=master==REF and variant=='generated'
                leaf='MGEN_NAND2' if is_new else master
                c=layout.cell(leaf)
                if c is None:
                    c=layout.create_cell(leaf)
                    c.copy_tree((new if is_new else ref).cell(leaf))
                bounds=c.bbox(layout.layer(108,0))
                orient=db.Trans(ORIENT[o])
                lower=orient.trans(bounds)
                t=db.Trans(ORIENT[o],x-lower.left,y-lower.bottom)
                box=t.trans(bounds)
                area+=box.area()
                placed.insert(box)
                top.insert(db.CellInstArray(c.cell_index(),t))
            if kind=='padded' and (area!=die.area() or not (placed ^ db.Region(die)).is_empty()):
                raise ValueError('placement has a gap, overlap, or out-of-bound master')
            top.flatten(-1,False)
            opts=db.SaveLayoutOptions()
            opts.select_cell(top.cell_index())
            out=output/variant/kind
            out.mkdir(parents=True,exist_ok=True)
            layout.write(str(out/'context.gds'),opts)
    manifest={'dbu_nm':0.5,'dut_origin_nm':[x0/2,y0/2],'core_nm':[die.width()/2,die.height()/2],
              'dut_array':[6,5], 'prboundary_coverage':'exact, no overlaps','masters':dict(sorted(masters.items()))}
    (output/'placement.json').write_text(json.dumps(manifest,indent=2)+'\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for arg in ['def_file','pdk','mgen','output']:
        p.add_argument(arg,type=Path)
    a=p.parse_args()
    build(a.def_file,a.pdk,a.mgen,a.output)
