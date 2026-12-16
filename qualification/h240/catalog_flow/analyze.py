"""Keep the DEL coverage accounting and add detailed-route readback and same-shape seam lineage."""
import csv, gzip, json, sys, time
from collections import Counter
from pathlib import Path
from concurrent.futures import ProcessPoolExecutor
from functools import lru_cache
from launch import run, HERE, RAW, MASTER, jobs
import klayout.db as db
import measure as old
from fixture_names import fixture_top
from qualification_report import result,bbox,VOLTAGE_NOTICE
from summarize import read
from routed_neighbor_report import positions

M1={'M1.S.4.1','M1.S.3.3'}
STAGES=('placed','routed','filled')
ROUTED_OBSERVED_FIELDS = old.OBSERVED_FIELDS + ('routed_gate', 'routed_pass', 'routed_calibre_ids', 'innovus_ids')
def info(box):
    return [v/20 for v in (box.left,box.bottom,box.right,box.top)]
def analyze_job(original):
    d=Path((original/'selected').read_text()); tag=original.parent.name+'-'+original.name
    folder=RAW/'measured'/tag
    if (folder/'three.json').exists() and json.loads((folder/'job.json').read_text())['path']==str(d):return tag
    old.measure(original)
    meta=json.loads((folder/'job.json').read_text()); assert meta['path']==str(d)
    observations=read(folder/'observed.csv.gz');ledger=read(folder/'markers.csv.gz')
    physical=old.monitor(d,'routed'); iv=old.routing_markers(d,meta['router_drc'])
    rb={}; cnt=Counter()
    for i,(rule,box,n) in enumerate(physical):
        key='R'+str(i); rb[key]=box;cnt[rule]+=n
    routed=old.Spatial(rb)
    geo=run.TapFlanks(d.parent/'leaves.gds'); pd=positions(d/'routed.def')
    @lru_cache(None)
    def wide(name):
        m,x,y,o=pd[name]; tr,w,h=geo.outline(m,o)
        b=db.Box(0,0,w,h)+(tr*geo.layout.cell(m).bbox())
        return db.Box(*[10*v for v in (b.left+x,b.bottom+y,b.right+x,b.top+y)])
    @lru_cache(None)
    def local(name):return routed.query(wide(name))
    stage_gate=meta['placed_gate'] and meta['connectivity'] and not meta['bad_nets'] and meta['nets']==meta['routed_expected']
    assert len(iv)==meta['router_drc']
    writes=[];orig=[]
    for a in observations:
        rs=local(a['dut'])|local(a['neighbor']);ir={k for k in a['filled_ids'].split() if k.startswith('I')}
        a.update(routed_gate=stage_gate,routed_pass=stage_gate and not (rs or ir),routed_calibre_ids=' '.join(sorted(rs)),innovus_ids=' '.join(sorted(ir)))
        if a['master']==MASTER and a['side'] in ('above','below'):orig.append(a)
    pending=folder/'observed.pending.csv.gz'
    old.write(pending,ROUTED_OBSERVED_FIELDS,observations)
    pending.replace(folder/'observed.csv.gz')
    old.write(folder/'route-markers.csv.gz',['id','rule','box','count'],[dict(id='R'+str(i),rule=r,box=str(b),count=n) for i,(r,b,n) in enumerate(physical)])
    if orig:
        shapes={s:result(d/s/'checks/context',fixture_top(d.parent),run.DECK)[1] for s in STAGES}
        for a in orig:
            b=db.Box.from_s(a['seam_box']);dut=a['dut'];nei=a['neighbor']
            def inst(name):
                m,x,y,o=pd[name];_,w,h=geo.outline(m,o);return name,m,x,y,o,w,h
            lo,hi=sorted((inst(dut),inst(nei)),key=lambda spec:spec[3])
            stage_counts=Counter()
            for rule,sh in sorted(set().union(*(v.keys() for v in shapes.values()))):
                if rule not in M1:continue
                box=bbox(sh)
                if not box.touches(b):continue
                lower=old.facing_m1(geo.layout,lo,box,10,False);upper=old.facing_m1(geo.layout,hi,box,10,True)
                row=dict(job=tag,dut=dut,neighbor=nei,side=a['side'],dut_o=a['target_orient'],neighbor_o=a['neighbor_orient'],
                    dx_sites=a['dx_sites'],rule=rule,box_nm=json.dumps(info(box)),gap_nm=box.height()/20,
                    lower_leaf_endpoint=json.dumps(lower),upper_leaf_endpoint=json.dumps(upper),both_leaf_tips=bool(lower and upper))
                for s in STAGES:
                    row[s]=shapes[s][rule,sh];stage_counts[s]+=row[s]
                writes.append(row)
            a['m1_counts']=dict(stage_counts)
    (folder/'three.pending.json').write_text(json.dumps(dict(routed_gate=stage_gate,routed_rules=cnt,routed_physical=sum(cnt.values()),official=orig,official_marks=writes)))
    (folder/'three.pending.json').replace(folder/'three.json')
    return tag
