"""Publish auditable three-stage catalog coverage and per-marker lineage."""
import csv,json,hashlib
from collections import Counter,defaultdict
from pathlib import Path
from launch import HERE,RAW,run,MASTER,jobs
import summarize
from summarize import read
from measure import write
from fixture_names import ROUTE_MARKERS
from qualification_report import VOLTAGE_NOTICE
SIG=('above','below','left','right')
def emit(name,fields,rows):write(HERE/name,fields,rows)
def marker_rows(jobs):
    for job in jobs:
        tag = job['group']+'-'+job['job']
        for file in ('markers.csv.gz', 'route-markers.csv.gz'):
            for marker in read(RAW/'measured'/tag/file):
                yield dict(job=tag, **marker)

def collect():
    summarize.aggregate()
    catalog=read(HERE/'coverage-1122.csv')
    rows=read(HERE/'jobs.csv');requests=read(HERE/'requests.csv.gz')
    rec=json.loads((HERE/'summary.json').read_text())
    counts=defaultdict(Counter);totals=defaultdict(Counter);stages=defaultdict(Counter)
    m1=[];confirmed=[];official=[];attributions=[];im=[];index=[]
    for job in rows:
        tag=job['group']+'-'+job['job'];dest=RAW/'measured'/tag
        d=Path(job['path']);assert Path((d.parents[1]/job['group']/job['job']/'selected').read_text())==d
        extra=json.loads((dest/'three.json').read_text())
        observed=read(dest/'observed.csv.gz')
        for a in observed:
            if a['master']=='@self' or a['side'] not in SIG:continue
            c=counts[a['master']]
            if a['routed_gate']!='True':c['blocked']+=1
            elif a['routed_pass']=='True':c['pass']+=1
            else:c['fail']+=1
        rules=extra['routed_rules']
        job['routed_physical']=int(extra['routed_physical']);job['routed_rules']=json.dumps(rules)
        assert job['filled_gate']=='True' and job['placed_gate']=='True' and extra['routed_gate'],tag
        assert job['dm0']=='True' and int(job['checks'])==7277 and int(job['leaf_xor'])==0
        for st,rr in [('placed',json.loads(job['placed_rules'])),('routed',rules),('filled',json.loads(job['counts']))]:
            totals[st].update({r:n for r,n in rr.items() if r!=VOLTAGE_NOTICE})
        index.append(dict(job=tag,raw=str(d),placed_calibre=str(d/'placed/checks/context/DRC.rep'),routed_calibre=str(d/'routed/checks/context/DRC.rep'),filled_calibre=str(d/'filled/checks/context/DRC.rep'),innovus=str(d/'fixture.log'),positions=str(d/'routed.def'),fill_runset=str(d/'filled/pegasus/fill.pvl')))
        for control in ('without-wires','without-dut'):
            report=d/control/'checks/context/DRC.rep'
            index[-1][control+'_report']=str(report) if report.is_file() else ''
        confirmed.extend(read(dest/'confirmed.csv.gz'));m1.extend(extra['official_marks'])
        for a in extra['official']:
            vals=a['m1_counts']
            official.append({**{k:a[k] for k in ['job','dut','neighbor','side','target_orient','neighbor_orient','dx_sites','dy_rows','placed_pass','routed_pass','filled_pass']},**{s:vals.get(s,0) for s in ('placed','routed','filled')}})
        ledger={r['id']:r for r in read(dest/'markers.csv.gz')}
        touched=defaultdict(set)
        for a in observed:
            if a['side'] in SIG and a['master']!='@self':
                for k in a['filled_ids'].split():touched[k].add(a['master'])
        bybox=defaultdict(set)
        for k,a in ledger.items():
            if k.startswith('F'):bybox[a['rule'],a['box']].update(touched[k])
        if int(job['physical_markers']):
            rows_attr=json.loads((d/'attribution.json').read_text())
            for a in rows_attr:
                assert a['count']==sum(a[k] for k in ('signal_route_dependent','survives_without_dut','depends_on_dut_context'))
                attributions.append(dict(job=tag,**a,masters=' '.join(sorted(bybox[a['rule'],a['box']]))))
            assert sum(a['count'] for a in rows_attr)==int(job['physical_markers'])
        plan=json.loads((d/'plan.json').read_text());ivs=[]
        for line in (d/'fixture.log').read_text().splitlines():
            if not line.startswith(ROUTE_MARKERS):continue
            _,kind,r,_,box,layer,msg=line.split('\t',6)
            if kind!='Geometry' and 'Regular Wire' not in msg and 'Special Wire' not in msg:continue
            import re
            match=re.search(r'Wire of Net (\S+)',msg);n=match[1] if match else ''
            ivs.append(dict(job=tag,rule=r,box_um=box,layer=layer,net=n,endpoints=json.dumps(plan.get(n,[])),masters=' '.join(sorted(touched['I'+str(len(ivs))])),message=msg))
        assert len(ivs)==int(job['router_drc']);im.extend(ivs)
    replays=[]
    for job in rows:
        current=Path(job['path'])
        trail=[]
        while current.parent.name!=job['group']:
            trail.append(current)
            group=current.parent.name
            previous=group.removesuffix('-actual-slots') if group.endswith('-actual-slots') else group.rsplit('-',1)[0]
            current=current.parents[1]/previous/job['job']
        for d in [current,*reversed(trail)]:
            metrics=d/'library-integration.json'
            if not metrics.is_file():continue
            metrics=json.loads(metrics.read_text())
            adjustments=d/'adjustments.json'
            changes=json.loads(adjustments.read_text()) if adjustments.is_file() else {}
            replays.append(dict(original=job['group']+'-'+job['job'],path=str(d),final=str(d)==job['path'],tap_flank_errors=len(metrics['tap_flanks']),
                                WellTap=metrics['verifyWellTap'],filler=metrics['checkFiller'],OD_S_1_10=metrics['od']['H240.OD.S.1.10'],OD_S_29=metrics['od']['H240.OD.S.29'],
                                applied_adjustments=' '.join(changes),calibre_physical=metrics['physical_markers']))
    emit('fixture-replays.csv',replays[0],replays)
    for r in catalog:
        c=counts[r['master']];n=int(r['positive_contacts'])
        assert sum(c.values())==n and sum(int(r['placed_'+k]) for k in ('pass','fail','gate_failed'))==n and sum(int(r['filled_'+k]) for k in ('pass','fail','gate_failed'))==n
        v=('部分通过、部分失败' if c['pass'] and c['fail'] else '所测通过' if c['pass'] else '所测失败' if c['fail'] else '门禁未过' if c['blocked'] else r['placed_verdict'])
        r.update(routed_verdict=v,routed_pass=c['pass'],routed_fail=c['fail'],routed_gate_failed=c['blocked'])
        for st in ('placed','routed','filled'):stages[st][r[st+'_verdict']]+=1
    assert len(catalog)==len({r['master'] for r in catalog})==1122
    assert {r['master'] for r in catalog}=={r['master'] for r in read(run.PLAN/'neighbors.csv')}
    assert len(rows)==len(jobs())==len({r['job'] for r in index})
    assert all(Path(value).exists() for r in index for k,value in r.items() if k!='job' and value)
    assert sum(totals['routed'].values())==sum(int(j['routed_physical']) for j in rows)
    assert all(int(row['checkFiller'])==int(row['verifyWellTap'])==int(row['unplaced'])==0 and
               row['checkPlace']=='True' and row['connectivity']=='True' for row in rows)
    assert sum(totals['placed'].values())==sum(int(j['placed_physical']) for j in rows)
    assert sum(totals['filled'].values())==sum(int(j['physical_markers']) for j in rows)
    emit('coverage-1122.csv',['master','site','positive_contacts','placed_verdict','routed_verdict','filled_verdict','placed_pass','placed_fail','routed_pass','routed_fail','filled_pass','filled_fail']+[k for k in catalog[0] if k not in ('master','site','positive_contacts','placed_verdict','routed_verdict','filled_verdict','placed_pass','placed_fail','routed_pass','routed_fail','filled_pass','filled_fail')],catalog)
    emit('jobs.csv',rows[0],rows);emit('file-index.csv',index[0],index)
    emit('rules.csv',['rule','placed','routed','filled'],[dict(rule=k,**{s:totals[s][k] for s in totals}) for k in sorted(set.union(*(set(t) for t in totals.values())))])
    emit('confirmed-m1.csv.gz',['job','id','master','rule','box','gap_nm','lower','upper','dut','neighbor'],confirmed)
    emit('marker-ledger.csv.gz',['job','id','rule','box','count'],marker_rows(rows))
    emit('official-poses.csv',['job','dut','neighbor','side','target_orient','neighbor_orient','dx_sites','dy_rows','placed_pass','routed_pass','filled_pass','placed','routed','filled'],official)
    emit('official-m1.csv',list(m1[0]) if m1 else ['job','rule','placed','routed','filled'],m1)
    emit('final-attribution.csv',['job','rule','box','count','signal_route_dependent','survives_without_dut','depends_on_dut_context','masters'],attributions)
    emit('innovus-markers.csv',['job','rule','box_um','layer','net','endpoints','masters','message'],im)
    rec.update(inputs={k:hashlib.sha256((run.DUT/('single.'+k)).read_bytes()).hexdigest() for k in ('gds','lef')},stages=stages,
        confirmed_M1_masters=len({r['master'] for r in confirmed if r['master']!='@self'}),
        untested_masters=sum(int(r['untested_positive'])>0 for r in catalog),
        direct={s:{k:sum(int(r[s+'_'+k]) for r in catalog) for k in ('pass','fail','gate_failed')} for s in totals},
        whole={s:sum(c.values()) for s,c in totals.items()},rules_filled=totals['filled'],
        attribution={k:sum(r[k] for r in attributions) for k in ('signal_route_dependent','survives_without_dut','depends_on_dut_context')},
        requests_by_status=Counter(r['status'] for r in requests),routed_clean=sum(int(j['router_drc'])==0 for j in rows),
        whole_clean=sum(int(j['exit_code'])==0 for j in rows))
    (HERE/'summary.json').write_text(json.dumps(rec,ensure_ascii=False,indent=2)+'\n')
