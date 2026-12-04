"""Verify the EDA artifacts and join flat Calibre results to the requested coupons."""
import argparse
from collections import Counter
import json
from pathlib import Path
import csv
import re

import klayout.db as db
from check_fixture_result import VOLTAGE_NOTICE
from compare_drc import markers
from fixture_drc_input import flatten
from qualify_cell import table
from surround import ORIENT, read_def

ROUTE_COMPLETION = {'M1.A.1', 'H240.M1.EN.1'}


def result(path, top, original_deck):
    run=json.loads((path/'invocation.json').read_text())
    if run['original_sha256']!=original_deck:
        raise ValueError(f'different original rule deck at {path}')
    if run['returncode'] or run['status'] not in ('clean','markers') or run['top']!=top:
        raise ValueError(f'incomplete run at {path}')
    report=(path/'DRC.rep').read_text()
    nr=int(re.search(r'TOTAL DRC RuleChecks Executed:\s*(\d+)',report)[1])
    totals=re.findall(r'^RULECHECK (\S+)\s+\.+ TOTAL Result Count =\s*(\d+)\s+\((\d+)\)',report,re.M)
    if nr!=len(totals) or nr==0:
        raise ValueError(f'incomplete rules at {path}')
    units, groups=markers(path/'DRC_RES.db')
    counts=Counter({rule:int(n) for rule,n,_ in totals if int(n)})
    if counts!={rule:sum(shapes.values()) for rule,shapes in groups.items()} or sum(counts.values())!=run['expanded_results']:
        raise ValueError(f'marker geometry/count mismatch at {path}')
    shapes=Counter({(rule,shape):n for rule,shapes in groups.items() for shape,n in shapes.items()})
    return units,shapes


def bbox(shape):
    points=[]
    for coords in shape[1]:
        points.extend(db.Point(x,y) for x,y in zip(coords[::2],coords[1::2]))
    return db.Polygon(points).bbox() if len(points)>2 else db.Box(*points)


def bounds(inst,scale):
    _,_,x,y,_,w,h=inst
    return db.Box(x*scale,y*scale,(x+w)*scale,(y+h)*scale)


def placed_as_planned(positions,case):
    return all(positions.get(i)==(k,x,y,o) for i,k,x,y,o,_,_ in case['placements'])


def verify_stream(path,positions):
    layout=db.Layout()
    layout.read(str(path))
    top=layout.top_cell()
    if top.name!='MGEN_CONTEXT' or abs(layout.dbu-.0005)>1e-12:
        raise ValueError(f'unexpected stream at {path}')
    expected=Counter(value for key,value in positions.items() if key.startswith(('q_','ENDCAP_','WELLTAP_')))
    masters={value[0] for value in expected}
    orientations={code.rot:value for value,code in ORIENT.items()}
    observed=Counter()
    for inst in top.each_inst():
        if inst.cell.name not in masters: continue
        footprint=inst.cell.bbox(layout.layer(108,0))
        if footprint.empty(): raise ValueError(f'missing master geometry in {path}')
        for transform in inst.cell_inst.each_trans():
            box=transform.trans(footprint)
            observed[inst.cell.name,box.left,box.bottom,orientations[transform.rot]]+=1
    if expected-observed:
        raise ValueError(f'GDS does not reproduce DEF placements at {path}')


def global_window(rule):
    # Window density and dummy-metal empty-space results are retained separately.
    return (re.fullmatch(r'M[12]\.DN\.(6\.1|9|9\.1|10)',rule) is not None
            or re.fullmatch(r'M([123])\.DN\.(?:1\.1__M\1\.DN\.1\.2|3\.[78])',rule) is not None
            or re.fullmatch(r'DM[1-9]\.S\.7',rule) is not None)


