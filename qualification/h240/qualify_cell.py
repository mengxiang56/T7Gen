"""Build H240/P57 qualification coupons for a delivered GDS/LEF pair.

The EDA and report steps are separate so they can run on different hosts.
"""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import shutil
from decimal import Decimal

import klayout.db as db
from lef_runtime import LIB
from fixture_names import TOP
from catalog_settings import CatalogSettings, write_route

SRC = Path(__file__).resolve().parent
MACRO = re.compile(r'^MACRO (\S+)\s*\n(.*?)^END \1[ \t]*$', re.M | re.S)
SUFFIX = 'BWP240H8P57PDSVT'


def table(path, rows, columns):
    with path.open('w', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)


def describe(body):
    width, height = re.search(r'\bSIZE ([.\d]+) BY ([.\d]+) ;', body).groups()
    def count(value, pitch):
        value = Decimal(value) / Decimal(pitch)
        if value != int(value) or value < 1:
            raise ValueError('non-H240 footprint')
        return int(value)
    pins = {}
    for pin, data in re.findall(r'^\s*PIN (\S+)\s*\n(.*?)^\s*END \1[ \t]*$', body, re.M | re.S):
        if re.search(r'\bUSE (POWER|GROUND) ;', data):
            continue
        pins[pin] = re.search(r'\bDIRECTION (INPUT|OUTPUT|INOUT)', data)[1].lower()
    sym = re.search(r'\bSYMMETRY ([^;]+);', body)
    return dict(w=count(width, '.057'), h=count(height, '.240'), pins=pins,
                site=re.search(r'\bSITE (\w+) ;', body)[1],
                sym=sym[1].split() if sym else [])


def verilog_identifier(name):
    if re.fullmatch(r'[A-Za-z_][A-Za-z_0-9$]*', name):
        return name
    if any(c.isspace() for c in name):
        raise ValueError('unsupported whitespace in identifier '+name)
    return chr(92)+name+' '


def orientation(row, flip):
    return (('FS','S'), ('N','FN'))[row % 2][int(flip)]


