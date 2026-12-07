"""Qualify separated H240 rails in a second 30-instance, signal-routed PG array."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
from catalog_settings import CatalogSettings, write_route

from check_fixture_result import routing_result
from check_layout import check as calibre
from configure_fixture_fill import configure
from fixture_drc_input import flatten
from prepare_routed_fixture import prepare
from pg_array_lvs import inputs as flat_lvs_inputs
from qualification_report import result, VOLTAGE_NOTICE
from verify_pg_rails import trace

HERE=Path(__file__).resolve().parent


def run(pdk, gds, cell, work, source=None):
    fixture=work/'fixture'
    prepare(pdk,gds,fixture)
    write_route(fixture/'route_fixture.tcl')
    shutil.copyfile(HERE/'pg_fixture.tcl',fixture/'pg_fixture.tcl')
    env={**os.environ,'N7_ROOT':str(pdk),'MGEN_FIXTURE':'1','STDGEN_PG_FIXTURE':'1',
         'MGEN_SITES':(fixture/'sites').read_text().strip()}
    with (fixture/'fixture.log').open('w') as log:
        subprocess.run(['innovus','-nowin','-batch','-files',HERE/'surround.tcl'],
                       env=env,cwd=fixture,stdout=log,stderr=subprocess.STDOUT,check=True)
    trace(fixture/'routed.gds',fixture/'pg-special.def',cell,work)
    routed=work/'routed'
    flatten(fixture/'routed.gds',routed/'context.gds')
    configure(pdk/'rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a',routed/'fill.pvl',
              fixture/'routed.def',use_pr_boundary=True)
    with (routed/'fill.log').open('w') as log:
        subprocess.run(CatalogSettings.load().fill_command(),cwd=routed,
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    flatten(routed/'context.gds',work/'filled/context.gds',routed/'BEOL.gds')
    if calibre(pdk,work/'filled',work/'reports','context','MGEN_CONTEXT')>1:
        raise ValueError('incomplete PG-array Calibre run')
    checks=work/'reports/context'
    invocation=json.loads((checks/'invocation.json').read_text())
    _,markers=result(checks,'MGEN_CONTEXT',invocation['original_sha256'])
    physical=sum(n for (k,_),n in markers.items() if k!=VOLTAGE_NOTICE)
    count=len(re.findall(r'^RULECHECK ',(checks/'DRC.rep').read_text(),re.M))
    flat=work/'flat-lvs'
    flat_lvs_inputs(work/'filled/context.gds',fixture,source or gds.parent/'single.cdl',cell,flat)
    rc=calibre(pdk,flat,flat/'reports','lvs','MGEN_CONTEXT','physical-no-joins')
    if rc>1:raise ValueError('incomplete physical PG-array LVS')
    pg=json.loads((work/'physical-pg.json').read_text())
    signals=routing_result(work)
    ok='## No violations found ##' in (fixture/'placement.rpt').read_text()
    data=dict(**signals,checkPlace=ok,physical=physical,checks=count,
              rails=pg['rail_ports'],gds_sha256=hashlib.sha256(gds.read_bytes()).hexdigest(),
              physical_lvs=('correct' if rc==0 else 'incorrect'),
              passed=ok and rc==0 and count==7277 and pg['passed'] and not physical and
                     signals['connected'] and not signals['router_drc'])
    (work/'result.json').write_text(json.dumps(data,indent=2)+'\n')

    return data


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for key in ('pdk','gds','source','cell','output'):
        parser.add_argument(key,type=str if key=='cell' else Path)
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=False)
    report=run(args.pdk.resolve(),args.gds.resolve(),args.cell,args.output.resolve(),args.source.resolve())
    print(json.dumps(report,indent=2))
    raise SystemExit(0 if report['passed'] else 1)
