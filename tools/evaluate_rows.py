"""Run LVS on archived candidates or import matching LVS reports."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(repo / 'qualification' / 'h240'))
sys.path.insert(0, str(repo / 'runtime' / 'h240_lef'))

from check_layout import check as calibre, lvs_input_hashes
from prepare_routed_fixture import isolated_body_port_model
from row_sweep import fingerprint, save_index


def verify(work,pdk,cell):
    body_model=isolated_body_port_model(work/'single.gds')
    if body_model=='library-supplies':
        from separate_power import local_lvs_inputs
        local_lvs_inputs(work,work/'device-rows',work/'local-power')
        if calibre(pdk,work/'local-power',work/'local-check','lvs',cell,'body'):
            raise ValueError('row-specific power LVS failed before same-name supply joining')
    if calibre(pdk,work,work/'reports','lvs',cell,body_model)>1:
        raise ValueError(f'LVS did not finish in {work}')


def verify_inputs(invocation, source, model):
    if invocation.get('port_model') != model:
        raise ValueError(f'LVS evidence in {source} requires port model {model}')
    for key, digest in lvs_input_hashes(source).items():
        if invocation.get(key) != digest:
            raise ValueError(f'LVS evidence in {source} does not match {key}')


def read_evidence(work,cell):
    lvs=json.loads((work/'reports/lvs/invocation.json').read_text())
    if lvs['top']!=cell or lvs['returncode'] or lvs['status'] not in ('correct','incorrect'):
        raise ValueError(f'incomplete LVS evidence in {work}')
    summary=dict(lvs=lvs['status'])
    model=isolated_body_port_model(work/'single.gds')
    verify_inputs(lvs,work,model)
    if model=='library-supplies':
        local=json.loads((work/'local-check/lvs/invocation.json').read_text())
        if local['status']!='correct' or local['returncode'] or local['top']!=cell:
            raise ValueError('missing physical row supply proof')
        verify_inputs(local,work/'local-power','body')
        summary['local_supply_lvs']='correct'
    return summary


def record(root,work,digest,summary):
    dest=root/'verification'/digest
    dest.mkdir(parents=True,exist_ok=True)
    files=['reports/lvs/lvs.rep','reports/lvs/invocation.json']
    if 'local_supply_lvs' in summary:
        files+=['device-rows','local-power/single.cdl','local-power/single.gds',
                'local-check/lvs/lvs.rep','local-check/lvs/invocation.json']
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


def evaluate(root,pdk,imports,primary_only=False):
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
            if isolated_body_port_model(gds)=='library-supplies':
                for alias in aliases:
                    if alias.get('local_supply_lvs')!='correct':
                        alias['lvs']='unverified'

            if imports:
                work=imports/digest
                if not work.is_dir(): continue
                if (fingerprint(work/'single.gds')!=digest or
                    (work/'single.cdl').read_bytes()!=(root/'single.cdl').read_bytes()):
                    raise ValueError(f'report inputs do not match {gds}')
                summary=read_evidence(work,index['cell'])
                record(root,work,digest,summary)
            else:
                if candidate['lvs']!='unverified': continue
                # Preserve any incomplete EDA work for diagnosis.
                work=Path(tempfile.mkdtemp(prefix='row-verify-',dir=root))
                shutil.copyfile(gds,work/'single.gds');shutil.copyfile(root/'single.cdl',work/'single.cdl')
                rows=gds.with_suffix('.device-rows')
                if rows.is_file(): shutil.copyfile(rows,work/'device-rows')
                try:
                    verify(work,pdk,index['cell'])
                    summary=read_evidence(work,index['cell'])
                    record(root,work,digest,summary)
                    shutil.rmtree(work)
                except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                    # Keep partial results. One failed fixture must not discard
                    # this cell's completed LVS or the later candidates.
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
    parser.add_argument('--primary-only',action='store_true')
    args=parser.parse_args()
    evaluate(args.archive,args.pdk.resolve() if args.pdk else None,args.import_reports,args.primary_only)
