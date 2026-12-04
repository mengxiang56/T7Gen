"""Compare signed-off pre/post-route GDS at the exact original abutment sites."""
import argparse
from collections import Counter,defaultdict
import csv
import json
from pathlib import Path
import re
import klayout.db as db
from qualification_report import bbox,global_window,result,verify_stream,VOLTAGE_NOTICE
from qualify_cell import table
from surround import read_def


def rows(path):
    with path.open() as f:return list(csv.DictReader(f))


def positions(path):
    return {i:(m,x,y,o) for i,m,x,y,o in read_def(path,allow_unplaced_probes=True)[0]}


def check_routes(job):
    plan=json.loads((job/'plan.json').read_text())
    body=re.search(r'^NETS (\d+) ;(.*?)^END NETS', (job/'routed.def').read_text(),re.M|re.S)
    observed={}
    for net,stmt in re.findall(r'^- (\S+)\s+(.*?);',body[2],re.M|re.S):
        endpoints=re.findall(r'\( (\S+) (\S+) \)',stmt.split('+')[0])
        observed[net]=(sorted(endpoints),bool(re.search(r'\+ (?:ROUTED|FIXED)',stmt)))
    assert len(observed)==int(body[1])
    bad=[n for n,ends in plan.items() if observed.get(n)!=(sorted(map(tuple,ends)),True)]
    unexpected=sorted(set(observed)-plan.keys())
    log=(job/'fixture.log').read_text()
    drc=re.findall(r'#Total number of DRC violations =\s*(\d+)',log)
    return dict(nets=len(plan),signal_pins=sum(i!='PIN' for ends in plan.values() for i,p in ends),
                routed_expected=len(plan)-len(bad),bad_nets=' '.join(bad+unexpected),
                connectivity='Found no problems or warnings.' in (job/'connectivity.rpt').read_text(),
                router_drc=int(drc[-1]) if drc else None)


def coords(s):
    return db.Box(*map(int,re.findall(r'-?\d+',s)))


