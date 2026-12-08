"""Combine qualified contacts and enumerate untested edge offsets on the H240 grid."""
import argparse
from collections import Counter, defaultdict
import csv
import gzip
import json
from pathlib import Path
import re
from qualify_cell import MACRO,table
from qualification_report import global_window

ORIENTATIONS=('N','FS','FN','S')


def read(path):
    with path.open() as f: return list(csv.DictReader(f))


def ranges(values):
    out=[]
    for value in values:
        if out and out[-1][1]+1==value: out[-1][1]=value
        else: out.append([value,value])
    return ' '.join(str(a) if a==b else f'{a}..{b}' for a,b in out)


def rails(body,width):
    result={}
    for n,data in re.findall(r'^\s*PIN (VDD|VSS)\s*\n(.*?)^\s*END \1[ \t]*$',body,re.M|re.S):
        for layer,geom in re.findall(r'LAYER (\w+) ;(.*?)(?=\bLAYER |\bEND\b)',data,re.S):
            if layer!='M0':continue
            for a,b,c,d in re.findall(r'RECT (?:MASK \d+ )?([-.\d]+) ([-.\d]+) ([-.\d]+) ([-.\d]+) ;',geom):
                y=(float(b)+float(d))/.480
                if float(a)<=0 and float(c)>=width*.057-1e-8 and abs(y-round(y))<1e-5:
                    result[round(y)]=n
    return result