def generate(a):
    lib = a.pdk/'standard_cells'/LIB
    lef = next(lib.glob('**/lef/*/lef/*svt.lef')).read_text()
    macros = {m[1]: m for m in MACRO.finditer(lef)}
    layout = db.Layout()
    layout.read(str(a.gds))
    target = layout.top_cell()
    name = target.name
    delivered = [m for m in MACRO.finditer(a.lef.read_text()) if m[1]==name]
    if len(delivered)!=1:
        raise ValueError('expected exactly one matching delivered macro')
    macro = delivered[0]
    target_info = describe(macro[2])
    box = target.bbox(layout.layer(108,0))
    if abs(layout.dbu-.0005)>1e-12 or box!=db.Box(0,0,114*target_info['w'],480*target_info['h']):
        raise ValueError('GDS footprint differs from delivered LEF')
    if a.out.exists():
        raise FileExistsError(a.out)
    a.out.mkdir(parents=True)
    ref = db.Layout()
    ref.read(str(next(lib.glob('**/gds/*/*.gds'))))
    if ref.dbu!=layout.dbu:
        raise ValueError('unexpected reference grid')
    infos = {key:describe(m[2]) for key,m in macros.items()}
    alias = 'REF_'+name
    if name in macros:
        old = macros[name]
        lef = lef[:old.start()]+macro[0]+'\n'+old[0].replace(name,alias)+lef[old.end():]
    else:
        lef = lef.replace('END LIBRARY',macro[0]+'\nEND LIBRARY')
    shutil.copyfile(a.gds,a.out/'single.gds')
    shutil.copyfile(a.lef,a.out/'delivered.lef')
    # Peers have separate master names in the fixture, even when the
    # original library contains a reference master with the same logical name.
    peer_keys = []
    for idx, (gds_path, lef_path) in enumerate(a.peer):
        peer_layout = db.Layout()
        peer_layout.read(str(gds_path))
        peer = peer_layout.top_cell()
        entries = [m for m in MACRO.finditer(Path(lef_path).read_text()) if m[1]==peer.name]
        if len(entries)!=1 or peer_layout.dbu!=layout.dbu:
            raise ValueError('invalid peer GDS/LEF pair')
        key = f'QUAL_PEER_{idx}_'+peer.name
        info = describe(entries[0][2])
        if peer.bbox(peer_layout.layer(108,0)) != db.Box(0,0,114*info['w'],480*info['h']):
            raise ValueError('peer footprint mismatch')
        infos[key] = info
        layout.create_cell(key).copy_tree(peer)
        lef = lef.replace('END LIBRARY', entries[0][0].replace(peer.name,key)+'\nEND LIBRARY')
        peer_keys.append(key)
    (a.out/'cell-library.lef').write_text(lef)
    names = list(a.neighbor or [])
    if a.all_neighbors:
        names = list(infos)
    if not names and not peer_keys:
        if name in macros:
            names.append(name)
        for parity in (0,1):
            matching=[k for k,v in infos.items() if k!=name and v['site']=='core' and v['pins']
                      and v['h']==target_info['h'] and v['w']%2==parity]
            if matching:
                names.append(min(matching,key=lambda k:(abs(infos[k]['w']-target_info['w']),k)))
        names.extend(k for k in ('FILL2'+SUFFIX,'TAPCELL'+SUFFIX) if k in macros)
    keys = list(peer_keys)
    for item in names:
        key = item if item in infos else item+SUFFIX
        if key not in infos: raise ValueError('unknown neighbor '+item)
        if key not in keys: keys.append(key)
    library_scope=a.library_abutment or a.all_neighbors
    sites=('core','bcore','bcoreExt') if library_scope else ('core',)
    boundaries={k for k in keys if k.startswith('BOUNDARY')} if library_scope else set()
    selected = {k for k in keys if infos[k]['site'] in sites and not k.startswith('BOUNDARY')}
    for key in set(macros):
        if key in selected or key.startswith(('TAPCELL','FILL','BOUNDARY')):
            dest = alias if key==name else key
            if layout.cell(dest) is not None: raise ValueError('master name collision '+dest)
            layout.create_cell(dest).copy_tree(ref.cell(key))
    layout.write(str(a.out/'leaves.gds'))
    for file in ('surround.tcl','library_integration.tcl','tap_fixture.tcl','check_layout.py','qualification_eda.sh'):
        shutil.copy(SRC/file,a.out/file)
    write_route(a.out/'route_fixture.tcl')
    catalog = []
    for key,v in infos.items():
        state = 'selected' if key in selected or key in boundaries else 'uncovered'
        catalog.append(dict(master=key,site=v['site'],height=v['h'],width=v['w'],
                            symmetry=' '.join(v['sym']),state=state))
    table(a.out/'neighbors.csv', catalog, list(catalog[0]))
    tests = []
    cases = []
    all_info = {**infos, name:target_info}
    if name in infos: all_info[alias]=infos[name]
    def coupon(kind, neighbor, cells, pin='', offset=None):
        cases.append(dict(id=len(cases),kind=kind,neighbor=neighbor,pin=pin,
                          offset=offset,cells=cells))
    def side_chain(b, row, invert=False):
        cells=[]
        x=0
        for k,flip in [(b,False),(name,False),(b,True),(name,True),(b,False)]:
            flip=(flip != invert) and 'Y' in all_info[k]['sym']
            cells.append((k,x,row,flip))
            x+=all_info[k]['w']
        return cells
    h=target_info['h']
    if library_scope:
        from library_abutment import coupons,rail_and_track
        physical={k:rail_and_track(macros[k][2]) for k in selected if k in macros}
        for i,(g,l) in enumerate(a.peer):
            for m in MACRO.finditer(Path(l).read_text()):
                physical[f'QUAL_PEER_{i}_'+m[1]]=rail_and_track(m[2])
        if name in physical: physical[alias]=physical[name]
        physical[name]=rail_and_track(macro[2])
    for b in [name]+[alias if k==name else k for k in sorted(selected)]:
        if library_scope:
            for side,dx,cells in coupons(name,b,all_info,physical,a.all_offsets,a.tap_context):
                coupon(side,b,cells,offset=dx)
            continue
        w=all_info[b]['w']
        bh=all_info[b]['h']
        for phase in (0,1):
            if bh==h:
                for reverse in (False,True):
                    coupon('horizontal',b,side_chain(b,phase,reverse))
            else:
                for level in range(abs(h-bh)+1):
                    ay=phase+(level if h<bh else 0)
                    by=phase+(level if bh<h else 0)
                    for left,right in [(name,b),(b,name)]:
                        coupon('sidewall',b,[(left,0,ay if left==name else by,False),
                                             (right,all_info[left]['w'],ay if right==name else by,False)])
        offsets = range(1-w,target_info['w']) if a.all_offsets else sorted({1-w,0,target_info['w']-1})
        for dx in offsets:
            x=max(0,-dx)
            coupon('above',b,[(name,x,0,False),(b,x+dx,h,False)],offset=dx)
            coupon('below',b,[(b,x+dx,0,False),(name,x,bh,False)],offset=dx)
        if w and target_info['w']>1:
            # The boundary between two upper neighbors is inside the target span.
            seam=max(1,min(w,target_info['w']//2))
            coupon('upper_junction',b,[(name,w-seam,0,False),(b,0,h,False),(b,w,h,False)],offset=seam)
    # Each route design contains exactly one connected leaf port.
    pin_neighbor=next((k for k in sorted(selected) if k!=name and infos[k]['pins'] and infos[k]['h']==1),name)
    pin_neighbors=[]
    for requested in a.pin_neighbor or []:
        key=requested if requested in infos else requested+SUFFIX
        if key not in selected:
            raise ValueError('--pin-neighbor must also be a selected --neighbor')
        pin_neighbors.append(alias if key==name else key)
    # Explicit corner and mixed-neighbor scenarios use the same DEF/DRC audit.
    # A coordinate is in sites/rows relative to the coupon origin.
    if a.explicit_only:
        if not a.cases: raise ValueError('--explicit-only needs --cases')
        cases.clear()
    if a.cases:
        for entry in json.loads(a.cases.read_text()):
            cells=[]
            for master,x,row,flip in entry['cells']:
                if master=='@target':
                    key=name
                else:
                    original=master if master in infos else master+SUFFIX
                    if original not in selected:
                        raise ValueError('explicit case needs a selected neighbor '+master)
                    key=alias if original==name else original
                if type(x)!=int or type(row)!=int or min(x,row)<0 or (type(flip)!=bool and flip not in ('N','FS','FN','S')):
                    raise ValueError('invalid explicit placement')
                cells.append((key,x,row,flip))
            if not any(k==name for k,x,row,f in cells) or len(cells)<2:
                raise ValueError('explicit coupon needs a target and neighbor')
            coupon('explicit',entry['label'],cells)
    if a.both_site_phases:
        for case in list(cases):
            shifted=[(k,x+1,row,flip) for k,x,row,flip in case['cells']]
            coupon(case['kind'],case['neighbor'],shifted,offset=case['offset'])
    if a.placement_case:
        requested_ids=set(a.placement_case)
        cases=[c for c in cases if c['id'] in requested_ids]
        if requested_ids!={c['id'] for c in cases}:
            raise ValueError('unknown placement case ID')
    placement_cases=list(cases)
    def bundle(label, group):
        dest=a.out/label
        dest.mkdir()
        pitch_x=max(max(x+all_info[k]['w'] for k,x,y,f in c['cells']) for c in group)+8
        pitch_y=max(max(y+all_info[k]['h'] for k,x,y,f in c['cells']) for c in group)+3
        if a.both_site_phases or library_scope: pitch_x+=pitch_x%2
        pitch_y+=pitch_y%2
        cols=min(6,len(group))
        width=max(100,48+cols*pitch_x)
        height=12+(len(group)+cols-1)//cols*pitch_y
        pin=group[0]['pin']
        direction=target_info['pins'].get(pin)
        netlist=[f'module {TOP}('+((direction+' PORT') if pin else '')+');']
        commands=[]
        double_rows=[]
        for idx,c in enumerate(group):
            c['job']=label
            c['placements']=[]
            for j,(k,dx,dy,flip) in enumerate(c.pop('cells')):
                x=23+idx%cols*pitch_x+dx
                row=5+idx//cols*pitch_y+dy
                orient=flip if isinstance(flip,str) else orientation(row,flip)
                if library_scope and all_info[k]['site'] in ('bcore','bcoreExt'):
                    double_rows.append(f"    {{{all_info[k]['site']} {x*.057:.4f} {row*.240:.4f} {(x+all_info[k]['w'])*.057:.4f} {(row+2)*.240:.4f}}}")
                inst=f'q_{c["id"]}_{j}'
                connected=bool(pin and j==1)
                netlist.append(f'{verilog_identifier(k)} {inst} ('+(f'.{verilog_identifier(pin)}(PORT)' if connected else '')+');')
                commands.append(f'    {{{inst} {x*.057:.4f} {row*.240:.4f} {orient}}}')
                c['placements'].append([inst,k,x*114,row*480,orient,all_info[k]['w']*114,all_info[k]['h']*480])
        (dest/'probe.v').write_text('\n'.join(netlist+['endmodule','']))
        (dest/'qualification.tcl').write_text(f'set require_legal_placement {int(library_scope)}\nset core_width {width*.057:.4f}\nset core_height {height*.240:.4f}\n'
            +f'set pin_test {int(bool(pin))}\nset placements {{\n'+'\n'.join(commands)+'\n}\nset double_rows {\n'+'\n'.join(double_rows)+'\n}\n')
        if a.before_tap_selection:
            with (dest/'qualification.tcl').open('a') as f: f.write('set before_tap_selection 1\n')
        tests.append(label)
    for i in range(0,len(placement_cases),a.batch):
        bundle(f'place-{i//a.batch:04}',placement_cases[i:i+a.batch])
    for pin_neighbor in ([] if a.placement_case or a.abutment_only else pin_neighbors or [pin_neighbor]):
        for pin in target_info['pins']:
            for phase in (0,1):
                w=all_info[pin_neighbor]['w']
                for dx in range(2 if a.both_site_phases else 1):
                    coupon('pin',pin_neighbor,[(pin_neighbor,dx,phase,False),(name,w+dx,phase,False),
                                               (pin_neighbor,w+dx+target_info['w'],phase,False)],pin)
                    bundle(f'access-{len(tests):04}',cases[-1:])
    if boundaries and not a.placement_case and not a.explicit_only:
        from library_abutment import boundary_jobs
        shutil.copy(SRC/'boundary_abutment.tcl',a.out)
        jobs,probes=boundary_jobs(a.out,name,target_info,physical[name],boundaries,len(cases))
        tests.extend(jobs)
        cases.extend(probes)
    (a.out/'jobs').write_text('\n'.join(tests)+'\n')
    (a.out/'manifest.json').write_text(json.dumps(dict(target=name,dbu=.0005,cases=cases,
        inputs={'gds':hashlib.sha256(a.gds.read_bytes()).hexdigest(),'lef':hashlib.sha256(a.lef.read_bytes()).hexdigest()},
        multiport=[p for p,body in re.findall(r'^\s*PIN (\S+)\s*\n(.*?)^\s*END \1[ \t]*$',macro[2],re.M|re.S)
                   if 'MUSTJOINALLPORTS' in body],
        **({'before_tap_selection':True} if a.before_tap_selection else {}),
        exhaustive_offsets=a.all_offsets),indent=1))
    (a.out/'top').write_text(name+'\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for key in ['pdk','gds','lef','out']: p.add_argument(key,type=Path)
    p.add_argument('--neighbor',action='append',help='repeat for each original master')
    p.add_argument('--placement-case',type=int,action='append',help='replay only these placement IDs, with the same neighbor options')
    p.add_argument('--explicit-only',action='store_true',help='only build supplied explicit placement cases')
    p.add_argument('--cases',type=Path,help='additional explicit mixed-neighbor placement coupons (JSON)')
    p.add_argument('--pin-neighbor',action='append',help='master flanking the isolated signal route')
    p.add_argument('--peer',nargs=2,action='append',default=[],metavar=('GDS','LEF'),
                   help='additional generated neighbor, repeatable')
    p.add_argument('--library-abutment',action='store_true',help='rail- and track-aligned representative edge placements, including double-height sites')
    p.add_argument('--before-tap-selection',action='store_true',help='diagnostic pre-selection physical DRC; do not accept as a post-selection placement')
    p.add_argument('--tap-context',action='store_true',help='add two-sided OD environments for selectable tap variants')
    p.add_argument('--abutment-only',action='store_true',help='omit pin-routing jobs')
    p.add_argument('--all-neighbors',action='store_true')
    p.add_argument('--all-offsets',action='store_true')
    p.add_argument('--both-site-phases',action='store_true',help='exercise both horizontal site parities')
    p.add_argument('--batch',type=int)
    args=p.parse_args()
    if args.batch is None:
        args.batch = CatalogSettings.load().cases_per_fixture if args.all_neighbors else 64
    if args.batch<1: p.error('batch must be positive')
    generate(args)
