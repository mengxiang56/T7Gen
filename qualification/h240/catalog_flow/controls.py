"""Keep the same fill and remove signals, then the DUT, to classify final Calibre markers."""
from run import *
from qualification_report import result,VOLTAGE_NOTICE,bbox
import klayout.db as db
import time
def check(base):
    d=Path((base/'selected').read_text());m=json.loads((d/'library-integration.json').read_text());g=d.parent
    if not m['physical_markers']:return
    top=fixture_top(g)
    f=d/'filled';keep=f/'pegasus/BEOL.gds';c=d/'without-wires'
    if not (c/'context.gds').exists():flatten(d/'placed.gds',c/'context.gds',keep,top_name=top)
    drc(g,c)
    def markers(p):return result(p/'checks/context',top,DECK)[1]
    final,first=markers(f),markers(c)
    remaining=any(n!=VOLTAGE_NOTICE and first.get((n,s),0) for n,s in final)
    second={}
    if remaining:
        cc=d/'without-dut';cc.mkdir(exist_ok=True)
        if not (cc/'context.gds').exists():
            ly=db.Layout();ly.read(str(d/'placed.gds'));cell=ly.cell(top)
            name=(g/'top').read_text().strip();removed=0
            for inst in list(cell.each_inst()):
                if inst.cell.name==name:removed+=inst.size();inst.delete()
            assert removed>0
            opts=db.SaveLayoutOptions();opts.select_cell(cell.cell_index());ly.write(str(cc/'frame.gds'),opts)
            flatten(cc/'frame.gds',cc/'context.gds',keep,top_name=top)
        drc(g,cc);second=markers(cc)
    data=[]
    for (name,s),n in final.items():
        if name==VOLTAGE_NOTICE:continue
        survived=min(first.get((name,s),0),n);other=min(second.get((name,s),0),survived)
        data.append(dict(rule=name,box=str(bbox(s)),count=n,signal_route_dependent=n-survived,
                         survives_without_dut=other,depends_on_dut_context=survived-other))
    (d/'attribution.json').write_text(json.dumps(data))
