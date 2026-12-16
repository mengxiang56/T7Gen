"""Construct H240 direct-neighbor coupons on the M1 pin grid and alternating PG rails."""
import re


def orientations(axes):
    return [o for o in ('N','FN','FS','S')
            if (o not in ('FN','S') or 'Y' in axes) and (o not in ('FS','S') or 'X' in axes)]


def rail_and_track(body):
    """Return the rail at the LEF origin and allowed N-oriented x-site parities."""
    pins=re.findall(r'^\s*PIN (\S+)\s*\n(.*?)^\s*END \1[ \t]*$',body,re.S|re.M)
    bottom=None
    phases={0,1}
    for pin,data in pins:
        for layer,geom in re.findall(r'LAYER (\w+) ;(.*?)(?=\bLAYER |\bEND\b)',data,re.S):
            for mask,left,low,right,high in re.findall(r'RECT MASK ([12]) ([-.\d]+) ([-.\d]+) ([-.\d]+) ([-.\d]+) ;',geom):
                if layer=='M0' and pin in ('VDD','VSS') and float(low)<0<float(high):
                    bottom=pin
                if layer=='M1' and not re.search(r'USE (POWER|GROUND)',data):
                    center=(float(left)+float(right))/.114
                    if abs(center-round(center))<1e-5:
                        phases &= {(int(mask)%2-round(center))%2}
    # Precoloured vertical obstructions are also checked by Innovus (the pin
    # name can be null for physical-only cells). Horizontal M1 power shapes
    # do not determine the vertical signal-track phase.
    obs = re.search(r'^\s*OBS\s*\n(.*?)^\s*END[ \t]*$', body, re.M | re.S)
    if obs:
        for geometry in re.findall(r'LAYER M1 ;(.*?)(?=\bLAYER |\Z)', obs[1], re.S):
            for mask, left, low, right, high in re.findall(
                    r'RECT MASK ([12]) ([-.\d]+) ([-.\d]+) ([-.\d]+) ([-.\d]+) ;', geometry):
                x = (float(left) + float(right)) / .114
                if float(high)-float(low) > float(right)-float(left) and abs(x-round(x)) < 1e-5:
                    phases &= {(int(mask) % 2 - round(x)) % 2}
    return bottom,phases


def colored_site_phases(body):
    """Legal N-origin site residues on the coloured vertical M1/M3 tracks."""
    _,m1=rail_and_track(body)
    rects=[]
    for geom in re.findall(r'\bLAYER M3(?:\s+SPACING\s+[.\d]+)?\s*;(.*?)(?=\bLAYER |\bEND\b)',body,re.S):
        for mask,left,_,right,_ in re.findall(r'RECT MASK ([12]) ([-.\d]+) ([-.\d]+) ([-.\d]+) ([-.\d]+) ;',geom):
            rects.append((int(mask),round(float(left)*2000),round(float(right)*2000)))
    if not rects: return 2,m1
    # In DEF units M3 mask 1 repeats at 0+176k and mask 2 at 88+176k.
    # One H240 site is 114 units, giving a period of 88 sites.
    def fits(x,mask,lo,hi):
        start=114*x+lo+24
        return start+(88*(mask-1)-start)%176<=114*x+hi-24
    return 88,{x for x in range(88) if x%2 in m1 and all(fits(x,*r) for r in rects)}


def coupons(target,neighbor,info,physical,all_offsets,tap_context=False):
    """For each side/level/offset try a compatible rail, symmetry and x mask.
    Return both row phases when available. Mirrored alternatives remain inventoried gaps.
    """
    tw,th=info[target]['w'],info[target]['h']
    nw,nh=info[neighbor]['w'],info[neighbor]['h']
    def options(master,row):
        height=info[master]['h']
        bottom,phases=physical[master]
        for vertical in (False,True):
            if vertical and 'X' not in info[master]['sym']: continue
            lower=bottom
            if height%2 and vertical and lower:
                lower='VSS' if lower=='VDD' else 'VDD'
            if lower and (lower=='VSS')!=bool(row%2): continue
            for horizontal in (False,True):
                if horizontal and 'Y' not in info[master]['sym']: continue
                orient=(('N','FN'),('FS','S'))[vertical][horizontal]
                yield orient,{(p+horizontal*info[master]['w'])%2 for p in phases}

    offsets=range(1-nw,tw) if all_offsets else sorted({1-nw,0,tw-1})
    probes=[(side,dx,dy) for side,dy in [('above',th),('below',-nh)] for dx in offsets]
    for dy in range(min(0,th-nh),max(0,th-nh)+1):
        probes.extend([('left',-nw,dy),('right',tw,dy)])
    for side,dx,dy in probes:
        for phase in (0,1):
            y=max(0,-dy)+phase
            x=max(0,-dx)
            # Bundle origin is always odd x-site, odd y-row.
            candidates=[(tx,to,no) for to,ts in options(target,5+y)
                        for no,ns in options(neighbor,5+y+dy) for tx in (x,x+1)
                        if (23+tx)%2 in ts and (23+tx+dx)%2 in ns]
            if candidates:
                tx,to,no=candidates[0]
                yield side,dx,[(target,tx,y,to),(neighbor,tx+dx,y+dy,no)]

    # The reference flow selects tap variants using OD on both flanks.
    # Keep the tested target directly above the tap and vary both flanks.
    if tap_context and re.fullmatch(r'TAPCELL(?:L[12]R[12])?BWP240H8P57PDSVT',neighbor) and th==nh==1:
        for tap_orient in ('N','FN','FS','S'):
            for left_gap in (0,2,4,8):
                for right_gap in (0,2,4,8):
                    base=tw+8
                    by=0 if tap_orient in ('N','FN') else 1
                    orient=('N','FS')[by]
                    above=('FS','N')[by]
                    yield 'tap_context',0,[(target,base,by+1,above),(neighbor,base,by,tap_orient),
                                          (target,base-tw-left_gap,by,orient),
                                          (target,base+nw+right_gap,by,orient)]