def facing_m1(layout,inst,gap,scale,upper):
    _,master,x,y,o,w,h=inst
    rot=db.Trans(ORIENT[o])
    bb=rot.trans(db.Box(0,0,w,h))
    transform=db.Trans(ORIENT[o],x-bb.left,y-bb.bottom)
    for mask in (255,256):
        layer=layout.layer(31,mask)
        region=db.Region(layout.cell(master).begin_shapes_rec(layer)).merged().transformed(transform)
        for polygon in region.each():
            if not polygon.is_box():
                continue
            box=polygon.bbox()
            contact=(box.bottom*scale==gap.top if upper else box.top*scale==gap.bottom)
            if contact and box.left*scale<=gap.left and box.right*scale>=gap.right:
                return dict(instance=inst[0],master=master,datatype=mask,box_dbu=str(box))


def report(work,manifest):
    name=manifest['target']
    single_path=work/'checks/single'
    original_deck=json.loads((single_path/'invocation.json').read_text())['original_sha256']
    units,single=result(single_path,name,original_deck)
    if units%2000: raise ValueError('unsupported result grid')
    scale=units//2000
    traces=[]
    coverage=[]
    differences=[]
    single_rows=[]
    for (rule,shape),n in sorted(single.items()):
        action='review applicability'
        if rule==VOLTAGE_NOTICE: action='deck advisory'
        if rule=='H240.FB.EN.7': action='cell-level boundary rule; review original cell-level acceptance conditions'
        if rule in ROUTE_COMPLETION: action='check routed geometry at this location'
        single_rows.append(dict(rule=rule,bbox=str(bbox(shape)),count=n,action=action))
    table(work/'single-markers.csv',single_rows,['rule','bbox','count','action'])
    by_rule=Counter()
    for item in single_rows:
        by_rule[item['rule'],item['action']]+=item['count']
    table(work/'single-rules.csv',[dict(rule=r,count=n,action=a) for (r,a),n in sorted(by_rule.items())],
          ['rule','count','action'])
    cache={}
    seam_rows=[]
    gaps=[]
    contacts=[]
    footprint_rows=[]
    leaves=db.Layout()
    leaves.read(str(work/'leaves.gds'))
    with (work/'neighbors.csv').open() as f:
        site={r['master']:r['site'] for r in csv.DictReader(f)}
    # The original same-name cell has a private reference master in the fixture.
    if name in site: site['REF_'+name]=site[name]
    streamed_rows={}
    boundary_evidence={}
    for case in manifest['cases']:
        label=case['job']
        job=work/label
        if label not in cache:
            u,placed=result(job/'placed/checks/context','MGEN_CONTEXT',original_deck)
            if u!=units: raise ValueError('inconsistent DRC database units')
            cache[label]=[(rule,bbox(shape),n) for (rule,shape),n in placed.items() if rule!=VOLTAGE_NOTICE],placed
            insts,_=read_def(job/'fixture.def',allow_unplaced_probes=True)
            positions={i:(k,x,y,o) for i,k,x,y,o in insts}
            verify_stream(job/'placed.gds',positions)
            legality=(job/'placement.rpt').read_text()
            if not re.search(r'## (Total instances with placement violations: \d+|No violations found ##)',legality) or '## Summary:' not in legality:
                raise ValueError(f'missing placement qualification in {job}')
            invalid=set(re.findall(r'(?<!\w)(?:q_\d+_\d+|ENDCAP_\d+|WELLTAP_\d+)(?!\w)',legality))
            rows={}
            for master,x,y,n,step in re.findall(r'^ROW \S+ (\S+) (\d+) (\d+) \w+ DO (\d+) BY 1 STEP (\d+) 0', (job/'fixture.def').read_text(),re.M):
                rows.setdefault((master,int(y)),[]).append((int(x),int(n),int(step)))
            streamed_rows[label]=rows
            if label.startswith('edge-'):
                entries=[s.split('\t') for s in (job/'boundary-contacts.tsv').read_text().splitlines()]
                boundary_evidence[label]={entry[0]:entry for entry in entries}
                if len(entries)!=len(boundary_evidence[label]): raise ValueError('duplicate boundary probe')
            cache[label]=(*cache[label],positions,invalid)
        shapes,placed,positions,invalid=cache[label]
        insts=case['placements']
        unavailable=False
        if case['kind']=='boundary':
            entry=boundary_evidence[label][case['probe']]
            if entry[1:3]!=[case['neighbor'],case['request']]: raise ValueError('wrong boundary request')
            unavailable=entry[3]=='unavailable'
            if not unavailable:
                probe,master,side,cap,x,y,orient=entry
                if positions[cap][0]!=master: raise ValueError('unexpected endcap master')
                def record(inst,placement):
                    key,px,py,o=placement
                    box=leaves.cell(key).bbox(leaves.layer(108,0))
                    return [inst,key,px,py,o,box.width(),box.height()]
                insts=[record(probe,(name,114*int(x),480*int(y),orient)),record(cap,positions[cap])]
                target_box,cap_box=[bounds(i,1) for i in insts]
                seam=target_box & cap_box
                if seam.empty() or (seam.width() and seam.height()): raise ValueError('non-abutting endcap')
                if not seam.width() and not seam.height(): actual='corner'
                elif not seam.width(): actual='left' if cap_box.right==target_box.left else 'right'
                else: actual='below' if cap_box.top==target_box.bottom else 'above'
                if actual!=side: raise ValueError('wrong endcap side')
        ok=all(positions.get(i)==(k,x,y,o) for i,k,x,y,o,_,_ in insts)
        no_site=[]
        for inst,k,x,y,o,w,h in insts:
            key=site.get(k)
            if key in ('bcore','bcoreExt') and not any(step==114 and x>=sx and (x-sx)%step==0 and x+w<=sx+n*step
                    for sx,n,step in streamed_rows[label].get((key,y),())):
                no_site.append(inst)
        violations=sorted(set(no_site)|{v[0] for v in insts if v[0] in invalid})
        # Some derived rules mark a single object on one side of a seam.
        # Preserve these candidates as well as markers on the seam itself.
        if not case['pin']:
            for inst in (i for i in insts if i[1]==name):
                region=bounds(inst,scale)
                hits=Counter()
                for rule,marker,n in shapes:
                    if marker.touches(region):
                        hits[rule]+=n
                footprint_rows.extend(dict(case=case['id'],instance=inst[0],rule=rule,count=n,
                                           eligible=ok and not violations) for rule,n in sorted(hits.items()))
        rules=Counter()
        confirmed=False
        for j,inst in enumerate(insts):
            for other in insts[j+1:]:
                if name not in (inst[1],other[1]): continue
                box=bounds(inst,scale) & bounds(other,scale)
                if box.empty(): continue
                if box.width() and box.height(): raise ValueError('overlapping test instances')
                hit=Counter()
                for rule,marker,n in shapes:
                    if not marker.touches(box):
                        continue
                    hit[rule]+=n
                    if ok and not violations and rule in ('M1.S.4.1','M1.S.3.3') and box.height()==0 and box.width()>0:
                        lower,upper=sorted((inst,other),key=lambda v:v[3])
                        edges=[facing_m1(leaves,lower,marker,scale,False),facing_m1(leaves,upper,marker,scale,True)]
                        limit=120 if rule=='M1.S.4.1' else 76
                        if all(edges) and 0<marker.height()*1000/units<limit:
                            confirmed=True
                            gaps.append(dict(case=case['id'],rule=rule,marker_box=str(marker),
                                        gap_nm=marker.height()*1000/units,metal_edges=json.dumps(edges)))
                rules.update(hit)
                if not case['pin']:
                    for target,neighbor in ((inst,other),(other,inst)):
                        if target[1]!=name: continue
                        dx=(neighbor[2]-target[2])//114
                        dy=(neighbor[3]-target[3])//480
                        if box.width()==0 and box.height()==0:
                            side='corner'
                        elif box.width()==0:
                            side='right' if dx>0 else 'left'
                        else:
                            side='above' if dy>0 else 'below'
                        contacts.append(dict(case=case['id'],neighbor=neighbor[1],side=side,
                                        target_orientation=target[4],neighbor_orientation=neighbor[4],
                                        relative_x_sites=dx,relative_y_rows=dy,target_row_parity=(target[3]//480)%2,target_site_parity=(target[2]//114)%2,
                                        eligible=ok and not violations))

                seam_rows.append(dict(case=case['id'],a=inst[0],b=other[0],segment=str(box),
                                 def_match=ok,placement_violators=" ".join(violations),rule_hits=json.dumps(hit,sort_keys=True)))
        row=dict(case=case['id'],job=label,kind=case['kind'],neighbor=case['neighbor'],
                 requested_side=case.get('request',''),pin=case['pin'],offset=case['offset'],placements=' '.join(f'{i}:{k}@{x},{y}/{o}' for i,k,x,y,o,w,h in insts),def_match=ok,placement_violators=' '.join(violations),seam_hits=sum(rules.values()),
                 connectivity='',router_drc='',added_markers='',access_connection='',status='review seam candidates' if rules else 'no marker bbox touches seam')
        if rules and all(global_window(rule) for rule in rules):
            row['status']='window markers only on seam'
        if confirmed: row['status']='confirmed M1 seam violation'
        if case['pin']:
            u,routed=result(job/'routed/checks/context','MGEN_CONTEXT',original_deck)
            if u!=units: raise ValueError('inconsistent routed units')
            added=routed-placed
            for (rule,shape),n in sorted(added.items()):
                differences.append(dict(job=label,rule=rule,bbox=str(bbox(shape)),count=n))
            inst=insts[1]
            pin=case['pin']
            routed_def=(job/'routed.def').read_text()
            routed_insts,_=read_def(job/'routed.def')
            routed_positions={i:(k,x,y,o) for i,k,x,y,o in routed_insts}
            verify_stream(job/'routed.gds',routed_positions)
            ok=ok and placed_as_planned(routed_positions,case)
            row['def_match']=ok
            nets=re.search(r'^NETS \d+ ;(.*?)^END NETS',routed_def,re.M|re.S)[1]
            net=re.search(r'^- PORT\s+(.*?);',nets,re.M|re.S)
            terminals=re.findall(r'\( (\S+) (\S+) \)',net[1].split('+')[0]) if net else []
            connected=bool(net and sorted(terminals)==sorted([('PIN','PORT'),(inst[0],pin)]) and
                           '+ ROUTED' in net[1] and 'Found no problems or warnings.' in (job/'connectivity.rpt').read_text())
            router_counts=re.findall(r'#Total number of DRC violations =\s*(\d+)',(job/'fixture.log').read_text())
            router_drc=int(router_counts[-1]) if router_counts else None
            _,_,x,y,o,w,h=inst
            rot=db.Trans(ORIENT[o])
            bb=rot.trans(db.Box(0,0,w*scale,h*scale))
            transform=db.Trans(ORIENT[o],x*scale-bb.left,y*scale-bb.bottom)
            pending=False
            for (rule,shape),n in single.items():
                if rule not in ROUTE_COMPLETION: continue
                box=transform.trans(bbox(shape))
                # A changed but still overlapping result requires manual inspection.
                before=sum(v for (r,s),v in placed.items() if r==rule and bbox(s).touches(box))
                overlaps=sum(v for (r,s),v in routed.items() if r==rule and bbox(s).touches(box))
                pending |= bool(overlaps)
                traces.append(dict(job=label,pin=pin,rule=rule,single_box=str(bbox(shape)),routed_box=str(box),
                                   overlapping_placed_markers=before,overlapping_routed_markers=overlaps))
            row.update(connectivity=connected,router_drc=router_drc,added_markers=sum(added.values()),
                       status='open' if not connected else 'router DRC failure' if router_drc else 'review' if (added or pending or router_drc!=0 or pin in manifest.get('multiport',[])) else 'passed tested access')
        if violations: row['status']='uncovered: placement violation'
        if not ok: row['status']='uncovered: DEF mismatch'
        if case['pin']:
            row['access_connection']=('uncovered' if violations or not ok else 'passed' if
                                      row['connectivity'] and row['router_drc']==0 else 'failed')
        if unavailable:
            row.update(status='uncovered: no free boundary position',def_match=False)
        if manifest.get('before_tap_selection'):
            row['diagnostic_only']='before mandatory tap selection'
        coverage.append(row)
    table(work/'footprint-markers.csv',footprint_rows,['case','instance','rule','count','eligible'])
    table(work/'contacts.csv',contacts,['case','neighbor','side','target_orientation','neighbor_orientation','relative_x_sites','relative_y_rows','target_row_parity','target_site_parity','eligible'])
    table(work/'confirmed-gaps.csv',gaps,['case','rule','marker_box','gap_nm','metal_edges'])
    table(work/'coverage.csv',coverage,list(coverage[0]))
    table(work/'seams.csv',seam_rows,['case','a','b','segment','def_match','placement_violators','rule_hits'])
    table(work/'pin-rechecks.csv',traces,['job','pin','rule','single_box','routed_box','overlapping_placed_markers','overlapping_routed_markers'])
    table(work/'route-additions.csv',differences,['job','rule','bbox','count'])
    with (work/'neighbors.csv').open() as f:
        catalog=list(csv.DictReader(f))
    for item in catalog:
        b='REF_'+name if item['master']==name else item['master']
        observed_ids={c['case'] for c in contacts if c['neighbor']==b}
        observed=[r for r in coverage if r['case'] in observed_ids or (r['kind']!='pin' and r['neighbor']==b)]
        item.update(executed=len(observed),def_match=sum(r['def_match'] for r in observed),
                    placement_without_reported_case_violation=sum(r['def_match'] and not r['placement_violators'] for r in observed))
    if catalog: table(work/'neighbor-coverage.csv',catalog,list(catalog[0]))
    summary=dict(target=name,marker_units_per_um=units,single_raw=sum(single.values()),single_rules=len({r for r,_ in single}),
                 jobs=len(cache),case_status=dict(Counter(row['status'] for row in coverage)),
                 coverage_scope='Only listed placements. Marker bbox intersection is triage; it does not prove causality.',
                 uncovered=['unselected neighbors (neighbors.csv)','unlisted orientations, mask/site phases and offsets',
                 'unlisted mixed-neighbor junctions, multirow sites and boundary-cell contexts',
                 'unlisted pin environments and special multiple-port semantics unless independently verified'])
    placement=[r for r in coverage if r['kind']!='pin']
    access=[r for r in coverage if r['kind']=='pin']
    summary.update(single_advisory=sum(n for (r,_),n in single.items() if r==VOLTAGE_NOTICE),
                   standalone='review' if any(r!=VOLTAGE_NOTICE for r,_ in single) else 'passed',
                   abutment='failed' if any(r['status']=='confirmed M1 seam violation' for r in placement) else 'limited to exercised cases',
                   abutment_status=dict(Counter(r['status'] for r in placement)),
                   pin_status=dict(Counter(r['status'] for r in access)),
                   valid_pin_connections=sum(r['connectivity'] and r['def_match'] and not r['placement_violators'] for r in access),
                   selected_original_neighbors=sum(r['state']=='selected' and not r['master'].startswith('QUAL_PEER_') for r in catalog),
                   original_catalog=sum(not r['master'].startswith('QUAL_PEER_') for r in catalog))
    if manifest.get('before_tap_selection'):
        summary['verdict']='partial'
    elif gaps or any(r['status'] in ('open','router DRC failure') for r in access):
        summary['verdict']='failed'
    elif (summary['standalone']=='passed' and placement and all(r['def_match'] and not r['placement_violators'] for r in placement)
          and all(not cache[c['job']][0] for c in manifest['cases'] if not c['pin'])
          and access and all(r['status']=='passed tested access' for r in access)):
        summary['verdict']='passed tested scope'
    else:
        summary['verdict']='partial'
    (work/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('step',choices=['flatten','report','verdict'])
    p.add_argument('work',type=Path)
    a=p.parse_args()
    manifest=json.loads((a.work/'manifest.json').read_text())
    if a.step=='report':
        report(a.work,manifest)
    elif a.step=='verdict':
        status=json.loads((a.work/'summary.json').read_text())['verdict']
        raise SystemExit({'failed':1,'partial':3,'passed tested scope':0}[status])
    else:
        for label in (a.work/'jobs').read_text().splitlines():
            job=a.work/label
            for stage in (['placed','routed'] if label.startswith('access-') else ['placed']):
                flatten(job/(stage+'.gds'),job/stage/'context.gds')