class Index:
    def __init__(self,shapes):
        self.buckets=defaultdict(list)
        self.wide=[]
        for (rule,shape),n in shapes.items():
            if rule==VOLTAGE_NOTICE or global_window(rule) or re.match(r'M(?:[1-9]|x)\.DN\.',rule):continue
            b=bbox(shape)
            entry=(rule,shape,b,n)
            if (b.width()//20000+2)*(b.height()//20000+2)>50:
                self.wide.append(entry)
            else:
                for k in self.keys(b):self.buckets[k].append(entry)

    @staticmethod
    def keys(b):
        return ((x,y) for x in range(b.left//20000,b.right//20000+1) for y in range(b.bottom//20000,b.top//20000+1))

    def query(self,b):
        entries={}
        for key in self.keys(b):
            for r,s,box,n in self.buckets.get(key,()):
                if box.touches(b):entries[r,s]=(box,n)
        for r,s,box,n in self.wide:
            if box.touches(b):entries[r,s]=(box,n)
        return entries


def audit(label,original,routed,sources,out,limit=None):
    out.mkdir(parents=True,exist_ok=True)
    name=(original/'top').read_text().strip()
    target=[]
    for subset,src in sources:
        seams=defaultdict(list);gaps=defaultdict(list)
        for s in rows(src/'seams.csv'):seams[s['case']].append(s)
        for g in rows(src/'confirmed-gaps.csv'):gaps[g['case']].append(g)
        for c in rows(src/'coverage.csv'):
            target.append((subset,c,seams[c['case']],gaps[c['case']]))
    by_job=defaultdict(list)
    for subset,c,seams,gaps in target:by_job[c['job']].append((subset,c,seams,gaps))
    deck=json.loads((original/'checks/single/invocation.json').read_text())['original_sha256']
    jobrows=[];cases=[];traces=[];rule_rows=[]
    for j in (routed/'jobs').read_text().splitlines():
        if limit and j not in limit:continue
        job=routed/j
        print(j,flush=True)
        before=positions(job/'fixture.def');after=positions(job/'routed.def');old=positions(original/j/'fixture.def')
        verify_stream(job/'placed.gds',before);verify_stream(job/'routed.gds',after)
        records={}
        for stage in ('placed','routed'):
            p=job/stage/'checks/context'
            run=json.loads((p/'invocation.json').read_text())
            expected=json.loads((original/j/'placed/checks/context/invocation.json').read_text())['configured_sha256']
            if run['configured_sha256']!=expected:raise ValueError('rule configuration changed '+j)
            if 'TOTAL DRC RuleChecks Executed:   7277' not in (p/'DRC.rep').read_text():raise ValueError('rule count '+j)
            units,records[stage]=result(p,'MGEN_CONTEXT',deck)
            if units!=20000:raise ValueError('wrong marker units')
        pre,post=records['placed'],records['routed']
        added=post-pre;removed=pre-post
        byrule=[]
        for group in (pre,post,added,removed):
            cnt=Counter()
            for (r,s),n in group.items():cnt[r]+=n
            byrule.append(cnt)
        for r in sorted(byrule[0].keys()|byrule[1].keys()):
            rule_rows.append(dict(job=j,rule=r,before=byrule[0][r],after=byrule[1][r],added=byrule[2][r],removed=byrule[3][r]))
        pi,ri=Index(pre),Index(post)
        valid=(job/'placement.rpt').read_text()
        if 'No violations found' not in valid and 'Total instances with placement violations:' not in valid:raise ValueError('no placement verdict')
        offenders=set(re.findall(r'(?<!\w)(?:q_\d+_\d+|ENDCAP_\d+|WELLTAP_\d+)(?!\w)',valid))
        info=check_routes(job)
        bg_changes=sum(old.get(i)!=before.get(i) for i in old.keys()|before.keys())
        moved=sum(after.get(i)!=before.get(i) for i in after.keys()|before.keys())
        jobrows.append(dict(group=label,job=j,**info,changed_from_original=bg_changes,moved_during_route=moved,
                           before_raw=sum(pre.values()),after_raw=sum(post.values()),after_nonadvisory=sum(n for (r,s),n in post.items() if r!=VOLTAGE_NOTICE),
                           added=sum(added.values()),removed=sum(removed.values())))
        for subset,c,seams,gaps in by_job[j]:
            cid=c['case']
            baseok=not c['status'].startswith('uncovered')
            insts={s[k] for s in seams for k in ('a','b')}
            same=baseok and bool(insts) and all(i in old and old[i]==before.get(i)==after.get(i) and i not in offenders for i in insts)
            a={};b={}
            for seam in seams:
                segment=coords(seam['segment']);a.update(pi.query(segment));b.update(ri.query(segment))
            exact=overlap=available=0
            if same:
                for g in gaps:
                    box=coords(g['marker_box']);r=g['rule']
                    original_shapes={key for key,(bb,n) in a.items() if key[0]==r and bb==box}
                    pre_found=bool(original_shapes)
                    if pre_found:available+=1
                    equal=bool(original_shapes&b.keys())
                    # Require positive area overlap, not just contact along a bbox edge.
                    near=any(k[0]==r and (v[0]&box).area()>0 for k,v in b.items())
                    exact+=int(equal);overlap+=int(near)
                    traces.append(dict(source=subset,job=j,case=cid,neighbor=c['neighbor'],rule=r,gap_nm=g['gap_nm'],
                                       original_box=str(box),placed_reproduced=pre_found,exact_after=equal,overlaps_after=near))
            def counts(found):
                cnt=Counter()
                for (rule,s),(bb,n) in found.items():cnt[rule]+=n
                return cnt
            aa,bb=counts(a),counts(b)
            common={k:v for k,v in b.items() if k in a}
            added_local={k:v for k,v in b.items() if k not in a}
            cases.append(dict(source=subset,job=j,case=cid,neighbor=c['neighbor'],old_status=c['status'],eligible=same,
                         connected_batch=info['connectivity'] and not info['bad_nets'],router_drc=info['router_drc'],
                         old_gaps=len(gaps),before_reproduced=available,remaining_exact=exact,remaining_overlap=overlap,
                         after_M1_end=sum(bb[r] for r in ('M1.S.4.1','M1.S.3.3')),after_local=sum(bb.values()),
                         before_rules=json.dumps(aa,sort_keys=True),after_rules=json.dumps(bb,sort_keys=True),
                         unchanged_local=sum(v[1] for v in common.values()),unchanged_rules=json.dumps(counts(common),sort_keys=True),
                         new_local_rules=json.dumps(counts(added_local),sort_keys=True),
                         new_local_shapes=sum(b[k][1] for k in b.keys()-a.keys())))
    for f,data in [('jobs.csv',jobrows),('cases.csv',cases),('gap-traces.csv',traces),('rules.csv',rule_rows)]:
        if data:table(out/f,data,list(data[0]))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('label');p.add_argument('original',type=Path);p.add_argument('routed',type=Path);p.add_argument('out',type=Path)
    p.add_argument('--source',nargs=2,action='append',required=True);p.add_argument('--jobs',nargs='+')
    a=p.parse_args();audit(a.label,a.original,a.routed,[(l,Path(w)) for l,w in a.source],a.out,a.jobs)
