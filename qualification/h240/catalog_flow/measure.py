"""Read actual placed/routed instances and join both DRC databases to expanded leaf bounds."""
from collections import Counter,defaultdict
import csv
import gzip
import json
from functools import lru_cache
from concurrent.futures import ProcessPoolExecutor
import re
import klayout.db as db
from run import ROOT,HERE,PLAN,DUT,DECK,TapFlanks
from fixture_names import fixture_top, ROUTE_MARKERS
from qualification_report import result,bbox,verify_stream,VOLTAGE_NOTICE,global_window,facing_m1
from observed_library_contacts import contact_side
from routed_neighbor_report import positions

OBSERVED_FIELDS = (
    'job', 'dut', 'neighbor', 'master', 'side', 'target_orient', 'neighbor_orient',
    'target_x_parity', 'target_y_parity', 'dx_sites', 'dy_rows', 'placed_gate',
    'filled_gate', 'placed_pass', 'filled_pass', 'seam_end', 'confirmed_m1', 'seam_box',
    'placed_seam_rules', 'placed_ids', 'filled_ids',
)

def write(path,keys,rows):
    with (gzip.open(path,'wt',newline='') if path.suffix=='.gz' else path.open('w',newline='')) as f:
        w=csv.DictWriter(f,keys,lineterminator='\n',extrasaction='ignore');w.writeheader();w.writerows(rows)
