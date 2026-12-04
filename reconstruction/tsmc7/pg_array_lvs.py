"""Build a physical-only chip-level LVS view of the final filled 30-instance fixture."""
import re
from pathlib import Path

import klayout.db as db


def inputs(filled,fixture,source,cell,output):
    source_text=source.read_text()
    subckt=re.search(r'^\.subckt\s+'+re.escape(cell)+r'[ \t]+([^\n]+)',source_text,re.I|re.M)
    if not subckt:
        raise ValueError('missing source subcircuit '+cell)
    ports=subckt[1].split()
    top='MGEN_CONTEXT'
    instances=[]
    signals=set()
    for master,name,pins in re.findall(r'^\s*(\w+)\s+(dut_\d+)\s*\((.*?)\);',
                                       (fixture/'probe.v').read_text(),re.M):
        if master!=cell:
            raise ValueError('unexpected array instance '+master)
        links=dict(re.findall(r'\.(\w+)\(([^)]+)\)',pins))
        signals.update(links.values())
        links.update(VDD='VDD',VSS='VSS',VPP='VDD',VBB='VSS')
        instances.append('X'+name+' '+' '.join(links[k] for k in ports)+' '+cell)
    if len(instances)!=30 or not signals:
        raise ValueError('missing functional probes in the PG LVS netlist')
    output.mkdir(parents=True,exist_ok=False)
    lines=['.SUBCKT '+top+' '+' '.join(sorted(signals)+['VDD','VSS']),*instances,'.ENDS '+top]
    (output/'single.cdl').write_text(source_text+'\n'+'\n'.join(lines)+'\n')
    # Use every final physical polygon. Only the top-level external ports are labelled.
    original=db.Layout()
    original.read(str(filled))
    if abs(original.dbu-.0005)>1e-12:
        raise ValueError('unexpected PG array grid')
    flat=db.Layout()
    flat.dbu=original.dbu
    out=flat.create_cell(top)
    for layer in original.layer_indexes():
        geometry=db.Region(original.cell(top).begin_shapes_rec(layer))
        if not geometry.is_empty():
            out.shapes(flat.layer(original.get_info(layer))).insert(geometry)
    routed=db.Layout()
    routed.read(str(fixture/'routed.gds'))
    seen=set()
    for layer in routed.layer_indexes():
        info=routed.get_info(layer)
        if info.layer!=202:continue
        for shape in routed.cell(top).shapes(layer).each():
            if shape.is_text() and shape.text.string in signals:
                out.shapes(flat.layer(info)).insert(shape.text)
                seen.add(shape.text.string)
    if seen!=signals:raise ValueError('streamed signal ports differ from source')
    text=(fixture/'pg-special.def').read_text().split('SPECIALNETS ',1)[1]
    for net in ('VDD','VSS'):
        block=re.search(r'^- '+net+r'\s+.*?;',text,re.S|re.M)[0]
        stripe=re.search(r'M2 \d+ \+ SHAPE STRIPE \( (\d+) (\d+) \) (?:MASK \d+ )?\( (\d+) \* \)',block)
        if not stripe:raise ValueError('missing M2 power terminal for '+net)
        x,y,end=map(int,stripe.groups())
        out.shapes(flat.layer(202,32)).insert(db.Text(net,db.Trans((x+end)//2,y)))
    flat.write(str(output/'single.gds'))
