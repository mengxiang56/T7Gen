from collections import Counter,defaultdict
import csv
import gzip
import json
import re
import runpy
import shutil
from pathlib import Path
from run import HERE,ROOT,PLAN
from measure import write,global_window
from library_coverage import boundary_gaps
from routed_neighbor_report import positions
def read(path):
    with (gzip.open(path,'rt') if path.suffix=='.gz' else path.open()) as f:return list(csv.DictReader(f))
def emit(name,rows):
    write(HERE/name,list(rows[0]),rows)
def aggregate():
    catalogs=read(PLAN/'neighbors.csv');target=(PLAN/'top').read_text().strip()
    stats=defaultdict(Counter);requests=[];boundary=[];jobs=[];allcounts=Counter()
    poses_path=HERE/'raw/poses.csv.gz';rules=Counter();edge_counts=Counter();unique_poses=set()
    with gzip.open(poses_path,'wt',newline='') as dest:
        posewriter=None
        for gr,src in [('main',PLAN),('taps',HERE/'raw/tap-design'),('stagger',HERE/'raw/stagger-design')]:
            cases=json.loads((src/'manifest.json').read_text())['cases']
            for j in (src/'jobs').read_text().splitlines():
                base=ROOT/gr/j;tag=gr+'-'+j;folder=HERE/'raw/measured'/tag
                subset=[c for c in cases if c['job']==j]
                rejected={}
                for file in ROOT.glob(gr+'-*/'+j+'/refused.json'):
                    ref=json.loads(file.read_text());rejected.update({i:ref['rpt'] for i in ref['ids']})
                if not (folder/'job.json').exists():raise ValueError(('missing final physical records',tag))
                m=json.loads((folder/'job.json').read_text());d=Path(m['path'])
                jobs.append({k:(json.dumps(v,ensure_ascii=False) if isinstance(v,(dict,list)) else v) for k,v in m.items()})
                observed=read(folder/'observed.csv.gz')
                ledger={r['id']:r for r in read(folder/'markers.csv.gz')}
                rules.update({(tag,k[0],k):int(v['count']) for k,v in ledger.items()})
                bypair={}
                actual=positions(d/'routed.def')
                if j.startswith('edge-'):
                    # Use this particular measured frame even if a directional probe could not fit.
                    boundary.append(dict(job=j,result='uncovered',positions='',master='',direction=''))
                    ff=PLAN/j/'fixture.def'
                    if not ff.exists():ff.symlink_to(d/'fixture.def')
                for row in observed:
                    k=row['master'];i,n=row['dut'],row['neighbor'];side=row['side'];s=stats[k]
                    bypair[i,n]=row
                    if side not in ('above','below','right','left'):
                        s['corner_samples']+=1;continue
                    s['direct']+=1
                    for stage in ['placed','filled']:
                        if row[stage+'_gate']!='True':s[stage+'_gate_failed']+=1
                        else:s[stage+('_pass' if row[stage+'_pass']=='True' else '_fail')]+=1
                    if any(not global_window(r) for r in row['placed_seam_rules'].split()):s['placed_nonwindow_seam_contacts']+=1
                    if int(row['confirmed_m1']):s['placed_confirmed_m1_contacts']+=1
                    if int(row['seam_end']):s['placed_M1_end_hits_samples']+=1
                    unique_poses.add((k,side,row['target_orient'],row['neighbor_orient'],row['dx_sites'],row['dy_rows'],row['target_x_parity'],row['target_y_parity']))
                    if k!='@self':
                        if posewriter is None:
                            posewriter=csv.DictWriter(dest,row,lineterminator='\n');posewriter.writeheader()
                        posewriter.writerow(row)
                    allcounts[k]+=1
                if j.startswith('edge-'):
                    for row in observed:
                        if not row['master'].startswith('BOUNDARY') or not row['neighbor'].startswith('ENDCAP_'):continue
                        i,n=row['dut'],row['neighbor']
                        def describe(key):
                            pm,x,y,o=actual[key];return f'{key}:{pm}@{x},{y}/{o}'
                        side=row['side'] if row['side'] in ('above','below','right','left') else 'corner'
                        boundary.append(dict(job=j,result='observed',positions=describe(i)+' '+describe(n),master=row['master'],direction=side))
                for c in subset:
                    k=c['neighbor'];k='@self' if k==target else k.removeprefix('REF_')
                    if gr=='taps':k='TAPCELLL1R1BWP240H8P57PDSVT'
                    status='';proof='';real=''
                    if c['id'] in rejected:
                        status='checkPlace拒摆';proof=rejected[c['id']]
                    elif j.startswith('edge-'):
                        lines=[l.split() for l in (d/'boundary-contacts.tsv').read_text().splitlines() if l.split()[0]==c['probe']]
                        assert len(lines)==1
                        entry=lines[0]
                        if entry[3]=='unavailable':status='固定夹具未找到该摆位'
                        else:
                            row=bypair.get((c['probe'],entry[3]))
                            status='实际直拼' if row and row['side'] in ('above','below','left','right') else '角点或未直拼'
                            real=entry[3];proof=str(d/'boundary-contacts.tsv')
                    else:
                        a,*others=c['placements']
                        b=next((v for v in others if v[1].startswith('TAPCELLL1R1')),others[0]) if gr=='taps' else others[0]
                        row=bypair.get((a[0],b[0]))
                        if a[0] in actual and b[0] in actual:real=actual[b[0]][0]
                        if row and row['master']==k and row['side'] in ('above','below','left','right'):
                            exact=(actual[a[0]][3],actual[b[0]][3],int(row['dx_sites'])*114,int(row['dy_rows'])*480)==(a[4],b[4],b[2]-a[2],b[3]-a[3])
                            status='实际直拼' if exact else '实测其他偏移或朝向'
                        elif real and real!=b[1]:status='实际换型'
                        else:status='隔离或未实现直接相邻'
                    stats[k]['requested']+=1
                    if status=='checkPlace拒摆':stats[k]['checkPlace_refused']+=1
                    elif status!='实际直拼':stats[k]['requested_other']+=1
                    requests.append(dict(group=gr,job=j,id=c['id'],master=k,kind=c['kind'],request=c.get('request',''),requested_placements=json.dumps(c['placements'],separators=(',',':')),status=status,actual_neighbor=real,evidence=proof))
    emit('requests.csv.gz',requests);emit('jobs.csv',jobs)
    raw=HERE/'raw'
    from flow.gaps import run as uncovered
    from flow.excluded import table as exclusions
    uncovered(PLAN,raw)
    exclusions(PLAN,raw)
    for file in ['untested-poses.csv.gz','static-refusals.csv.gz','ordinary-corners-unmeasured.csv.gz']:
        shutil.copyfile(raw/file,HERE/file)
    shutil.copyfile(poses_path,HERE/'observed-direct.csv.gz')
    boundary_gaps(PLAN,HERE,boundary,catalogs,target)
    for row in read(HERE/'boundary-site-gaps.csv.gz'):
        if row['neighbor_side']=='corner':continue
        k=row['master'];s=stats[k]
        for col in ['tested_x_y_orientation','untried_x_y_orientation','excluded_fixed_geometry_xy','excluded_target_rail_or_mask_xy']:
            s[col]+=len(row[col].split())
        s['cap_faces']+=1
    gaps={r['master']:r for r in read(raw/'untested-counts.csv')}
    refused={r['master']:r for r in read(raw/'static-refusal-counts.csv')}
    unique=Counter(v[0] for v in unique_poses)
    summary=[];tot=Counter()
    for cat in catalogs:
        k=cat['master'];s=stats[k]
        iscap=k.startswith('BOUNDARY')
        legal_refused=bool(s['cap_faces'] and not s['direct'] and not s['tested_x_y_orientation'] and not s['untried_x_y_orientation'] and (s['excluded_fixed_geometry_xy'] or s['excluded_target_rail_or_mask_xy']))
        def decision(stage):
            if s[stage+'_pass'] and s[stage+'_fail']:return '部分通过、部分失败'
            if s[stage+'_pass']:return '所测通过'
            if s[stage+'_fail']:return '所测失败'
            return '六种端帽夹具内合法拒摆' if legal_refused else '未覆盖'
        row=dict(master=k,site=cat['site'],placed_verdict=decision('placed'),filled_verdict=decision('filled'),positive_contacts=s['direct'],
            observed_pose_signatures=unique[k],placed_pass=s['placed_pass'],placed_fail=s['placed_fail'],placed_gate_failed=s['placed_gate_failed'],placed_M1_end_hit_contacts=s['placed_M1_end_hits_samples'],placed_confirmed_M1_contacts=s['placed_confirmed_m1_contacts'],placed_nonwindow_seam_contacts=s['placed_nonwindow_seam_contacts'],filled_pass=s['filled_pass'],filled_fail=s['filled_fail'],filled_gate_failed=s['filled_gate_failed'],
            requested_cases=s['requested'],checkPlace_refused=s['checkPlace_refused'],other_requested_outcomes=s['requested_other'],corner_contacts=s['corner_samples'],
            untested_positive=(s['untried_x_y_orientation'] if iscap else int(gaps.get(k,{}).get('feasible_by_static_filters_unmeasured_poses',0))),
            cm0b_static_refusals=(0 if iscap else int(gaps.get(k,{}).get('cm0b_excluded_unmeasured',0))),
            excluded_cap_fixed_origins=s['excluded_fixed_geometry_xy'],excluded_cap_phase_origins=s['excluded_target_rail_or_mask_xy'])
        for why in ['LEF_SYMMETRY','M1_MASK_X_PARITY','BASE_RAIL_ROW_PHASE','OVERLAPPING_PG_RAIL_MISMATCH']:row[why]=int(refused.get(k,{}).get(why,0))
        summary.append(row)
    planned={(g,j) for g in ('main','stagger','taps') for j in (ROOT/g/'jobs').read_text().split()}
    assert len(summary)==1122 and len(jobs)==len(planned)
    assert {(row['group'],row['job']) for row in jobs}==planned
    emit('coverage-1122.csv',summary)
    s=dict(fixtures=len(jobs),main_cases=sum(r['group']=='main' for r in requests),tap_cases=sum(r['group']=='taps' for r in requests),
           stagger_cases=sum(r['group']=='stagger' for r in requests),positions=sum(r['positive_contacts'] for r in summary),stages={st:dict(Counter(r[st+'_verdict'] for r in summary)) for st in ['placed','filled']},
           rejected=sum(r['checkPlace_refused'] for r in summary),self=dict(stats['@self']),
           gaps=sum(r['untested_positive'] for r in summary),fixture_totals={k:sum(int(r[k]) for r in jobs) for k in ('placed_physical','physical_markers','router_drc','nets','routed_expected','signal_pins')},whole_clean=sum(r['exit_code']==0 for r in jobs))
    (HERE/'summary.json').write_text(json.dumps(s,indent=2,ensure_ascii=False)+'\n')