def bins(b):
    for x in range(b.left//20000,b.right//20000+1):
        for y in range(b.bottom//20000,b.top//20000+1):
            yield x,y
class Spatial:
    def __init__(self,boxes):
        self.boxes=boxes;self.buckets=defaultdict(list);self.wide=[]
        for i,b in boxes.items():
            if (b.width()//20000+2)*(b.height()//20000+2)>150:self.wide.append(i)
            else:
                for k in bins(b):self.buckets[k].append(i)
    def query(self,b):
        ids=set(self.wide)
        for k in bins(b):ids.update(self.buckets[k])
        return {i for i in ids if b.touches(self.boxes[i])}
def check_leaf(stream,target):
    a=db.Layout();a.read(str(DUT/'single.gds'))
    b=db.Layout();b.read(str(stream))
    c=a.top_cell();d=b.cell(target);assert c.name==target and max(abs(a.dbu-0.0005),abs(b.dbu-0.0005))<1e-14
    for layer in set(a.layer_infos())|set(b.layer_infos()):
        ia=a.layer(layer);ib=b.layer(layer)
        if not (db.Region(c.begin_shapes_rec(ia))^db.Region(d.begin_shapes_rec(ib))).is_empty():raise ValueError((stream,str(layer)))
        ta={(s.text.string,s.text.x,s.text.y) for s in c.shapes(ia).each() if s.is_text()}
        tb={(s.text.string,s.text.x,s.text.y) for s in d.shapes(ib).each() if s.is_text()}
        if ta!=tb:raise ValueError((stream,'labels',str(layer)))
def monitor(d,stage):
    units,hits=result(d/stage/'checks/context',fixture_top(d.parent),DECK);assert units==20000
    text=(d/stage/'checks/context/DRC.rep').read_text()
    assert re.search(r'TOTAL DRC RuleChecks Executed:\s+7277\b',text)
    rows=[]
    for (rule,shape),n in hits.items():
        if rule!=VOLTAGE_NOTICE:rows.append((rule,bbox(shape),n))
    return rows
def routing_markers(d,n):
    if not n:return []
    out=[]
    for l in (d/'fixture.log').read_text().splitlines():
        if not l.startswith(ROUTE_MARKERS):continue
        _,kind,rule,_,raw,layer,msg=l.split('\t',6)
        if kind!='Geometry' and 'Regular Wire' not in msg and 'Special Wire' not in msg:continue
        co=[round(float(x)*20000) for x in re.findall(r'-?\d+(?:\.\d+)?',raw)]
        out.append(('Innovus.'+layer+'.'+rule,db.Box(*co),1))
    assert len(out)==n,(d,len(out),n)
    return out
def measure(original):
    d=type(ROOT)((original/'selected').read_text())
    tag=original.parent.name+'-'+original.name
    dest=HERE/'raw/measured'/tag;dest.mkdir(parents=True,exist_ok=True)
    if (dest/'job.json').exists():
        old=json.loads((dest/'job.json').read_text())
        if old.get('schema')==2 and old['path']==str(d):return
    meta=json.loads((d/'library-integration.json').read_text())
    g=TapFlanks(d.parent/'leaves.gds');top=(d.parent/'top').read_text().strip()
    cat={r['master']:r['site'] for r in csv.DictReader((PLAN/'neighbors.csv').open())}
    pd=positions(d/'fixture.def');rd=positions(d/'routed.def')
    verify_stream(d/'placed.gds',pd);verify_stream(d/'routed.gds',rd)
    assert pd==rd,(d,'placement changed between stages')
    for st in ['placed','routed']:check_leaf(d/(st+'.gds'),top)
    rows=defaultdict(list)
    for st,x,y,n,step in re.findall(r'^ROW \S+ (\S+) (\d+) (\d+) \w+ DO (\d+) BY 1 STEP (\d+) 0',(d/'routed.def').read_text(),re.M):
        if step=='114':rows[st,int(y)].append((int(x),int(x)+114*int(n)))
    actual={};wide={}
    for i,(m,x,y,o) in pd.items():
        tr,w,h=g.outline(m,o)
        p=db.Box(0,0,w,h); ext=p+(tr*g.layout.cell(m).bbox())
        def scale(b):return db.Box(10*(x+b.left),10*(y+b.bottom),10*(x+b.right),10*(y+b.top))
        actual[i]=scale(p);wide[i]=scale(ext)
    ps=monitor(d,'placed');fs=monitor(d,'filled');iv=routing_markers(d,meta['router_drc'])
    ledger=[];rules={};mb={}
    for prefix,group in [('P',ps),('F',fs),('I',iv)]:
        for ix,(rule,b,n) in enumerate(group):
            key=prefix+str(ix);rules[key]=rule;mb[key]=b
            ledger.append(dict(id=key,rule=rule,count=n,box=str(b)))
    write(dest/'markers.csv.gz',['id','rule','count','box'],ledger)
    outlines=Spatial(actual);markers=Spatial(mb)
    @lru_cache(None)
    def inside(i):return markers.query(wide[i])
    pg=(meta['checkPlace'] and not meta['verifyWellTap'] and not meta['checkFiller'] and not meta['tap_flanks']
        and not meta['unplaced'] and all(v['valid_slot'] for v in meta['filler_selection']))
    fg=pg and meta['connectivity'] and not meta['bad_nets'] and meta['routed_expected']==meta['nets'] and meta['dm0'] and meta['checks']==7277
    data=[];confirmed=[]
    def spec(i):
        m,x,y,o=pd[i];_,w,h=g.outline(m,o);return (i,m,x,y,o,w,h)
    for i,(m,x,y,o) in pd.items():
        if m!=top:continue
        for j in outlines.query(actual[i])-{i}:
            mm,nx,ny,no=pd[j];orig=mm.removeprefix('REF_')
            if orig not in cat:continue
            if mm!=top and cat[orig] in ('bcore','bcoreExt') and not any(l<=nx and actual[j].right//10<=r and not (nx-l)%114 for l,r in rows[cat[orig],ny]):continue
            seam=actual[i]&actual[j];assert not seam.area()
            local=inside(i)|inside(j);ls=markers.query(seam)
            placed={k for k in local if k[0]=='P'};filled=local-placed
            seam_rules=sorted({rules[k] for k in ls if k[0]=='P'})
            found=0
            if seam.height()==0 and seam.width()>0:
                lo,hi=sorted((spec(i),spec(j)),key=lambda a:a[3])
                for key in ls:
                    if key[0]!='P' or rules[key] not in ('M1.S.4.1','M1.S.3.3'):continue
                    b=mb[key];low=facing_m1(g.layout,lo,b,10,False);high=facing_m1(g.layout,hi,b,10,True)
                    if low and high:
                        found+=1
                        confirmed.append(dict(job=tag,id=key,master=orig if mm!=top else '@self',rule=rules[key],box=str(b),
                            gap_nm=b.height()/20,lower=json.dumps(low),upper=json.dumps(high),dut=i,neighbor=j))
            data.append(dict(job=tag,dut=i,neighbor=j,master=orig if mm!=top else '@self',side=contact_side(actual[i],actual[j]),
                target_orient=o,neighbor_orient=no,target_x_parity=x//114%2,target_y_parity=y//480%2,dx_sites=(nx-x)//114,dy_rows=(ny-y)//480,
                placed_gate=pg,filled_gate=fg,placed_pass=pg and not placed,filled_pass=fg and not filled,
                seam_end=sum(rules[k] in ('M1.S.4.1','M1.S.3.3') for k in ls if k[0]=='P'),
                confirmed_m1=found,seam_box=str(seam),placed_seam_rules=' '.join(seam_rules),placed_ids=' '.join(sorted(placed)),filled_ids=' '.join(sorted(filled))))
    write(dest/'observed.csv.gz',OBSERVED_FIELDS,data)
    write(dest/'confirmed.csv.gz',['job','id','master','rule','box','gap_nm','lower','upper','dut','neighbor'],confirmed)
    out=dict(schema=2,group=original.parent.name,job=original.name,path=str(d),placed_physical=sum(n for _,_,n in ps),placed_rules=dict(Counter({r:sum(n for rr,_,n in ps if rr==r) for r in set(r for r,_,_ in ps)})),
             placed_gate=pg,filled_gate=fg,contacts=len(data),leaf_xor=0,**meta)
    (dest/'job.pending.json').write_text(json.dumps(out))
    (dest/'job.pending.json').replace(dest/'job.json')
