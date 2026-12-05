"""Build an Innovus test fixture for a generated H240 cell, with its actual metal abstract."""
import argparse
from pathlib import Path
import re
import klayout.db as db
from prepare_trial import LIB
from library_abutment import colored_site_phases, orientations

def rect(box, mask=None):
    prefix='' if mask is None else f'MASK {mask} '
    coords=' '.join(f'{v/2000:.4f}' for v in (box.left,box.bottom,box.right,box.top))
    return f'        RECT {prefix}{coords} ;'

def isolated_body_port_model(gds):
    """Join only explicitly labelled body ports on H240 full-width well stripes."""
    layout=db.Layout()
    layout.read(str(gds))
    cell=layout.top_cell()
    boundary=cell.bbox(layout.layer(108,0))
    if abs(layout.dbu-.0005)>1e-12 or boundary.height()<2*480 or boundary.height()%480:
        return 'physical'
    expected=db.Region()
    for y in range(240,boundary.top,960):
        expected.insert(db.Box(0,y,boundary.right,min(y+480,boundary.top)))
    nw=db.Region(cell.begin_shapes_rec(layout.layer(3,0))).merged()
    if not (nw^expected).is_empty():
        return 'physical'
    for name,dt,bands in [('VPP',3,nw),('VBB',2,db.Region(boundary)-nw)]:
        points=[db.Point(label.text.x,label.text.y)
                for label in cell.shapes(layout.layer(202,dt)).each()
                if label.is_text() and label.text.string==name]
        if any(not any(band.bbox().contains(pt) for pt in points) for band in bands.each()):
            raise ValueError(f'{cell.name}: {name} stripe without a matching GDS body port')
    vias=db.Region(cell.begin_shapes_rec(layout.layer(159,250)))
    if all((vias & db.Region(db.Box(0,y-60,boundary.right,y+60))).is_empty()
           for y in range(0,boundary.top+1,480)):
        from separate_power import entries
        entries(layout,cell)
        return 'library-supplies'
    return 'body'


def logical_interface(lib, name, cdl):
    # CDL is authoritative for terminal membership; powered Verilog supplies direction.
    spice = cdl or next(lib.glob('**/spice/*/*.spi'))
    text = re.sub(r'\n\s*\+\s*', ' ', spice.read_text())
    sub = re.search(r'^\.subckt\s+' + re.escape(name) + r'[ \t]+([^\n]+)', text, re.M | re.I)
    verilog = next(lib.glob('**/verilog/*/*_pwr.v')).read_text()
    module = re.search(r'^module\s+' + re.escape(name) + r'\s*\(.*?\);(.*?)^endmodule', verilog, re.M | re.S)
    if not sub or not module:
        raise ValueError(f'{name}: missing CDL or powered Verilog interface')
    pins = sub[1].split()
    directions = {}
    for direction, names in re.findall(r'^\s*(input|output|inout)\s+([^;]+);', module[1], re.M):
        for pin in names.split(','):
            directions[pin.strip()] = direction.upper()
    if set(pins) != directions.keys() or len(set(pins)) != len(pins):
        raise ValueError(f'{name}: CDL and Verilog terminal sets differ')
    return {pin: directions[pin] for pin in pins}


