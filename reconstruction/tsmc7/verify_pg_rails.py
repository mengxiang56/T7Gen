"""Trace each labelled DUT rail through streamed conductors to its DEF M2 supply grid."""
import argparse
import csv
import json
import re
from collections import Counter
from pathlib import Path

import klayout.db as db


def trace(gds, special_def, master, output):
    layout = db.Layout()
    layout.read(str(gds))
    top = layout.cell('MGEN_CONTEXT')
    dut = layout.cell(master)
    if abs(layout.dbu-.0005)>1e-12 or not top or not dut:
        raise ValueError('expected the hierarchical H240 Innovus stream at 2000 DBU/um')
    extractor = db.LayoutToNetlist(top.name, layout.dbu)

    def geometry(layer, datatype):
        return db.Region(top.begin_shapes_rec(layout.layer(layer, datatype)))

    def conductor(layer, types):
        region = db.Region()
        for datatype in types:
            region += geometry(layer,datatype)
        return region.merged()

    metals = []
    for layer,types in [(180,(250,255,256)),(31,(250,255,256)),(32,(250,255,256)),
                        (33,(310,315,316)),(34,(330,)),(35,(360,))]:
        metal = conductor(layer, types)
        if layer in (180,31,32):
            metal -= geometry(layer,109) + geometry(layer,110)
        metals.append(metal.merged())
        extractor.register(metals[-1], f'M{len(metals)-1}')
        extractor.connect(metals[-1])
    cuts=[]
    for i,(layer,types) in enumerate([(159,(250,)),(51,(250,255,256)),(52,(290,)),
                                      (53,(330,)),(54,(350,))]):
        cuts.append(conductor(layer,types))
        extractor.register(cuts[-1],f'VIA{i}')
        extractor.connect(metals[i],cuts[-1])
        extractor.connect(metals[i+1],cuts[-1])
    extractor.extract_netlist()

    def component(layer,point):
        net=extractor.probe_net(metals[layer],point)
        return net.cluster_id if net else None

    text=special_def.read_text()
    if not re.search(r'^UNITS DISTANCE MICRONS 2000 ;$',text,re.M):
        raise ValueError('unexpected PG coordinate units')
    roots={}
    via_counts={}
    for net in ('VDD','VSS'):
        block=re.search(r'^- '+net+r'\s.*?;',text[text.index('SPECIALNETS '):],re.M|re.S).group()
        roots[net]=set()
        for x,y,end in re.findall(r'M2 \d+ \+ SHAPE STRIPE \( (\d+) (\d+) \) (?:MASK \d+ )?\( (\d+) \* \)',block):
            roots[net].add(component(2, db.Point((int(x)+int(end))//2,int(y))))
        via_counts[net]=dict(Counter(re.findall(r'\) (?:MASK \d+ )?(VIAGEN\w+)',block)))
        if not roots[net] or not via_counts[net]:
            raise ValueError('missing upper stripe or vias for '+net)
    # Probe every DEF stripe/followpin through its physical GDS layer, including stubs.
    mesh=[]
    for net in ('VDD','VSS'):
        block=re.search(r'^- '+net+r'\s.*?;',text[text.index('SPECIALNETS '):],re.M|re.S).group()
        for z,width,kind,x,y,xx,yy in re.findall(
                r'M([012]) (\d+) \+ SHAPE (STRIPE|FOLLOWPIN) \( (\d+) (\d+) \) '
                r'(?:MASK \d+ )?\( (\*|\d+) (\*|\d+) \)',block):
            a,b=int(x),int(y)
            c,d=a if xx=='*' else int(xx),b if yy=='*' else int(yy)
            step_x=(c>a)-(c<a)
            step_y=(d>b)-(d<b)
            probes=[(a+step_x,b+step_y),((a+c)//2,(b+d)//2),(c-step_x,d-step_y)]
            components=[component(int(z),db.Point(i,j)) for i,j in probes]
            mesh.append(dict(net=net,layer='M'+z,kind=kind,ends=f'{a},{b} {c},{d}',
                             components=str(components),connected=all(i is not None and i in roots[net] for i in components)))
    if not mesh:
        raise ValueError('no DEF grid segments found')
    with (output/'mesh.csv').open('w') as f:
        writer=csv.DictWriter(f,mesh[0]);writer.writeheader();writer.writerows(mesh)
    rails=[]
    labels=[s.text for s in dut.shapes(layout.layer(202,180)).each()
            if s.is_text() and s.text.string in roots]
    for inst in top.each_inst():
        if inst.cell_index!=dut.cell_index():continue
        for trans in inst.cell_inst.each_trans():
            for label in labels:
                net=label.string
                point=trans*db.Point(label.x,label.y)
                root=component(0,point)
                rails.append(dict(master=master,instance_transform=str(trans),rail_y_nm=label.y/2,
                                  net=net,x_nm=point.x/2,y_nm=point.y/2,physical_component=root,
                                  reaches_own_grid=root is not None and root in roots[net],
                                  reaches_opposite_grid=root is not None and root in roots['VSS' if net=='VDD' else 'VDD']))
    if len(rails)!=30*len(labels) or len(labels)<3:
        raise ValueError('missing array instance or rail')
    with (output/'rails.csv').open('w') as f:
        writer=csv.DictWriter(f,rails[0]);writer.writeheader();writer.writerows(rails)
    result=dict(grid_segments=len(mesh),connected_grid_segments=sum(a['connected'] for a in mesh),rail_ports=len(rails),reaches_own=sum(a['reaches_own_grid'] for a in rails),
                reaches_opposite=sum(a['reaches_opposite_grid'] for a in rails),
                M2_components={k:sorted(v,key=str) for k,v in roots.items()},
                short=bool((roots['VDD'] & roots['VSS'])-{None}),special_vias=via_counts)
    result['passed']=(result['reaches_own']==len(rails) and not result['reaches_opposite']
                      and result['connected_grid_segments']==len(mesh) and not result['short'] and all(len(v)==1 and None not in v for v in roots.values()))
    (output/'physical-pg.json').write_text(json.dumps(result,indent=2)+'\n')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('gds','special_def','master','output'):
        parser.add_argument(name,type=str if name=='master' else Path)
    trace(**vars(parser.parse_args()))
