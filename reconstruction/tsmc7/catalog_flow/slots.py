"""Replay real placement after library filler selection, preserving unfulfilled requests."""
from recover import *
from controls import check
def finish(base):
    current=Path((base/'selected').read_text())
    m=json.loads((current/'library-integration.json').read_text())
    bad={r['requested'] for r in m['filler_selection'] if not r['valid_slot']}
    if not bad and not m['unplaced']:return
    out=version(current,'actual-slots')
    for n in ('qualification.tcl','plan.json'):shutil.copyfile(current/n,out/n)
    v=current/'integration-route.v'
    ver=(v if v.exists() else current/'probe.v').read_text()
    geom=(current/'frozen-placement.def').read_text()
    omitted=[]
    def keep(match):
        i,master,attrs=match.groups()
        if re.search(r'\+ (?:FIXED|PLACED|COVER)\b',attrs):return match[0]
        assert master.startswith(('FILL','TAPCELL'));omitted.append((i,master));return ''
    comps=re.search(r'^COMPONENTS (\d+) ;\n(.*?)^END COMPONENTS',geom,re.M|re.S)
    body=re.sub(r'^- (\S+) (\S+)([^;]*);\n',keep,comps[2],flags=re.M)
    geom=geom[:comps.start()]+f'COMPONENTS {int(comps[1])-len(omitted)} ;\n'+body+'END COMPONENTS'+geom[comps.end():]
    for i,master in omitted:
        match=re.search(r'^\s*'+re.escape(master)+r'\s+'+re.escape(i)+r'\s*\(([^;]*)\);\s*$',ver,re.M)
        if match:
            assert not match[1].strip();ver=ver[:match.start()]+'\n'+ver[match.end():]
    (out/'probe.v').write_text(ver);(out/'frozen-placement.def').write_text(geom)
    slots=json.loads((current/'released-fillers.json').read_text())
    (out/'released-fillers.json').write_text(json.dumps({k:v for k,v in slots.items() if k not in bad}))
    (out/'unrealized-slots.json').write_text(json.dumps(dict(unplaced=omitted,skipped_requests=sorted(bad),prior=str(current),selection=m['filler_selection'])))
    run_job(out)
    assert (out/'complete').exists() and positions(out/'routed.def')==positions(current/'routed.def')
    (base/'selected').write_text(str(out))
    check(base)
    print('replayed',out,flush=True)
