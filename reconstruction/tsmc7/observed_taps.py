"""Recheck actual tap replacements and automatically inserted tap instances in completed placed GDS."""
import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path
from qualification_report import report
from surround import read_def


def extract(work, output, keys):
    manifest=json.loads((work/'manifest.json').read_text())
    if manifest.get('before_tap_selection'): raise ValueError('expected final tap selection')
    name=manifest['target']
    with (work/'neighbors.csv').open() as f:
        widths={r['master']:(int(r['width'])*114,int(r['height'])*480) for r in csv.DictReader(f)}
    dut=next(p for c in manifest['cases'] for p in c['placements'] if p[1]==name)
    widths[name]=tuple(dut[-2:])
    cases=[]
    output.mkdir(parents=True,exist_ok=True)
    for file in ('checks','leaves.gds','neighbors.csv','top'):
        if not (output/file).exists(): (output/file).symlink_to((work/file).resolve())
    for j in (work/'jobs').read_text().splitlines():
        if not j.startswith('place-'): continue
        insts,_=read_def(work/j/'fixture.def',allow_unplaced_probes=True)
        targets=defaultdict(list)
        for i,k,x,y,o in insts:
            if k==name: targets[y].append([i,k,x,y,o,*widths[k]])
        for i,k,x,y,o in insts:
            if k not in keys: continue
            w,h=widths[k]
            for ty in range(y-widths[name][1],y+h+1,480):
                for target in targets[ty]:
                    a=target[2]
                    overlap_x=min(a+target[-2],x+w)-max(a,x)
                    overlap_y=min(ty+target[-1],y+h)-max(ty,y)
                    if min(overlap_x,overlap_y)!=0 or max(overlap_x,overlap_y)<=0: continue
                    cases.append(dict(id=len(cases),job=j,kind='observed_tap',pin='',offset=None,
                                      neighbor=k,placements=[target,[i,k,x,y,o,w,h]]))
                    if not (output/j).exists(): (output/j).symlink_to((work/j).resolve())
    manifest['cases']=cases
    (output/'manifest.json').write_text(json.dumps(manifest,indent=1))
    (output/'jobs').write_text(''.join(j+'\n' for j in sorted({c['job'] for c in cases})))
    if cases:report(output,manifest)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('work',type=Path);p.add_argument('output',type=Path);p.add_argument('masters',nargs='+')
    a=p.parse_args()
    extract(a.work,a.output,set(a.masters))
