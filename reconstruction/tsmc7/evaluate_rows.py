"""Verify archived candidates in a local EDA environment or import matched reports."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
from catalog_settings import CatalogSettings, write_route
import tempfile

from check_fixture_result import check
from check_layout import check as calibre
from configure_fixture_fill import configure
from fixture_drc_input import flatten
from prepare_routed_fixture import isolated_body_port_model, prepare
from row_sweep import fingerprint, save_index

HERE=Path(__file__).resolve().parent


def verify(work,pdk,cell,array):
    body_model=isolated_body_port_model(work/'single.gds')
    if body_model=='library-supplies':
        from separate_power import local_lvs_inputs
        local_lvs_inputs(work,work/'device-rows',work/'local-power')
        if calibre(pdk,work/'local-power',work/'local-check','lvs',cell,'body'):
            raise ValueError('row-specific power LVS failed before same-name supply joining')
    for stage in ('lvs','single'):
        if calibre(pdk,work,work/'reports',stage,cell,body_model if stage=='lvs' else 'physical')>1:
            raise ValueError(f'{stage} verification did not finish in {work}')
    if not array:
        return
    fixture=work/'fixture'
    prepare(pdk,work/'single.gds',fixture)
    write_route(fixture/'route_fixture.tcl')
    env={**os.environ,'N7_ROOT':str(pdk),'MGEN_FIXTURE':'1','MGEN_SITES':(fixture/'sites').read_text().strip()}
    with (fixture/'fixture.log').open('w') as log:
        subprocess.run(['innovus','-nowin','-batch','-files',HERE/'surround.tcl'],cwd=fixture,
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    flatten(fixture/'leaves.gds',work/'placed/context.gds',placement=fixture/'fixture.def')
    flatten(fixture/'routed.gds',work/'routed/context.gds')
    for stage in ('placed','routed'):
        if calibre(pdk,work/stage,work/(stage+'-reports'),'context','MGEN_CONTEXT')>1:
            raise ValueError(f'incomplete {stage} DRC')
    routed=work/'routed'
    configure(pdk/'rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a',routed/'fill.pvl',fixture/'routed.def')
    with (routed/'fill.log').open('w') as log:
        subprocess.run(CatalogSettings.load().fill_command(),cwd=routed,env=env,
                       stdout=log,stderr=subprocess.STDOUT,check=True)
    flatten(routed/'context.gds',work/'filled/context.gds',fill=routed/'BEOL.gds')
    if calibre(pdk,work/'filled',work/'filled-reports','context','MGEN_CONTEXT')>1:
        raise ValueError('incomplete filled-array DRC')
    if body_model=='library-supplies':
        from check_pg_array import run
        run(pdk,work/'single.gds',cell,work/'pg-array')


def read_evidence(work,cell):
    def invocation(stage):
        doc=json.loads((work/'reports'/stage/'invocation.json').read_text())
        if doc['top']!=cell or doc['returncode'] or doc['status'] not in (
                ('correct','incorrect') if stage=='lvs' else ('clean','markers')):
            raise ValueError(f'incomplete {stage} evidence in {work}')
        return doc
    summary=dict(lvs=invocation('lvs')['status'])
    if isolated_body_port_model(work/'single.gds')=='library-supplies':
        local=json.loads((work/'local-check/lvs/invocation.json').read_text())
        if (local['status']!='correct' or local['returncode'] or local['port_model']!='body'
                or local['top']!=cell or invocation('lvs')['port_model']!='library-supplies'):
            raise ValueError('missing physical row supply proof')
        for invocation_data,source in [(local,work/'local-power'),(invocation('lvs'),work)]:
            for filename in ('single.gds','single.cdl'):
                if invocation_data.get(filename+'_sha256')!=hashlib.sha256((source/filename).read_bytes()).hexdigest():
                    raise ValueError('supply LVS evidence does not match '+str(source/filename))
        summary['local_supply_lvs']='correct'
    single=invocation('single')
    summary.update(single_drc=single['status'],single_markers=single['results'])
    if (work/'filled-reports/context/invocation.json').is_file():
        result=check(work)
        if 'local_supply_lvs' in summary:
            pg_file=work/'pg-array/result.json'
            pg=json.loads(pg_file.read_text())
            if pg.get('gds_sha256')!=hashlib.sha256((work/'single.gds').read_bytes()).hexdigest():
                raise ValueError('PG evidence does not match the input GDS')
            summary.update(pg_array=pg,pg_passed=pg['passed'])
            result['passed'] &= pg['passed']
        summary.update(drc='passed' if result['passed'] else 'failed',connected=result['connected'],
                       router_drc=result['router_drc'],filled_geometry=sum(result['violations'].values()),
                       checks=result['checks'],core_voltage_notices=result['core_voltage_notices'],
                       violations=result['violations'])
    return summary


def record(root,work,digest,summary):
    dest=root/'verification'/digest
    dest.mkdir(parents=True,exist_ok=True)
    files=['reports/lvs/lvs.rep','reports/single/DRC.rep','reports/single/DRC_RES.db',
           'reports/lvs/invocation.json','reports/single/invocation.json']
    if 'local_supply_lvs' in summary:
        files+=['device-rows','local-power/single.cdl','local-power/single.gds',
                'local-check/lvs/lvs.rep','local-check/lvs/invocation.json']
    if 'filled_geometry' in summary:
        for stage in ('placed','routed'):
            for name in ('invocation.json','DRC.rep','DRC_RES.db'):
                files.append(f'{stage}-reports/context/{name}')
        files+=['fixture/generated-macro.lef','fixture/connectivity.rpt','fixture/fixture.log',
                'fixture/fixture.def','fixture/routed.def','routed/fill.log',
                'filled/context.gds','filled-reports/context/DRC.rep','filled-reports/context/DRC_RES.db',
                'filled-reports/context/invocation.json']
    if 'pg_array' in summary:
        files += ['pg-array/'+f for f in ('result.json','rails.csv','mesh.csv','physical-pg.json',
                  'fixture/pg-special.def','fixture/pg-special.rpt','fixture/fixture.log',
                  'fixture/routed.gds','routed/fill.log','flat-lvs/reports/lvs/invocation.json',
                  'flat-lvs/reports/lvs/lvs.rep','flat-lvs/single.cdl','reports/context/invocation.json',
                  'reports/context/DRC.rep','reports/context/DRC_RES.db')]
    for name in files:
        src=work/name;target=dest/name
        target.parent.mkdir(parents=True,exist_ok=True)
        if src.suffix in ('.json','.lef','.rpt'):
            shutil.copyfile(src,target)
        else:
            with src.open('rb') as f, gzip.open(str(target)+'.gz','wb') as gz: shutil.copyfileobj(f,gz)
    summary['evidence']=str((dest/'result.json').relative_to(root))
    (dest/'result.json').write_text(json.dumps(dict(summary,geometry=digest,
        source_sha256=hashlib.sha256((work/'single.cdl').read_bytes()).hexdigest()),indent=2)+'\n')


def evaluate(root,pdk,imports,arrays,primary_only=False):
    import fcntl
    root=root.resolve()
    with (root/'.evaluation.lock').open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX)
        index=json.loads((root/'index.json').read_text())
        grouped={}
        for run in index['runs']:
            for c in run['candidates']:
                grouped.setdefault(c['geometry'],[]).append(c)
        incomplete=[]
        for digest,aliases in grouped.items():
            primary=any(a['primary'] for a in aliases)
            if primary_only and not primary: continue
            candidate=aliases[0]
            gds=root/candidate['file']
            if fingerprint(gds)!=digest: raise ValueError(f'archive GDS changed: {gds}')
            array=arrays=='all' or (arrays=='primary' and primary)
            if isolated_body_port_model(gds)=='library-supplies':
                for alias in aliases:
                    if alias.get('local_supply_lvs')!='correct':
                        alias['lvs']='unverified'
                    if 'pg_passed' not in alias or alias['lvs']=='unverified':
                        alias['drc']='unverified'

            if imports:
                work=imports/digest
                if not work.is_dir(): continue
                if (fingerprint(work/'single.gds')!=digest or
                    (work/'single.cdl').read_bytes()!=(root/'single.cdl').read_bytes()):
                    raise ValueError(f'report inputs do not match {gds}')
                summary=read_evidence(work,index['cell'])
                if 'filled_geometry' not in summary and 'filled_geometry' in candidate: continue
                record(root,work,digest,summary)
            else:
                if candidate['lvs']!='unverified' and (not array or candidate['drc']!='unverified'): continue
                # Preserve any incomplete EDA work for diagnosis.
                work=Path(tempfile.mkdtemp(prefix='row-verify-',dir=root))
                shutil.copyfile(gds,work/'single.gds');shutil.copyfile(root/'single.cdl',work/'single.cdl')
                rows=gds.with_suffix('.device-rows')
                if rows.is_file(): shutil.copyfile(rows,work/'device-rows')
                try:
                    verify(work,pdk,index['cell'],array)
                    summary=read_evidence(work,index['cell'])
                    record(root,work,digest,summary)
                    shutil.rmtree(work)
                except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                    # Keep partial results. One failed fixture must not discard
                    # this cell's completed single checks or the later candidates.
                    message=f'{work.name}: {error}'
                    incomplete.append(message)
                    try:
                        summary=read_evidence(work,index['cell'])
                        record(root,work,digest,summary)
                    except (OSError, ValueError, KeyError):
                        summary={}
                    summary['incomplete_verification']=message
            for a in aliases:
                a.pop('incomplete_verification',None)
                a.update(summary)
            save_index(root,index)
        if incomplete:
            raise RuntimeError('incomplete verification jobs\n'+'\n'.join(incomplete))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive',type=Path)
    mode=parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--pdk',type=Path)
    mode.add_argument('--import-reports',type=Path,help='per-geometry directories with exact inputs and EDA reports')
    parser.add_argument('--arrays',choices=('none','primary','all'),default='primary')
    parser.add_argument('--primary-only',action='store_true')
    args=parser.parse_args()
    evaluate(args.archive,args.pdk.resolve() if args.pdk else None,args.import_reports,args.arrays,args.primary_only)
