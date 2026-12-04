"""Trace routed, metal-filled and reference-control Calibre results on a common grid."""
import argparse
from collections import Counter, defaultdict
import csv
import gzip
import hashlib
import json
from pathlib import Path
import re

import klayout.db as db

from qualification_report import bbox, result, VOLTAGE_NOTICE
from routed_neighbor_report import coords, Index, positions, rows
from surround import ORIENT

TARGET = 'BUFFD6BWP240H8P57PDSVT'
INPUT_GRID = 2000
CHECK_GRID = 20000


def marker_id(j, rule, shape):
    return j + '/' + hashlib.sha256(str((rule, shape)).encode()).hexdigest()[:20]


def write_rows(path, data, fields):
    opener = gzip.open if path.suffix == '.gz' else open
    with opener(path, 'wt', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        writer.writerows(data)


def xform_shape(shape, trans):
    kind, values = shape
    if kind == 'e':
        out = []
        for x, y, u, v in values:
            a, b = trans * db.Point(x, y), trans * db.Point(u, v)
            out.append(min((a.x, a.y, b.x, b.y), (b.x, b.y, a.x, a.y)))
        return kind, tuple(sorted(out))
    polygon = trans * db.Polygon([db.Point(x, y) for x, y in values])
    return kind, tuple((p.x, p.y) for p in polygon.each_point_hull())


class Targets:
    def __init__(self, job, valid):
        self.items = []
        self.grid = defaultdict(list)
        for inst, (master, x, y, orient) in positions(job/'routed.def').items():
            if master != TARGET:
                continue
            rot = db.Trans(ORIENT[orient])
            extent = rot * db.Box(0, 0, 11400, 4800)
            tr = db.Trans(ORIENT[orient], x*10-extent.left, y*10-extent.bottom)
            footprint = tr * db.Box(0, 0, 11400, 4800)
            record = (inst, footprint, tr, inst in valid)
            self.items.append(record)
            for key in Index.keys(footprint):
                self.grid[key].append(record)

    def at(self, b):
        if (b.width()//CHECK_GRID+2)*(b.height()//CHECK_GRID+2) > 90:
            records = self.items
        else:
            nearby = {r[0]: r for k in Index.keys(b) for r in self.grid.get(k, ())}
            records = nearby.values()
        return [r for r in records if r[1].touches(b)]


def category(rule):
    if rule == VOLTAGE_NOTICE:
        return '电压提示'
    if re.match(r'DM\d+\.', rule):
        return 'Dummy metal 图形或空区'
    if '.DN.' in rule:
        return '金属密度窗口'
    if re.fullmatch(r'M[0-9]+\.R\.1[45]', rule):
        return '金属空区附近的岛或过孔'
    if rule.startswith('VIA'):
        return '过孔几何或邻域'
    if re.search(r'(?:^|\.)(?:C?M[0-9]+)[AB]?\.', rule):
        return '金属或切割几何'
    return '井、注入、鳍栅、单元边界或接触层'


def audit_job(group, j, inp, fil, gold, out, cases, seam_map, single, deck):
    keyjob = group+'/'+j
    job = inp/j
    fdir = fil/group/j
    paths = [job/'placed/checks/context', job/'routed/checks/context', fdir/'checks/context',
             gold/group/j/'checks/context']
    inv = [json.loads((p/'invocation.json').read_text()) for p in paths]
    if len({v['configured_sha256'] for v in inv}) != 1:
        raise ValueError('Calibre configuration mismatch: '+j)
    if 'Pegasus finished normally' not in (fdir/'fill.log').read_text():
        raise ValueError('incomplete Pegasus: '+j)
    data = []
    for path in paths:
        units, counts = result(path, 'MGEN_CONTEXT', deck)
        if units != CHECK_GRID or not re.search(r'TOTAL DRC RuleChecks Executed:\s*7277\b', (path/'DRC.rep').read_text()):
            raise ValueError('unexpected result format')
        data.append(counts)
    placed, before, after, control = data
    used = [c for c in cases if c['eligible']=='True' and not (c['source']=='main' and c['neighbor']==TARGET)]
    valid = {s[k] for c in used for s in seam_map[c['source'], c['case']] for k in ('a','b')}
    dut = Targets(job,valid)
    idx = [Index(x) for x in (before,after)]
    local = [set(),set()]
    case_rows = []
    pre_cases = Counter()
    post_cases = Counter()
    for c in used:
        found = [{},{}]
        for s in seam_map[c['source'],c['case']]:
            for table,index in zip(found,idx):
                table.update(index.query(coords(s['segment'])))
        a,b = found
        if sum(n for _,n in a.values()) != int(c['after_local']):
            raise ValueError('baseline seam mismatch')
        for query, bag, counter in zip(found,local,(pre_cases,post_cases)):
            bag.update(query)
            counter.update({rule:1 for rule,_ in query})
        def rules(found):
            ct = Counter()
            for (r,_),(_,n) in found.items():
                ct[r] += n
            return json.dumps(dict(sorted(ct.items())))
        case_rows.append(dict(group=group,job=j,source=c['source'],case=c['case'],neighbor=c['neighbor'],
                              before=sum(n for _,n in a.values()),after=sum(n for _,n in b.values()),
                              same=sum(min(a[k][1],b[k][1]) for k in a.keys() & b.keys()),
                              after_ref_same=sum(min(b[k][1],control[k]) for k in b),before_rules=rules(a),
                              after_rules=rules(b),after_ids=' '.join(sorted(marker_id(keyjob,*k) for k in b))))
    rule_counts = defaultdict(Counter)
    traces = []
    for key in before.keys() | after.keys():
        r,shape = key
        n,m = before[key],after[key]
        eq = min(n,m)
        cf = min(m,control[key])
        b = bbox(shape)
        # For large windows location relative to a DUT is not a useful attribution test.
        related = [] if '.DN.' in r or r == VOLTAGE_NOTICE else dut.at(b)
        inside = [(i,t,v) for i,box,t,v in related if box.left<b.left and box.right>b.right and box.bottom<b.bottom and box.top>b.top]
        singles = [(i,v) for i,t,v in inside if (r,xform_shape(shape,t.inverted())) in single]
        c = rule_counts[r]
        stats = dict(routed=n, filled=m, unchanged=eq, disappeared=n-eq, appeared=m-eq,
                     filled_ref_same=cf, filled_ref_diff=m-cf,
                     seam_routed=n*int(key in local[0]),seam_filled=m*int(key in local[1]),
                     seam_same=eq*int(key in local[1] and key in local[0]),
                     seam_ref_same=cf*int(key in local[1]),
                     filled_over_dut=m*bool(related),filled_strict_in_dut=m*bool(inside),
                     strict_valid_ref_diff=(m-cf)*any(v for i,t,v in inside),
                     strict_valid_single_placed_ref_diff=min(m-cf,placed[key])*any(v for i,v in singles))
        c.update(stats)
        traces.append(dict(group=group,job=j,id=marker_id(keyjob,*key),rule=r,box=str(b),
                           routed=n,filled=m,exact_on_reference=cf,placed=placed[key],
                           seam_routed=int(key in local[0]),seam_filled=int(key in local[1]),
                           dut_touch=len(related),dut_strict=' '.join(i for i,t,v in inside),
                           valid_strict=' '.join(i for i,t,v in inside if v),
                           isolated_same=' '.join(i for i,v in singles)))
    summaries = [dict(group=group,job=j,rule=r,category=category(r),**v,
                      seam_cases_routed=pre_cases[r],seam_cases_filled=post_cases[r]) for r,v in sorted(rule_counts.items())]
    dest = out/group/j
    dest.mkdir(parents=True, exist_ok=True)
    for file, records in [('rules.csv',summaries),('cases.csv',case_rows),('markers.csv.gz',traces)]:
        write_rows(dest/file,records,records[0].keys())
    (dest/'done').touch()


def settings(base):
    byjob = defaultdict(list)
    for c in rows(base/'full-library-routed/cases.csv'):
        group = 'taps' if c['source']=='two-flanks' else 'main'
        byjob[group,c['job']].append(c)
    smap = defaultdict(list)
    for s in ('main','two-flanks','inserted-taps'):
        for row in rows(base/'full-library'/s/'seams.csv'):
            smap[s,row['case']].append(row)
    return byjob,smap


if __name__=='__main__':
    import concurrent.futures
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('baseline','main','taps','filled','control','single_check','output'):
        p.add_argument(name,type=Path)
    a=p.parse_args()
    byjob,smap=settings(a.baseline)
    deck=json.loads((a.single_check/'invocation.json').read_text())['original_sha256']
    units,single=result(a.single_check,TARGET,deck)
    assert units==CHECK_GRID
    def run(k):
        g,j=k
        if (a.output/g/j/'done').exists():return
        if not (a.control/g/j/'checks/context/invocation.json').exists():return
        audit_job(g,j,getattr(a,g),a.filled,a.control,a.output,byjob[k],smap,single,deck)
        print(g,j,flush=True)
    with concurrent.futures.ProcessPoolExecutor(max_workers=5) as pool:list(pool.map(run,byjob))