def boundary_jobs(out,target,info,physical,masters,first_id):
    """Use the reference endcap insertion roles on two jogged boundaries and both wall families."""
    from qualify_cell import SUFFIX,verilog_identifier
    requests=[]
    jobs=[]
    bottom,phases=physical
    options=[]
    legal_poses=[]
    for yp in (0,1):
        for v in (False,True):
            if v and 'X' not in info['sym']: continue
            lower=bottom
            if lower and v and info['h']%2: lower='VDD' if lower=='VSS' else 'VSS'
            if lower and (lower=='VSS')!=bool(yp): continue
            for f in (False,True):
                if f and 'Y' not in info['sym']: continue
                for xp in phases:
                    pose = ((xp+f*info['w'])%2, yp, (('N','FN'),('FS','S'))[v][f])
                    legal_poses.append(pose)
                    options.append('{%d %d %s}'%pose)
    for wall in ('','CW'):
        for k,size in enumerate((2,4,8)):
            label=f'edge-{wall.lower() or "std"}-{size}'
            selects=[m for m in sorted(masters) if ('ROW' in m and f'ROW{size}{SUFFIX}' in m)
                     or ('ROW' not in m and m.endswith(wall+SUFFIX) and ('CW' in m)==bool(wall))]
            if not selects: continue
            jobs.append(label)
            dest=out/label
            dest.mkdir()
            # Both side walls and every external/jog span must tile with ROW2/4/8.
            # A one-site left setback exposes the odd track phase at vertical walls.
            wall_sites = 6 if wall else 10
            min_width = max(352, 22*(info['w']+2))
            width = 1 + 20 + 8*((min_width-20+7)//8)
            height=max(56,20+info['h']*8)+k
            cuts=[(0,0,1,height), (1,12+k,1+wall_sites+32,24+k),
                  (width-wall_sites-48,33,width,42+k)]
            commands=[]
            probes=[]
            netlist=['module T7GEN_CONTEXT();']
            for master in selects:
                for side in ('left','right','above','below','corner'):
                    ident=first_id+len(requests)
                    inst=f'q_{ident}_0'
                    # Reserve staging positions away from all boundary structures.
                    i=len(commands)
                    x=77+(i%9)*(info['w']+3)
                    y=7+(i//9)*(info['h']+1)
                    possible = [((xp-x)%2, orient) for xp, yp, orient in legal_poses if yp==y%2]
                    if not possible:
                        y += 1
                        possible = [((xp-x)%2, orient) for xp, yp, orient in legal_poses if yp==y%2]
                    if not possible:
                        raise ValueError(f'no legal staging phase for {target}')
                    dx, orient = min(possible, key=lambda p:p[0])
                    x += dx
                    req=dict(id=ident,job=label,kind='boundary',neighbor=master,pin='',offset=None,
                             request=side,probe=inst,placements=[])
                    requests.append(req)
                    netlist.append(f'{verilog_identifier(target)} {inst} ();')
                    commands.append(f'    {{{inst} {x*.057:.4f} {y*.240:.4f} {orient}}}')
                    probes.append('    {%s %s %s {%s}}'%(inst,master,side,' '.join(options)))
            (dest/'probe.v').write_text('\n'.join(netlist+['endmodule','']))
            (dest/'qualification.tcl').write_text(
                f'set require_legal_placement 1\nset core_width {width*.057:.4f}\nset core_height {height*.240:.4f}\nset pin_test 0\n'
                +f'set boundary_grid {{{width} {height} {info["w"]} {info["h"]}}}\n'
                +f'set boundary_wall {{{wall}}}\nset boundary_sizes {{{size}}}\n'
                +'set boundary_cutboxes {'+' '.join('{%d %d %d %d}'%c for c in cuts)+'}\n'
                +'set placements {\n'+'\n'.join(commands)+'\n}\nset boundary_tests {\n'
                +'\n'.join(probes)+'\n}\n')
    return jobs,requests
