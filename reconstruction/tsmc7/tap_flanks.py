"""Build additional legal tap environments from flank geometries observed in Innovus DEF."""
import argparse
from collections import defaultdict
import csv
import json
from pathlib import Path
import subprocess
import sys
from qualify_cell import MACRO, SUFFIX, describe
from library_abutment import rail_and_track
from surround import read_def


def prepare(work,kit,out):
    with (work/'neighbors.csv').open() as f:
        dims={r['master']:(int(r['width']),int(r['height'])) for r in csv.DictReader(f)}
    manifest=json.loads((work/'manifest.json').read_text())
    name=manifest['target']
    target=next(p for c in manifest['cases'] for p in c['placements'] if p[1]==name)
    tw,th=target[-2]//114,target[-1]//480
    tap_width=dims['TAPCELL'+SUFFIX][0]
    if th!=1 or tw+1>tap_width: return False
    body=next(m[2] for m in MACRO.finditer((work/'delivered.lef').read_text()) if m[1]==name)
    symmetry=describe(body)['sym']
    bottom,phases=rail_and_track(body)
    flanks=defaultdict(set)
    for j in (work/'jobs').read_text().splitlines():
        if not j.startswith('place-'):continue
        instances,_=read_def(work/j/'fixture.def',allow_unplaced_probes=True)
        rows=[(i,k,x//114,y//480,o,*((tw,th) if k==name else dims.get(k,(tw,th)))) for i,k,x,y,o in instances]
        for i,k,x,y,o,width,h in rows:
            if not i.startswith('WELLTAP') or k not in ('TAPCELLL1R2'+SUFFIX,'TAPCELLL2R1'+SUFFIX):continue
            left=k.startswith('TAPCELLL1R2')
            flank=tuple(sorted((m,a-x,b-y,ori) for _,m,a,b,ori,w,hh in rows if b<=y<b+hh and
                               (x-7<a+w<=x if left else x+width<=a<x+width+7)))
            if flank and all(not m.startswith('BOUNDARY') and m in dims for m,a,b,ori in flank):
                flanks[o,x%2,y%2,left].add(flank)
    cases=[]
    masters=set()
    for orient,xp,yp in [('N',i,1) for i in (0,1)]+[('FS',i,0) for i in (0,1)]:
        for left in sorted(flanks[orient,xp,yp,True])[:10]:
            for right in sorted(flanks[orient,xp,yp,False])[:10]:
                x=4-min(a for k,a,b,o in left)
                x+=(xp-(23+x))%2
                y=4+(yp-1)%2
                tx,ty=x+1-xp,y+1
                orient_dut='FS' if yp else 'N'
                if orient_dut=='FS' and 'X' not in symmetry:continue
                ground=bottom=='VSS'
                if orient_dut=='FS':ground=not ground
                # The coupon packer starts on site 23, row 5, with even strides.
                if bottom and ground!=bool((5+ty)%2):continue
                if (23+tx)%2 not in phases:continue
                for tap in ('TAPCELLL1R1','TAPCELL'):
                    cells=[['@target',tx,ty,orient_dut],[tap,x,y,orient]]
                    cells.extend([k,x+a,y+b,o] for k,a,b,o in left+right)
                    masters.update(k for k,a,b,o in cells if k!='@target')
                    cases.append(dict(label='two-flanks-'+tap,cells=cells))
    if not cases:return False
    design=work/'tap-flanks.json'
    design.write_text(json.dumps(cases,indent=1)+'\n')
    subprocess.run([sys.executable,Path(__file__).with_name('qualify_cell.py'),kit,work/'single.gds',work/'delivered.lef',out,
                    '--library-abutment','--explicit-only','--abutment-only','--cases',design,'--batch','100',
                    *[arg for k in sorted(masters) for arg in ('--neighbor',k)]],check=True)
    return True


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for arg in ('work','kit','out'):p.add_argument(arg,type=Path)
    a=p.parse_args()
    prepare(a.work,a.kit,a.out)
