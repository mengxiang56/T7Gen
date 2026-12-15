"""Prepare and run the three qualification fixture groups."""
import json, shutil, subprocess, sys
from pathlib import Path
import run

def setup():
    if not (ROOT/'main/localeda.py').exists():
        run.setup()
    from stagger import setup_stagger
    if not (ROOT/'stagger/localeda.py').exists():setup_stagger()
    if not (ROOT/'taps/localeda.py').exists():
        cases=run.SRC/'catalog_tap_cases.json'
        names=sorted({k for c in json.loads(cases.read_text()) for k,*_ in c['cells'] if k!='@target'})
        src=RAW/'tap-design'
        if not (src/'manifest.json').exists():subprocess.run([sys.executable,run.SRC/'qualify_cell.py',run.KIT,run.DUT/'single.gds',run.DUT/'single.lef',src,'--library-abutment','--explicit-only','--abutment-only','--cases',cases,*[a for n in names for a in ('--neighbor',n)]],check=True)
        run.prepare(src,ROOT/'taps')
        for n in ('qualification_native.sh','qualification_eda.sh','localeda.py','route_fixture.tcl'):shutil.copyfile(ROOT/'main'/n,ROOT/'taps'/n)
def jobs():
    return [ROOT/g/j for g in ('main','stagger','taps') for j in (ROOT/g/'jobs').read_text().split()]
def process(base):
    from recover import save
    from slots import finish
    from controls import check
    if not (base/'selected').exists():
        run.run_job(base);save(base)
    if not (base/'selected').exists():raise RuntimeError('No verified placement: '+str(base))
    from repair import repair
    repair(base)
    finish(base)
    d=Path((base/'selected').read_text())
    run.drc(d.parent,d/'routed')
    check(base)
    print('SIGNED',base.parent.name,base.name,d,flush=True)
