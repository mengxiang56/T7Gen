"""Check actual H240 tap flanks in DEF against leaf GDS, including swapped physical masters."""
from collections import defaultdict
from functools import lru_cache
import re

import klayout.db as db

from surround import ORIENT


class TapFlanks:
    def __init__(self, leaves):
        self.layout = db.Layout()
        self.layout.read(str(leaves))
        if self.layout.dbu != 0.0005:
            raise ValueError('H240 expects a 0.5 nm GDS unit')

    @lru_cache(maxsize=None)
    def outline(self, master, orient):
        cell = self.layout.cell(master)
        if cell is None:
            raise ValueError(f'missing GDS for {master}')
        box = db.Trans(ORIENT[orient]) * cell.bbox(self.layout.layer(108, 0))
        return db.Trans(ORIENT[orient], -box.left, -box.bottom), box.width(), box.height()

    @lru_cache(maxsize=None)
    def layer(self, master, orient, layer):
        cell = self.layout.cell(master)
        transform, _, _ = self.outline(master, orient)
        return db.Region(cell.begin_shapes_rec(self.layout.layer(layer, 0))).transformed(transform)

    @lru_cache(maxsize=None)
    def full_implants(self, master, orient, left):
        _, width, height = self.outline(master, orient)
        x = 0 if left else width-1
        strip = db.Region(db.Box(x, 0, x+1, height))
        return tuple(layer for layer in (25, 26) if (strip-self.layer(master, orient, layer)).is_empty())

    def conflicts(self, placed, target):
        # Report deficient isolation for an active DUT/filler within the two-site
        # tested guard width, on a face with full-height opposite implant.
        rows = defaultdict(list)
        taps = []
        for inst,(master,x,y,orient) in placed.items():
            if master.startswith('TAPCELL'):
                taps.append((inst,master,x,y,orient))
            if master == target or master.startswith('FILL'):
                _,w,h = self.outline(master,orient)
                for row in range(y//480,(y+h-1)//480+1):
                    rows[row].append((x,x+w,y,y+h,inst,master,orient))
        issues=[]
        for inst,master,x,y,ori in taps:
            _,w,h=self.outline(master,ori)
            for left,face in ((True,x),(False,x+w)):
                implants=self.full_implants(master,ori,left)
                if not implants:
                    continue
                for lo,hi,b,t,who,near,no in rows[y//480]:
                    gap=face-hi if left else lo-face
                    if not 0<=gap<228 or b>=y+h or t<=y:
                        continue
                    # Check if direct abutment of this leaf would expose active
                    # within the 65 nm PP.S.6 / NP.S.6 spacing neighborhood.
                    width=hi-lo
                    # For other physical fillers use their actual OD separation.
                    # The integration contract reserves two sites for the DUT.
                    reach=130 if near==target else 130-gap
                    if reach<=0:
                        continue
                    scan=db.Box(width-reach if left else 0,max(b,y)-b,
                                width if left else reach,min(t,y+h)-b)
                    od=self.layer(near,no,6)
                    opposite = {25: 26, 26: 25}
                    if any(not (od & self.layer(near, no, opposite[implant]) & db.Region(scan)).is_empty()
                           for implant in implants):
                        issues.append(dict(tap=inst,tap_master=master,side='left' if left else 'right',
                                           neighbor=who,master=near,gap_nm=gap/2))
        return issues


def reserve_test_guards(geometry, placed, target):
    """Move the tested active cell by whole pairs of sites; keep tap type and M1 phase."""
    reserved = []
    conflicts=defaultdict(list)
    for issue in geometry.conflicts(placed,target):
        conflicts[issue['neighbor']].append(issue)
    for inst,issues in conflicts.items():
        issue=issues[0]
        if len({item['side'] for item in issues})!=1 or any(item['gap_nm']!=0 for item in issues):
            raise ValueError(f'incompatible tap guard requirements: {issues}')
        master,x,y,orient = placed[inst]
        if master != target or issue['gap_nm'] != 0:
            raise ValueError(f'update fixture flank before routing: {issue}')
        direction = -1 if issue['side'] == 'left' else 1
        dx = direction*228
        _,w,h = geometry.outline(master,orient)
        new_box = db.Box(x+dx,y,x+w+dx,y+h)
        for other,(m,ox,oy,o) in placed.items():
            if other == inst:
                continue
            _,ow,oh = geometry.outline(m,o)
            if new_box.overlaps(db.Box(ox,oy,ox+ow,oy+oh)):
                raise ValueError(f'no space to isolate {inst} from {issue["tap"]} without moving {other}')
        placed[inst]=(master,x+dx,y,orient)
        guard_x=x+w-228 if direction<0 else x
        for gy in sorted({placed[item['tap']][2] for item in issues}):
            if gy<y or gy+480>y+h or (gy-y)%480:
                raise ValueError(f'tap is misaligned with {inst} at {gy}')
            guard='integration_guard_'+inst+(f'_r{(gy-y)//480}' if h!=480 else '')
            guard_orient=orient if h==480 else ('N' if gy//480%2 else 'FS')
            placed[guard]=('FILL2BWP240H8P57PDSVT',guard_x,gy,guard_orient)
            reserved.append((guard,guard_x,gy,guard_orient))
    return reserved


def guard_released_slots(def_text, slots, geometry, placed):
    """Prevent addFiller merging a row of released sites into active next to an exposed tap."""
    open_sites={(v['x'],v['y']) for v in slots.values() if 'guard' not in v}
    guards=[]
    for inst,(master,x,y,orient) in placed.items():
        if not master.startswith('TAPCELL'):
            continue
        _,width,height=geometry.outline(master,orient)
        if height!=480:
            continue
        for left in (True,False):
            start=x-114 if left else x+width
            step=-114 if left else 114
            first=[(start+step*i,y) for i in range(3)]
            if not all(site in open_sites for site in first):
                continue
            if not geometry.full_implants(master,orient,left):
                continue
            name='integration_guard_'+inst+('_L' if left else '_R')
            gx=min(first[0][0],first[1][0])
            guards.append(f'- {name} FILL2BWP240H8P57PDSVT + SOURCE DIST + FIXED ( {gx} {y} ) {orient} ;\n')
            for site in first[:2]:
                open_sites.remove(site)
                for v in slots.values():
                    if (v['x'],v['y'])==site:
                        v.update(guard=name,guard_x=gx)
    if guards:
        def_text=re.sub(r'^COMPONENTS (\d+) ;',lambda m:f'COMPONENTS {int(m[1])+len(guards)} ;',def_text,flags=re.M)
        def_text=def_text.replace('END COMPONENTS',''.join(guards)+'END COMPONENTS')
    return def_text


def retile_reported_auto_taps(def_text, report, geometry, placed):
    """Repair only diagnosed redundant automatic taps beside a fixed requested tap."""
    text = report.read_text()
    boxes = re.findall(r'Bounds: \(([\d.]+), ([\d.]+)\) \(([\d.]+), ([\d.]+)\)', text)
    total = re.search(r'Found (\d+) violations in total', text)
    if not total or len(boxes) != int(total[1]):
        raise ValueError('incomplete verifyWellTap report')
    auto = [(i, m, x, y, o) for i, (m,x,y,o) in placed.items()
            if i.startswith('WELLTAP_') and m.startswith('TAPCELL')]
    probes = [(x, y, geometry.outline(m,o)[1]) for i,(m,x,y,o) in placed.items()
              if i.startswith('q_') and m.startswith('TAPCELL')]
    repaired = {}
    for bounds in boxes:
        l, b, r, t = [round(float(n)*2000) for n in bounds]
        candidates = []
        for inst, master, x, y, orient in auto:
            _, width, height = geometry.outline(master, orient)
            if abs(2*x+width-l-r) > 6 or abs(2*y+height-b-t) > 6:
                continue
            close = any(abs(py-y)==480 and max(0,px-x-width,x-px-pw)<342 for px,py,pw in probes)
            if close and height == 480:
                candidates.append((inst, master, width))
        if len(candidates)!=1:
            raise ValueError(f'tap report needs individual review at {bounds}')
        inst, master, width = candidates[0]
        if inst in repaired or width%114:
            raise ValueError(f'ambiguous tap geometry: {inst}')
        replacement = f'FILL{width//114}BWP240H8P57PDSVT'
        orient = placed[inst][3]
        if geometry.outline(replacement,orient)[1:] != (width,480):
            raise ValueError(f'no same-size filler for {inst}')
        def_text, n = re.subn(r'^- '+re.escape(inst)+' '+re.escape(master)+' ',
                               '- tap_site_filler_'+inst+' '+replacement+' ', def_text, flags=re.M)
        if n != 1:
            raise ValueError(f'expected exactly one automatic tap {inst}')
        repaired[inst] = replacement
    return def_text, repaired


if __name__ == '__main__':
    import argparse
    import json
    from pathlib import Path
    from routed_neighbor_report import positions

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('leaves', type=Path)
    parser.add_argument('placement', type=Path)
    parser.add_argument('target', help='full generated master name')
    args = parser.parse_args()
    actual = positions(args.placement)
    if not any(v[0]==args.target for v in actual.values()):
        parser.error('target not placed in DEF')
    conflicts = TapFlanks(args.leaves).conflicts(actual, args.target)
    print(json.dumps(conflicts, indent=2))
    raise SystemExit(int(bool(conflicts)))
