"""Count rule results and locate exact ZN-to-ZN spacing markers on the streamed GDS."""
import argparse
import csv
import json
from pathlib import Path
import klayout.db as db
from compare_drc import markers, seam_count


def zn_checks(fixture, variant, kind, units, data, origin):
    ly=db.Layout()
    ly.read(str(fixture/variant/kind/'context.gds'))
    top=ly.top_cell()
    x0,y0=origin
    # Geometry and pin text are in the flat layout passed to Calibre.
    labels=[s.text for s in top.shapes(ly.layer(202,31)).each()
            if s.is_text() and s.text.string=='ZN']
    if len(labels)!=30:
        raise ValueError('expected one ZN label on each DUT')
    ids=[ly.layer(31,255),ly.layer(31,256)]
    pads=[s.box for i in ids for s in top.shapes(i).each() if s.is_box()]
    by_site={}
    nm=1000*ly.dbu
    for text in labels:
        pt=db.Point(text.x,text.y)
        hits=[box for box in pads if box.contains(pt)]
        if len(hits)!=1:
            raise ValueError('ambiguous output pin metal')
        key=(int((pt.x*nm-x0)//228),int((pt.y*nm-y0)//240))
        by_site[key]=hits[0]
    gaps=[]
    for row in range(4):
        for col in range(6):
            low,high=by_site[col,row],by_site[col,row+1]
            xa=max(low.left,high.left)*nm
            xb=min(low.right,high.right)*nm
            yb,yt=low.top*nm,high.bottom*nm
            if not xa<xb or not yb<yt:
                raise ValueError('pins are not facing one another')
            x=(xa+xb)/2
            y=(yb+yt)/2
            roi=db.Region(db.Box(*(round(z*units/1000) for z in (x-.5,y-.5,x+.5,y+.5))))
            checks={r:seam_count(data[r],roi) for r in ['M1.S.4.1','M1.CS.0.2','M1.CS.5.1']}
            gaps.append(dict(column=col,row=row,gap_nm=yt-yb,bbox_nm=[xa,yb,xb,yt],marker_at_midpoint=checks))
    return gaps


def analyze(fixture,results):
    manifest=json.loads((fixture/'placement.json').read_text())
    origin=manifest['dut_origin_nm']
    counts={}
    gaps={}
    for v in ['reference','generated']:
        for kind in ['bare','padded']:
            k=v+'_'+kind
            folder=results/v/kind
            if (folder/'context').is_dir():
                folder=folder/'context'
            units,data=markers(folder/'DRC_RES.db')
            run=json.loads((folder/'invocation.json').read_text())
            counts[k]={r:sum(items.values()) for r,items in data.items()}
            if sum(counts[k].values())!=run['results']:
                raise ValueError('unparsed result in '+k)
            gaps[k]=zn_checks(fixture,v,kind,units,data,origin)
    rules=sorted(set.union(*(set(c) for c in counts.values())))
    with (results/'rules.tsv').open('w') as f:
        w=csv.writer(f,delimiter='\t',lineterminator='\n')
        w.writerow(['rule',*counts])
        for rule in rules:
            w.writerow([rule,*[c.get(rule,0) for c in counts.values()]])
    (results/'zn-gaps.json').write_text(json.dumps(gaps,indent=2)+'\n')
    for k,values in gaps.items():
        print(k,sum(counts[k].values()), sorted(set(v['gap_nm'] for v in values)),
              {r:sum(v['marker_at_midpoint'][r]>0 for v in values) for r in values[0]['marker_at_midpoint']})


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('fixture',type=Path)
    p.add_argument('results',type=Path)
    a=p.parse_args()
    analyze(a.fixture,a.results)