def edge_types(layout, cell, bounds):
    # A 24 nm long-B cut has 61.5 nm edge spacing at 85.5 nm pitch.
    # A pair touching a lateral edge may be completed by the next leaf.
    cuts = db.Region(cell.begin_shapes_rec(layout.layer(180, 110))).merged()
    ccp = db.Region(cell.begin_shapes_rec(layout.layer(98, 1))).merged()
    hints = []
    for face, edge in [('TOP', bounds.top), ('BOTTOM', bounds.bottom)]:
        centers = set()
        for poly in cuts.each():
            b = poly.bbox()
            if not poly.is_box() or b.width() != 48 or b.height() != 320:
                continue
            tip = b.top if face == 'TOP' else b.bottom
            if abs(tip-edge) != 40 or (ccp & db.Region(db.Box(b.left,tip-1,b.right,tip+1))).is_empty():
                continue
            centers.add(b.center().x)
        for start in sorted(centers):
            if start-171 in centers:
                continue
            end = start
            while end+171 in centers:
                end += 171
            if end == start or (end-start == 171 and start != 0 and end != bounds.right):
                continue
            for x in range(start//114*114, min(bounds.right, ((end+113)//114)*114), 114):
                # Group 2 is the site containing a half-site cut.
                group = 2 if any(c%114 and x < c < x+114 for c in range(start,end+1,171)) else 1
                hints.append(f'        EDGETYPE {face} CM0B_GROUP_{group} RANGE {x/2000:g} {(x+114)/2000:g} ;')
    # A one-site setback from the normal 24.5 nm OD tip leaves 81.5 nm.
    # Read the first/last OD in each device stripe, including dummy OD.
    stripes = {}
    for poly in db.Region(cell.begin_shapes_rec(layout.layer(6, 0))).merged().each():
        for piece in db.Region(poly).decompose_trapezoids_to_region().each():
            box = piece.bbox()
            stripes.setdefault(box.center().y, []).append(box)
    for face in ('LEFT', 'RIGHT'):
        gaps = [min(b.left - bounds.left if face == 'LEFT' else bounds.right - b.right
                    for b in boxes) for boxes in stripes.values()]
        if any(gap > 163 for gap in gaps):
            raise ValueError(f'{cell.name}: {face} OD setback exceeds the characterized H240 edge class')
        if 163 in gaps:
            hints.append(f'        EDGETYPE {face} {face[0]}_ODMAX_1D5OD ;')
    return hints


def prepare(kit, target, output, m2_spacing='default', abstract_only=False, cdl=None):
    lib=kit/'standard_cells'/LIB
    leaves=db.Layout()
    leaves.read(str(target))
    cell=leaves.top_cell()
    name=cell.name
    assert abs(leaves.dbu-0.0005)<1e-12
    bounds=cell.bbox(leaves.layer(108,0))
    sites,remainder=divmod(bounds.width(),114)
    rows, residual = divmod(bounds.height(), 480)
    if remainder or residual or rows < 1 or bounds.left or bounds.bottom: raise ValueError('unexpected H240 footprint')
    pattern=rf'^MACRO {name}\n.*?^END {name}$'
    directions=logical_interface(lib,name,cdl)
    # The fixture's H240 M2 track pattern is MASK 2 at 20 + 80k nm
    # and MASK 1 at 60 + 80k nm. An integral row translation preserves it.
    # Test both transformations against actual merged metal, including OBS.
    m2=[(part.bbox(),dt) for dt in (255,256) for part in
        db.Region(cell.begin_shapes_rec(leaves.layer(32,dt))).merged().decompose_trapezoids_to_region().each()]
    def phase_ok(reflect):
        for box,dt in m2:
            lo,hi=box.bottom,box.top
            if reflect: lo,hi=bounds.height()-hi,bounds.height()-lo
            # The single-row jumper uses m2_track_mask(); native multirow
            # tracks have the complementary mask origin (physical_tracks.hpp).
            origin=120 if (dt==255)==(rows>1) else 40
            # Require room for a full 20 nm preferred-direction track.
            if lo+20+(origin-lo-20)%160>hi-20: return False
        return True
    if not phase_ok(False):
        raise ValueError(f'{name}: M2 mask does not admit N at H240 row origins')
    axes = 'X Y' if phase_ok(True) else 'Y'
    lines = [f'MACRO {name}', '    FIXEDMASK ;', '    CLASS CORE ;', '    ORIGIN 0 0 ;',
             f'    FOREIGN {name} 0 0 ;', f'    SIZE {sites*.057:.4f} BY {rows*.240:.4f} ;',
             f'    SYMMETRY {axes} ;', '    SITE core ;']
    hints=edge_types(leaves,cell,bounds)
    if hints:
        lines.extend(['    PROPERTY LEF58_EDGETYPE "', *hints, '    " ;'])
    pin_boxes={}
    for layer,number in [('M1',31),('M2',32)]:
        metal=[(dt,shape.box) for dt in (255,256) for shape in cell.shapes(leaves.layer(number,dt)).each()]
        if rows>1:
            metal=[(dt,p.bbox()) for dt in (255,256) for p in
                   db.Region(cell.begin_shapes_rec(leaves.layer(number,dt))).merged().each() if p.is_box()]
        for label in cell.shapes(leaves.layer(202,number)).each():
            if not label.is_text(): continue
            pin=label.text.string
            point=db.Point(label.text.x,label.text.y)
            hits=[entry for entry in metal if entry[1].contains(point)]
            if len(hits)!=1: raise ValueError(f'ambiguous {layer} pin {pin}')
            # Use the highest labelled access layer. Lower metal is physical
            # wiring and remains visible to the router as an obstruction.
            if pin not in pin_boxes or pin_boxes[pin][0]!=layer: pin_boxes[pin]=(layer,[])
            boxes=pin_boxes[pin][1]
            if hits[0] not in boxes: boxes.append(hits[0])

    rails={}
    rail_shapes=[(dt,p.bbox()) for dt in (255,256) for p in
                 db.Region(cell.begin_shapes_rec(leaves.layer(180,dt))).merged().each() if p.is_box()]
    for label in cell.shapes(leaves.layer(202,180)).each():
        if not label.is_text(): continue
        pos=db.Point(label.text.x,label.text.y)
        hits=[entry for entry in rail_shapes if entry[1].contains(pos)]
        if len(hits)!=1: raise ValueError(f'ambiguous M0 power pin {label.text.string}')
        boxes=rails.setdefault(label.text.string,[])
        if hits[0] not in boxes: boxes.append(hits[0])
    supplies={'VDD':'POWER','VPP':'POWER','VSS':'GROUND','VBB':'GROUND'}
    if set(pin_boxes) != set(directions)-supplies.keys():
        raise ValueError(f'{name}: signal labels differ from logical interface')
    for pin in sorted(directions):
        lines.append(f'    PIN {pin}')
        lines.extend([f'        DIRECTION {directions[pin]} ;',
                      f'        USE {supplies.get(pin,"SIGNAL")} ;'])
        if pin in rails:
            lines.append('        SHAPE ABUTMENT ;')
        groups=[]
        if pin in pin_boxes: layer,boxes=pin_boxes[pin]
        elif pin in rails: layer,boxes='M0',rails[pin]
        elif pin in ('VBB','VPP'):
            nw=db.Region(cell.begin_shapes_rec(leaves.layer(3,0))).merged()
            layer='NW' if pin=='VPP' else 'PW'
            region=(nw & db.Region(bounds)) if pin=='VPP' else (db.Region(bounds)-nw)
            # The original multi-height macros expose each disconnected well
            # as a separate PORT on the same body PIN.
            boxes=[]
            for band in region.merged().each():
                shapes=db.Region(band).decompose_trapezoids_to_region()
                if not all(poly.is_box() for poly in shapes.each()):
                    raise ValueError(f'{name}: nonrectilinear {pin} well')
                groups.append([(None,poly.bbox()) for poly in shapes.each()])
            if not groups: raise ValueError(f'{name}: no {pin} well')
        else: raise ValueError(f'{name}: missing physical port for {pin}')
        for group in groups or [boxes]:
            lines.extend(['        PORT',f'        LAYER {layer} ;'])
            lines.extend(rect(box,None if dt is None else dt-254) for dt,box in group)
            lines.append('        END')
        lines.append(f'    END {pin}')
    obs=[]
    via1_keepouts=[]
    for layer,items in [('M0',[(180,255),(180,256)]),('M1',[(31,255),(31,256)]),('VIA0',[(159,250)]),
                        ('M2',[(32,255),(32,256)]),('VIA1',[(51,250)]),
                        ('M3',[(33,315),(33,316)]),('VIA2',[(52,290)]),('M4',[(34,330)]),('VIA3',[(53,330)]),('M5',[(35,360)]),('VIA4',[(54,350)]),
                        ('OD',[(6,0)]),('VTS_N',[(23,0)]),('VTS_P',[(24,0)]),('TPO_2',[(17,17)])]:
        shapes=[]
        for number,dt in items:
            region=db.Region(cell.begin_shapes_rec(leaves.layer(number,dt)))
            mask=None
            if layer=='M0':
                mask=dt-254
                region-=db.Region(cell.begin_shapes_rec(leaves.layer(180,109 if mask==1 else 110)))
                # Expose the exact labelled rail rectangles once, as PG pins.
                for boxes in rails.values():
                    for rail_dt, box in boxes:
                        if rail_dt == dt:
                            region -= db.Region(box)
            if layer=='M3': mask=dt-314
            if layer in ('M1','M2'):
                mask=dt-254
                for pin_layer,boxes in pin_boxes.values():
                    if pin_layer!=layer: continue
                    for pin_dt,box in boxes:
                        if pin_dt==dt: region-=db.Region(box)
            for poly in (region.decompose_trapezoids_to_region() if rows>1 else region).each():
                if not poly.is_box(): raise ValueError(f'nonrectangular {layer} obstruction')
                box=poly.bbox()
                if layer=='M2' and box.height()>48:
                    # An external 20 nm VIA1 cut has an 80 x 20 nm M2 pad.
                    # The pad projects 30 nm beyond each cut end. Reserve the
                    # 60 nm M2 corner spacing even for a different mask.
                    via1_keepouts.append(rect(box.enlarged(180,120) & bounds))
                if layer=='VIA1':
                    # Square via cuts can violate the projected 94 nm space
                    # even when their Euclidean corner distance exceeds it.
                    for dx,dy in ((100,188),(188,100)):
                        via1_keepouts.append(rect(box.enlarged(dx,dy) & bounds))
                if layer=='M2' and m2_spacing=='ends':
                    # M2.S.5 requires 60 nm of projected corner clearance.
                    box=db.Box(max(bounds.left,box.left-120),box.bottom,
                               min(bounds.right,box.right+120),box.top)
                shapes.append(rect(box,mask))
        if shapes:
            spacing=' SPACING 0.094' if layer=='VIA1' else ''
            if layer=='M2' and m2_spacing in ('0.060','0.140'): spacing=f' SPACING {m2_spacing}'
            obs.extend([f'        LAYER {layer}{spacing} ;',*shapes])
    if via1_keepouts and m2_spacing!='exact':
        obs.extend(['        LAYER VIA1 SPACING 0.000 ;',*via1_keepouts])
    lines.extend(['    OBS', *obs, '    END', f'END {name}'])
    macro='\n'.join(lines)
    if rows>=2 and isolated_body_port_model(target)=='library-supplies':
        from separate_power import entries, verify_abstract
        verify_abstract(macro,entries(leaves,cell))
    period,parities=colored_site_phases(macro)
    if not parities: raise ValueError(f'{name}: no common coloured M1/M3 site phase')
    output.mkdir(exist_ok=True,parents=True)
    if abstract_only:
        (output/'generated-macro.lef').write_text(macro+'\n')
        return
    lef=next(lib.glob('**/lef/*/lef/*svt.lef')).read_text()
    (output/'cell-library.lef').write_text(re.sub(pattern,lambda m:macro,lef,flags=re.M|re.S))
    (output/'generated-macro.lef').write_text(macro+'\n')
    ref=db.Layout()
    ref.read(str(next(lib.glob('**/gds/*/*.gds'))))
    for master in ref.each_cell():
        if master.name.startswith(('TAPCELL','BOUNDARY','FILL')) and master.name.endswith('BWP240H8P57PDSVT'):
            leaves.create_cell(master.name).copy_tree(master)
    leaves.write(str(output/'leaves.gds'))
    directions=dict(re.findall(r'^    PIN (\w+)\n(?:(?!^    END ).)*?^        DIRECTION (\w+) ;',macro,re.M|re.S))
    inputs=[pin for pin in pin_boxes if directions.get(pin)=='INPUT']
    outputs=[pin for pin in pin_boxes if directions.get(pin)=='OUTPUT']
    signals={pin for pin,direction in directions.items() if direction in ('INPUT','OUTPUT')}
    if not inputs or not outputs or set(pin_boxes)!=signals:
        raise ValueError('fixture needs a generated access shape for every library input and output')
    # Give each output of each DUT its own load, including multi-output cells.
    buses=[]
    for j in range(len(outputs)):
        bus='Z' if len(outputs)==1 else f'dut_out_{j}'
        while bus in inputs or bus in buses:
            bus+='_out'
        buses.append(bus)
    ports=[f'input {k}' for k in inputs]+[f'output [29:0] {bus}' for bus in buses]
    verilog=['module MGEN_CONTEXT('+', '.join(ports)+');']
    for i in range(30):
        pins=[f'.{k}({k})' for k in inputs]+[f'.{k}({bus}[{i}])' for k,bus in zip(outputs,buses)]
        verilog.append(f'{name} dut_{i} ('+', '.join(pins)+');')
    (output/'probe.v').write_text('\n'.join(verilog+['endmodule','']))
    if len(outputs)>1:
        # Order loads above and below their driver columns instead of
        # interleaving unrelated buses along one edge of the fixture.
        groups={}
        for j,pin in enumerate(outputs):
            boxes=pin_boxes[pin][1]
            cx=sum(box.center().x for _,box in boxes)/len(boxes)
            for i in range(30):
                row,col=divmod(i,6)
                side='BOTTOM' if row<2 else 'TOP'
                groups.setdefault((col,side),[]).append((bounds.width()-cx if col%2 else cx,f'{buses[j]}[{i}]'))
        entries=[' '.join((str(col),side,*(pin for _,pin in sorted(group)))) for (col,side),group in groups.items()]
        (output/'output-groups').write_text('\n'.join(entries)+'\n')
    else:
        (output/'output-groups').unlink(missing_ok=True)
    sym=re.search(r'\bSYMMETRY ([^;]+);',macro)
    (output/'placement-policy.tcl').write_text(
        'set dut_orientations {'+' '.join(orientations(sym[1].split() if sym else []))+'}\n'
        +f'set dut_x_period {period}\n'
        +'set dut_x_parities {'+' '.join(map(str,sorted(parities)))+'}\n')
    (output/'row-count').write_text(str(rows)+'\n')
    (output/'sites').write_text(str(sites)+'\n')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for arg in ('kit','target','output'): parser.add_argument(arg,type=Path)
    parser.add_argument('--m2-spacing',choices=['default','exact','ends','0.060','0.140'],default='default',
                        help='default reserves space for external via pads; exact uses physical metal and via shapes')
    parser.add_argument('--cdl',type=Path)
    parser.add_argument('--abstract-only',action='store_true')
    args=parser.parse_args()
    prepare(args.kit,args.target,args.output,args.m2_spacing,args.abstract_only,args.cdl)
