"""Retry the remaining approved coupons and replay standard tap/OD fixture corrections."""
from run import *
import re
import time
import runpy
from routed_neighbor_report import positions
from qualify_cell import MACRO,describe
from route_neighbor_library import connect
from retile_od_gaps import retile
from library_placement_checks import retile_reported_auto_taps
from threading import Lock
lock=Lock()
support='surround.tcl top leaves.gds cell-library.lef library_integration.tcl boundary_abutment.tcl tap_fixture.tcl route_fixture.tcl qualification_native.sh localeda.py qualification_eda.sh check_layout.py'.split()
def version(d,label):
    out=ROOT/(d.parent.name+'-'+label)
    with lock:
        out.mkdir(exist_ok=True)
        for n in support:
            if not (out/n).exists():
                (out/n).symlink_to(d.parent/n)
    new=out/d.name;new.mkdir(exist_ok=True)
    return new
def recover(d):
    original=d
    for i in range(5):
        rpt=d/'placement.rpt'
        if not (d/'complete').is_file():
            if not rpt.is_file():return None
            r=rpt.read_text()
            ids=sorted({int(n) for n in re.findall(r'\{q_(\d+)_\d+\}',r)})
            known_refusal = ('violating cell context constraint' in r or
                             'pre-colored vertical pin not aligned with relevant colored track' in r)
            if not ids or not known_refusal:return None
            nd=version(d,'phase')
            def retained(line):
                return not set(int(k) for k in re.findall(r'\bq_(\d+)_\d+\b',line)).intersection(ids)
            for n in ('qualification.tcl','placement-probes.v'):
                (nd/n).write_text(''.join(s for s in (d/n).read_text().splitlines(True) if retained(s)))
            cells=re.findall(r'^\s*(\S+) (q_\d+_\d+)\s*\(\s*\);',(nd/'placement-probes.v').read_text(),re.M)
            macros={m[1]:describe(m[2])['pins'] for m in MACRO.finditer((nd.parent/'cell-library.lef').read_text())}
            ver,nets=connect(cells,macros,False,top=fixture_top(d.parent))
            (nd/'probe.v').write_text(ver);(nd/'plan.json').write_text(json.dumps(nets))
            slots=json.loads((d/'released-fillers.json').read_text())
            (nd/'released-fillers.json').write_text(json.dumps({k:v for k,v in slots.items() if retained(k)}))
            (nd/'refused.json').write_text(json.dumps(dict(ids=ids,rpt=str(rpt))))
        else:
            m=json.loads((d/'library-integration.json').read_text());changes={};geo=TapFlanks(d.parent/'leaves.gds')
            target=(d.parent/'top').read_text().strip()
            text=re.sub(r'^NETS \d+ ;.*?^END NETS\n','',(d/'fixture.def').read_text(),flags=re.M|re.S)
            placed=positions(d/'fixture.def')
            if all(m['od'].values()):
                try:text,changes['od']=retile(text,placed.copy(),geo,d/'filled/checks/context',target)
                except ValueError as e:changes['od_note']=str(e)
            if m['verifyWellTap']:
                try:text,changes['tap']=retile_reported_auto_taps(text,d/'integration-taps.rpt',geo,placed.copy())
                except ValueError as e:changes['tap_note']=str(e)
            if m['tap_flanks'] and not any(changes.get(k) for k in ('od','tap')):
                from flow.finalfix import fix_flanks as fix
                try:text,changes['guard']=fix(text,placed.copy(),geo,target)
                except ValueError as e:changes['guard_note']=str(e)
            missing_log=m['router_drc'] and not re.search(r'^(?:T7GEN|STDGEN)_ROUTE_MARKERS ',(d/'fixture.log').read_text(),re.M)
            if not any(changes.get(k) for k in ('od','tap','guard')) and not missing_log:
                if changes:(d/'unresolved-environment.json').write_text(json.dumps(changes))
                return d
            nd=version(d,'replay')
            for n in ('qualification.tcl','plan.json','released-fillers.json'):shutil.copyfile(d/n,nd/n)
            v=d/'integration-route.v'
            shutil.copyfile(v if v.exists() else d/'probe.v',nd/'probe.v')
            (nd/'frozen-placement.def').write_text(text)
            (nd/'adjustments.json').write_text(json.dumps(changes))
        run_job(nd)
        if (d/'boundary-contacts.tsv').exists() and not (nd/'boundary-contacts.tsv').exists():shutil.copyfile(d/'boundary-contacts.tsv',nd/'boundary-contacts.tsv')
        d=nd
    return d if (d/'complete').is_file() else None
def save(d):
    try:
        selected=recover(d)
        if selected:(d/'selected').write_text(str(selected))
        print(d.parent.name,d.name,str(selected),flush=True)
    except Exception:
        (d/'recovery-error.txt').write_text(traceback.format_exc())
        print('ERROR recovery',d,flush=True)
