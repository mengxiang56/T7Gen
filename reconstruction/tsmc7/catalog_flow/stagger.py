"""Exercise the positive-length, one-row-staggered bcoreExt neighbors omitted by aligned side coupons."""
from run import *
from qualify_cell import MACRO, describe
from library_abutment import rail_and_track, orientations
from library_coverage import rails
from recover import save
from slots import finish
from controls import check
from measure import measure
import csv
def setup_stagger():
    source=HERE/'raw/stagger-design'
    group=ROOT/'stagger'
    ms={a[1]:a[2] for a in MACRO.finditer((PLAN/'cell-library.lef').read_text())}
    target=(PLAN/'top').read_text().strip()
    def options(master, x, y):
        b=ms[master];a=describe(b);lower,ph=rail_and_track(b);pg=rails(b,a['w'])
        for o in orientations(a['sym']):
            v=o in ('FS','S');f=o in ('FN','S')
            base=pg.get(a['h'] if v else 0,lower)
            if base and (base=='VSS')!=bool(y%2):continue
            if (x-a['w']*f)%2 not in ph:continue
            yield o,{y+(a['h']-r if v else r):p for r,p in pg.items()}
    cases=[]
    for r in csv.DictReader((PLAN/'neighbors.csv').open()):
        if r['site']!='bcoreExt':continue
        name=r['master'];width=int(r['width']);tw=describe(ms[target])['w']
        for dx in (-width,tw):
            for dy in (-1,1):
                # Use the same odd/odd coupon anchor as qualify_cell.bundle.
                for fx in (0,1):
                    tx=max(0,-dx)+fx;ty=2
                    opts=[(a,b) for a,ap in options(target,23+tx,5+ty)
                          for b,bp in options(name,23+tx+dx,5+ty+dy)
                          if all(ap[y]==bp[y] for y in ap.keys() & bp.keys())]
                    if opts:
                        a,b=opts[0]
                        cases.append(dict(label=name,cells=[['@target',tx,ty,a],[name,tx+dx,ty+dy,b]]));break
    print('staggered masters and requests',len(set(c['label'] for c in cases)),len(cases),flush=True)
    cp=HERE/'raw/stagger-cases.json';cp.write_text(json.dumps(cases))
    if not (source/'manifest.json').exists():
        subprocess.run([sys.executable,SRC/'qualify_cell.py',KIT,DUT/'single.gds',DUT/'single.lef',source,'--all-neighbors','--explicit-only','--abutment-only','--cases',cp],check=True)
    if not (group/'jobs').exists():prepare(source,group)
    for n in ('qualification_native.sh','qualification_eda.sh','localeda.py','route_fixture.tcl'):
        shutil.copyfile(ROOT/'main'/n,group/n)
    return group