def boundary_gaps(work,out,boundary,catalog,name):
    """List alternative contact origins in the actual six core outlines.
    Fixed endcaps and cut rows are preserved; replaceable row fillers are ignored.
    """
    from surround import read_def
    from library_abutment import rail_and_track
    abstracts={m[1]:m[2] for m in MACRO.finditer((work/'delivered.lef').read_text())}
    from qualify_cell import describe
    macro=abstracts[name]
    target=describe(macro)
    tw,th=target['w'],target['h']
    bottom,phases=rail_and_track(macro)
    dims={r['master']:(int(r['width']),int(r['height'])) for r in catalog}
    known=defaultdict(set)
    for b in boundary:
        if b['result'].startswith('uncovered'):continue
        probe,cap=b['positions'].split()
        coords=probe.split('@')[-1]
        xy,o=coords.split('/')
        x,y=map(int,xy.split(','))
        known[b['job'],cap.split(':')[0],b['direction']].add((x//114,y//480,o))
    with gzip.open(out/'boundary-site-gaps.csv.gz','wt',newline='') as fp:
        writer=csv.writer(fp)
        writer.writerow(['job','cap_instance','master','cap_x_site','cap_row','cap_orientation','neighbor_side',
                         'tested_x_y_orientation','untried_x_y_orientation','excluded_fixed_geometry_xy','excluded_target_rail_or_mask_xy'])
        for j in sorted({b['job'] for b in boundary}):
            f=work/j/'fixture.def'
            rows=defaultdict(list)
            for x,y,n in re.findall(r'^ROW \S+ core (\d+) (\d+) \w+ DO (\d+) BY 1 STEP 114 0',f.read_text(),re.M):
                rows[int(y)//480].append((int(x)//114,int(x)//114+int(n)))
            caps=[(i,k,x//114,y//480,o,*dims[k]) for i,k,x,y,o in read_def(f,True)[0] if i.startswith('ENDCAP_')]
            cap_spans=defaultdict(list)
            for i,k,x,y,o,w,h in caps:
                for yy in range(y,y+h):cap_spans[yy].append((x,x+w))
            for inst,k,l,d,ori,w,h in caps:
                for side in ('left','right','above','below','corner'):
                    if side in ('left','right'):
                        pts=[(l+w if side=='left' else l-tw,y) for y in range(d-th+1,d+h)]
                    elif side in ('above','below'):
                        pts=[(x,d-th if side=='above' else d+h) for x in range(l-tw+1,l+w)]
                    else:pts=[(x,y) for x in (l+w,l-tw) for y in (d+h,d-th)]
                    opened=[];blocked=[];forbidden=[]
                    used=known[j,inst,side]
                    for x,y in pts:
                        if (not all(any(a<=x and x+tw<=b for a,b in rows[yy]) for yy in range(y,y+th))
                            or any(x<b and a<x+tw for yy in range(y,y+th) for a,b in cap_spans[yy])):
                            blocked.append(f'{x},{y}');continue
                        valid=[]
                        for o in ORIENTATIONS:
                            v=o in ('S','FS');flip=o in ('FN','S')
                            if (v and 'X' not in target['sym']) or (flip and 'Y' not in target['sym']):continue
                            ground=bottom=='VSS'
                            if v and th%2:ground=not ground
                            if bottom and ground!=bool(y%2):continue
                            if (x+tw*flip)%2 not in phases:continue
                            valid.append(o)
                        if not valid:forbidden.append(f'{x},{y}')
                        opened.extend(f'{x},{y},{o}' for o in valid if (x,y,o) not in used)
                    writer.writerow([j,inst,k,l,d,ori,side,' '.join(f'{x},{y},{o}' for x,y,o in sorted(used)),
                                     ' '.join(opened),' '.join(blocked),' '.join(forbidden)])


def make(work,output,extra):
    output.mkdir(parents=True,exist_ok=True)
    name=(work/'top').read_text().strip()
    catalog=read(work/'neighbors.csv')
    lef={m[1]:m[2] for m in MACRO.finditer((work/'cell-library.lef').read_text())}
    plan=json.loads((work/'manifest.json').read_text())
    target=next(i for c in plan['cases'] for i in c['placements'] if i[1]==name)
    tw,th=target[-2]//114,target[-1]//480
    def original(n):return name if n=='REF_'+name else n
    states=defaultdict(Counter); tested=defaultdict(set); tried=defaultdict(set); ids=defaultdict(lambda:defaultdict(list))
    local_rules=defaultdict(set); boundary=[]; observed_sides=defaultdict(set)
    main_status=Counter()
    for label,w in [('main',work)]+extra:
        if json.loads((w/'manifest.json').read_text()).get('before_tap_selection'): raise ValueError('diagnostic controls cannot certify coverage')
        coverage={r['case']:r for r in read(w/'coverage.csv')}
        candidates=defaultdict(set)
        for row in read(w/'seams.csv'):
            candidates[row['case']].update(k for k in json.loads(row['rule_hits']) if not global_window(k))
        for case,row in coverage.items():
            if row['neighbor']==name or row['kind']=='pin':continue
            master=original(row['neighbor'])
            status=row['status']
            if status.startswith('uncovered'): outcome='uncovered'
            elif status.startswith('confirmed'):outcome='failed'
            elif status=='review seam candidates':outcome='review'
            elif status in ('window markers only on seam','no marker bbox touches seam'):outcome='screen_pass'
            else:raise ValueError(status)
            states[master][outcome]+=1
            ids[master][outcome].append(f'{label}/{case}')
            if outcome in ('failed','review'):local_rules[master].update(candidates[case])
            if label=='main':main_status[outcome]+=1
            if row['kind']=='boundary':
                boundary.append(dict(master=master,job=row['job'],case=case,direction=row['requested_side'],positions=row['placements'],result=status))
        for r in read(w/'contacts.csv'):
            if r['neighbor']==name:continue
            n=original(r['neighbor']);dx=int(r['relative_x_sites']);dy=int(r['relative_y_rows'])
            key=(r['side'],r['target_orientation'],r['neighbor_orientation'],int(r['target_site_parity']),int(r['target_row_parity']),dx,dy)
            tried[n].add(key)
            if r['eligible']=='True':tested[n].add(key);observed_sides[n].add(r['side'])
    table(output/'boundary-directions.csv',boundary,['master','job','case','direction','positions','result'])
    if boundary:boundary_gaps(work,output,boundary,catalog,name)
    boundaries_with_edge_space=set()
    if boundary:
        with gzip.open(output/'boundary-site-gaps.csv.gz','rt') as f:
            for row in csv.DictReader(f):
                if row['neighbor_side']!='corner' and any(row[k] for k in ('tested_x_y_orientation','untried_x_y_orientation','excluded_target_rail_or_mask_xy')):
                    boundaries_with_edge_space.add(row['master'])
    base=rails(lef[name],tw);summary=[]; categories=Counter()
    with gzip.open(output/'placement-gaps.csv.gz','wt',newline='') as fp:
        writer=csv.writer(fp)
        writer.writerow(['master','neighbor_side','target_orient','neighbor_orient','target_x_site_parity','target_y_row_parity','varying_offset','valid_tested','attempted_ineligible_only','untested_other','untested_PG_conflict'])
        for row in catalog:
            n=row['master'];c=states[n];nw,nh=int(row['width']),int(row['height'])
            b=rails(lef['REF_'+n if n==name else n],nw)
            seen=failed_attempt=miss=conflict=0
            if not n.startswith('BOUNDARY'):
                for side in ('left','right','above','below'):
                    horizontal=side in ('left','right')
                    offsets=(range(1-nh,th) if horizontal else range(1-nw,tw))
                    for to in ORIENTATIONS:
                        tr={th-y if to in ('FS','S') else y:k for y,k in base.items()}
                        for no in ORIENTATIONS:
                            nr={nh-y if no in ('FS','S') else y:k for y,k in b.items()}
                            disallowed={}
                            for v in offsets:
                                dy=v if horizontal else (th if side=='above' else -nh)
                                disallowed[v]=any(dy+y in tr and tr[dy+y]!=s for y,s in nr.items())
                            for xp in (0,1):
                                for yp in (0,1):
                                    groups=[[],[],[],[]]
                                    for v in offsets:
                                        dx=(-nw if side=='left' else tw) if horizontal else v
                                        dy=v if horizontal else (th if side=='above' else -nh)
                                        key=side,to,no,xp,yp,dx,dy
                                        group=0 if key in tested[n] else 1 if key in tried[n] else 3 if disallowed[v] else 2
                                        groups[group].append(v)
                                    seen+=len(groups[0]);failed_attempt+=len(groups[1]);miss+=len(groups[2]);conflict+=len(groups[3])
                                    writer.writerow([n,side,to,no,xp,yp,'dy_rows' if horizontal else 'dx_sites',*[ranges(g) for g in groups]])
            decision=('已确认失败' if c['failed'] else '已测有局部标记待归因' if c['review'] else
                      '已测接缝筛查通过' if c['screen_pass'] else '未获有效最终摆位')
            categories[decision]+=1
            summary.append(dict(master=n,site=row['site'],height_rows=nh,width_sites=nw,conclusion=decision,
                         passed_screen=c['screen_pass'],confirmed_failed=c['failed'],needs_review=c['review'],invalid_or_missing=c['uncovered'],
                         effective_directions=' '.join(sorted(observed_sides[n])),review_or_failure_rules=' '.join(sorted(local_rules[n])),
                         master_proven_ineligible='否' if observed_sides[n] else '未证明',
                         witnessed_contact='仅角点' if observed_sides[n]=={'corner'} else '有正长度接边' if observed_sides[n] else '无',
                         edge_exclusion_in_tested_outlines=('固定端帽或行外阻挡所有正长度接边位置' if
                         n.startswith('BOUNDARY') and observed_sides[n]=={'corner'} and n not in boundaries_with_edge_space else ''),
                         distinct_valid_edge_poses=seen if not n.startswith('BOUNDARY') else '',
                         attempted_ineligible_poses=failed_attempt if not n.startswith('BOUNDARY') else '',
                         untested_other_poses=miss if not n.startswith('BOUNDARY') else '',untested_conflicting_rail_poses=conflict if not n.startswith('BOUNDARY') else '',
                         gap_details='boundary-directions.csv / boundary-site-gaps.csv.gz' if n.startswith('BOUNDARY') else 'placement-gaps.csv.gz',
                         pass_cases=' '.join(ids[n]['screen_pass']),fail_cases=' '.join(ids[n]['failed']),
                         review_cases=' '.join(ids[n]['review']),uncovered_cases=' '.join(ids[n]['uncovered'])))
    table(output/'master-coverage.csv',summary,list(summary[0]))
    result=dict(target=name,original_masters=len(summary),master_status=categories,main_original_case_status=main_status,
                examples_of_whole_master_ineligible=0,extra_sources=[k for k,w in extra])
    (output/'library-summary.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('main',type=Path);p.add_argument('out',type=Path)
    p.add_argument('--extra',action='append',nargs=2,default=[],metavar=('LABEL','WORK'))
    a=p.parse_args();make(a.main,a.out,[(l,Path(w)) for l,w in a.extra])
