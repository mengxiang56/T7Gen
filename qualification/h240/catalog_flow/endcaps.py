"""Retain DUT, surrounding cells and identical DM0, removing only boundary masters."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import klayout.db as db
from launch import HERE,run
from summarize import read
from qualification_report import result,bbox,VOLTAGE_NOTICE
from measure import write

def check(job):
    d=Path(job['path'])
    if not int(job['physical_markers']):return []
    context=run.fixture_top(d.parent)
    def marks(folder):
        return result(d/folder/'checks/context',context,run.DECK)[1]
    final=marks('filled'); unwired=marks('without-wires')
    retained={k:min(n,unwired[k]) for k,n in final.items() if k[0]!=VOLTAGE_NOTICE and unwired[k]}
    if not retained:return []
    folder=d/'without-endcaps'
    folder.mkdir(exist_ok=True)
    ly=db.Layout()
    ly.read(str(d/'placed.gds'))
    top=ly.cell(context)
    removed=Counter()
    for inst in list(top.each_inst()):
        name=inst.cell.name
        if name.startswith('BOUNDARY'):
            removed[name]+=inst.size()
            inst.delete()
    if removed:
        if not (folder/'context.gds').exists():
            opts=db.SaveLayoutOptions()
            opts.select_cell(top.cell_index())
            ly.write(str(folder/'frame.gds'),opts)
            run.flatten(folder/'frame.gds',folder/'context.gds',d/'filled/pegasus/BEOL.gds',top_name=context)
        run.drc(d.parent,folder)
        after=marks('without-endcaps')
    else:after=unwired
    return [dict(job=job['group']+'-'+job['job'],rule=k[0],box=str(bbox(k[1])),unwired_count=n,
                 persists_without_endcaps=min(after[k],n),removed_boundary_instances=sum(removed.values()),
                 control_report=str(folder/'checks/context/DRC.rep') if removed else '') for k,n in retained.items()]
