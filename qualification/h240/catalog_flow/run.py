"""Run the fixed candidate through the DEL full-catalog fixture and integration flow."""
import argparse
import concurrent.futures as cf
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import traceback

SRC=Path(__file__).resolve().parent.parent
from catalog_settings import CatalogSettings
from configure_fixture_fill import configure
from fixture_drc_input import flatten
from fixture_names import fixture_top
from library_integration_result import audit
from library_placement_checks import TapFlanks
from route_neighbor_library import prepare

DECK='457b49f4cf93bb613924749461a85cb8eadbd1834084d0dbc2edaed2672367ac'
def setup():
    ROOT.mkdir(exist_ok=True)
    group=ROOT/'main'
    prepare(PLAN,group)
    shutil.copyfile(group/'qualification_eda.sh',group/'qualification_native.sh')
    shutil.copyfile(Path(__file__).with_name('flow')/'localeda.py',group/'localeda.py')
    (group/'qualification_eda.sh').write_text('#!/bin/bash\nexec python3 "$(dirname "$0")/localeda.py" "$@"\n')
def eda(directory,args,log,accepted=(0,)):
    command=['docker','exec','-e','N7_ROOT='+str(KIT),'-w',str(directory),'eda-vm-eda-1','bash','-lc','umask 002; exec "$@"','eda',*map(str,args)]
    with log.open('w') as stream:
        rc=subprocess.run(command,stdout=stream,stderr=subprocess.STDOUT).returncode
    if rc not in accepted:raise RuntimeError((directory,args[0],rc,log))
def drc(g,folder):
    q=folder/'checks/context'
    if not (q/'invocation.json').is_file():
        top=fixture_top(g)
        eda(g,['python3',g/'check_layout.py',KIT,folder,folder/'checks',top,'--only','context','--context-top',top],folder/'calibre.log',(0,1))
    inv=json.loads((q/'invocation.json').read_text())
    assert inv['original_sha256']==DECK and (q/'DRC_RES.db').is_file()
def run_job(d):
    g=d.parent
    try:
        top=fixture_top(g)
        if (d/'complete').is_file():return
        if not (d/'routed.gds').exists():
            lst=g/(d.name+'.jobs');lst.write_text(d.name+'\n')
            eda(g,['bash',g/'qualification_eda.sh','innovus',lst.name],g/(d.name+'.worker'))
        if not (d/'routed/context.gds').exists():flatten(d/'routed.gds',d/'routed/context.gds',top_name=top)
        if not (d/'placed/context.gds').exists():flatten(d/'placed.gds',d/'placed/context.gds',top_name=top)
        drc(g,d/'placed')
        f=d/'filled';fw=f/'pegasus';fw.mkdir(parents=True,exist_ok=True)
        if not (fw/'BEOL.gds').is_file():
            if not (fw/'context.gds').exists():(fw/'context.gds').symlink_to(d/'routed/context.gds')
            configure(KIT/'rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a',fw/'fill.pvl',d/'routed.def',use_pr_boundary=True,top=top)
            eda(fw,CatalogSettings.load().fill_command(),fw/'fill.log')
        if not (f/'context.gds').exists():flatten(d/'routed/context.gds',f/'context.gds',fw/'BEOL.gds',top_name=top)
        drc(g,f)
        data=audit(d,f,fw,TapFlanks(g/'leaves.gds'),(g/'top').read_text().strip(),DECK)
        (d/'library-integration.json').write_text(json.dumps(data)+'\n')
        (d/'complete').touch();print('DONE',g.name,d.name,data['router_drc'],data['physical_markers'],flush=True)
    except Exception:
        (d/'worker-error.txt').write_text(traceback.format_exc())
        print('ERROR',g.name,d.name,flush=True)
