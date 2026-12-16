"""Retile supported H240 filler pairs identified by coincident Calibre OD checks."""
import json
import re

import klayout.db as db

from fixture_names import fixture_top
from qualification_report import bbox, result

# Equivalent-width patterns verified with the H8/P57 physical library.
PATTERNS = {4: (3, 3), 8: (4, 3, 3), 12: (8, 3, 3),
            16: (12, 3, 3), 32: (16, 12, 3, 3), 64: (32, 16, 12, 3, 3)}


def matches_gap(placed, library, left, right, sample_y):
    """Check both OD edges and the entire intervening strip in the current DEF."""
    if left % 10 or right % 10 or right-left <= 5540:
        return False
    x1, x2 = left//10, right//10
    window = db.Region(db.Box(x1-1, sample_y, x2+1, sample_y+1))
    section = db.Region()
    for master, x, y, orient in placed.values():
        _, width, height = library.outline(master, orient)
        if x >= x2+1 or x+width <= x1-1 or not y <= sample_y < y+height:
            continue
        section += library.layer(master, orient, 6).moved(x,y) & window
    expected = db.Region(db.Box(x1-1,sample_y,x1,sample_y+1))
    expected.insert(db.Box(x2,sample_y,x2+1,sample_y+1))
    return (section ^ expected).is_empty()


def automatic_filler(name):
    return name.startswith(('FILLER_', 'od_retile_'))


def long_od_gaps(placed, library, x1, x2, band):
    window = db.Region(db.Box(x1-1200, band, x2+1200, band+1))
    section = db.Region()
    for master, x, y, orient in placed.values():
        _, width, height = library.outline(master, orient)
        if x+width >= x1-1200 and x <= x2+1200 and y <= band < y+height:
            section += library.layer(master, orient, 6).moved(x, y) & window
    spans = sorted((p.bbox().left, p.bbox().right) for p in section.merged().each())
    return {(end, start) for (_, end), (start, _) in zip(spans, spans[1:])
            if start-end > 554 and end <= x2 and start >= x1}


def safe_retile(before, after, library, left, right, row, x1, x2, target):
    for band in (row+102, row+378):
        if long_od_gaps(after, library, x1, x2, band) - long_od_gaps(before, library, x1, x2, band):
            return False
        if matches_gap(after, library, left, right, band):
            return False

    def tap_issues(items):
        nearby = {i: v for i, v in items.items() if abs(v[2]-row) <= 1920 and
                  v[1] <= x2+228 and v[1]+library.outline(v[0], v[3])[1] >= x1-228}
        targets = {target} if target else {v[0] for i, v in nearby.items() if i.startswith('q_')}
        return {(q['tap'], q['side'], q['neighbor']) for m in targets | {''}
                for q in library.conflicts(nearby, m)}

    return not (tap_issues(after) - tap_issues(before))


def rewrite_automatic(text, names, placed):
    entries = []
    for name in names:
        pattern = (r'^- '+re.escape(name)+
                   r' (\S+) \+ SOURCE DIST \+ (PLACED|FIXED) \( (\d+) (\d+) \) (\w+)([^;]*);\n')
        match = re.search(pattern, text, re.M)
        if not match or (automatic_filler(name) and match[2] != 'PLACED'):
            raise ValueError(f'expected an editable automatic component: {name}')
        if name in placed:
            master, px, py, orient = placed[name]
            entries.append(f'- {name} {master} + SOURCE DIST + {match[2]} ( {px} {py} ) {orient}{match[6]};\n')
        text, count = re.subn(pattern, '', text, flags=re.M)
        if count != 1:
            raise ValueError(f'nonunique component: {name}')
    return text.replace('END COMPONENTS', ''.join(entries)+'END COMPONENTS')


def continuous_small_fillers(text, placed, library, left, right, row, used, target=None):
    suffix = 'BWP240H8P57PDSVT'
    small = {'FILL1'+suffix: 1, 'FILL2'+suffix: 2}
    row_items = sorted((x, i, m, o) for i, (m, x, y, o) in placed.items() if y == row)
    for ix, (x, first, m1, orient) in enumerate(row_items[:-1]):
        nx, second, m2, o2 = row_items[ix+1]
        if m1 not in small or m2 not in small or small[m1]+small[m2] < 3:
            continue
        sites = small[m1]+small[m2]
        if orient != o2 or {first, second} & used or nx != x+small[m1]*114:
            continue
        if x*10 < left or (x+sites*114)*10 > right:
            continue
        auto, other = (first, second) if automatic_filler(first) else (second, first)
        if not automatic_filler(auto):
            continue
        after = placed.copy()
        edited = [auto, other]
        x1, x2 = x, x+sites*114
        if automatic_filler(other):
            after[auto] = (f'FILL{sites}'+suffix, x, row, orient)
            del after[other]
        else:
            # Move only a source-distributed tap without colored M1. A requested
            # filler keeps its master, origin and orientation throughout replay.
            auto_left = auto == first
            tap_index = ix-1 if auto_left else ix+2
            if not 0 <= tap_index < len(row_items):
                continue
            tx, tap, tm, to = row_items[tap_index]
            if not tap.startswith('WELLTAP_') or not tm.startswith('TAPCELL') or tap in used:
                continue
            _, tw, th = library.outline(tm, to)
            if th != 480 or (tx+tw != x if auto_left else tx != x2):
                continue
            if any(not db.Region(library.layout.cell(tm).begin_shapes_rec(library.layout.layer(31, dt))).is_empty()
                   for dt in (255, 256)):
                continue
            auto_master = placed[auto][0]
            aw = small[auto_master]*114
            after[tap] = (tm, tx+(aw if auto_left else -aw), row, to)
            ax = tx if auto_left else tx+tw-aw
            after[auto] = (auto_master, ax, row, orient)
            edited = [auto, tap]
            x1, x2 = min(tx, placed[auto][1]), max(tx+tw, placed[auto][1]+aw)
            # The transferred sites may meet another OD-free auto filler on
            # the opposite face. Merge those sites into a real FILL3/FILL4.
            for fx, neighbor, fm, fo in row_items:
                if neighbor in (auto, other) or neighbor in used or not automatic_filler(neighbor):
                    continue
                if fm not in small or fo != orient or small[fm]+small[auto_master] < 3:
                    continue
                if fx+small[fm]*114 != ax and ax+aw != fx:
                    continue
                total = small[fm]+small[auto_master]
                after[auto] = (f'FILL{total}'+suffix, min(fx, ax), row, orient)
                del after[neighbor]
                edited.append(neighbor)
                x1, x2 = min(fx, x1), max(fx+small[fm]*114, x2)
                break
        if not safe_retile(placed, after, library, left, right, row, x1, x2, target):
            continue
        old_sites = [small[placed[i][0]] for i in edited if placed[i][0] in small]
        new_sites = [library.outline(after[i][0], orient)[1]//114 for i in edited
                     if i in after and automatic_filler(i)]
        change = dict(left=first, small=second, start_x=x, row=row, old_sites=old_sites,
                      new_sites=new_sites, component_delta=len(after)-len(placed),
                      edited=edited, protected=None if automatic_filler(other) else other,
                      marker_x=left, paired_right_edges=[right])
        return rewrite_automatic(text, edited, after), after, change
    return None


def retile(def_text, placed, library, checks, target=None):
    record = json.loads((checks / 'invocation.json').read_text())
    units, markers = result(checks, fixture_top(checks.parents[3]), record['original_sha256'])
    if units != 20000:
        raise ValueError('unexpected Calibre grid')
    edges = set()
    spans = set()
    for rule, shape in markers:
        box = bbox(shape)
        if rule == 'H240.OD.S.1.10' and box.width() == 0:
            edges.add((box.left, box.bottom, box.top))
        if rule == 'H240.OD.S.29' and box.height() == 0:
            spans.add((box.left, box.right, box.bottom))

    placed = placed.copy()
    origins = {(x, y): (i, m, o) for i, (m, x, y, o) in placed.items()}
    rows = {}
    for inst, (master, x, y, orient) in placed.items():
        if re.fullmatch('FILLER_.*', inst) and master.startswith('FILL'):
            rows.setdefault(y, []).append((inst, master, x, orient))
    changes = []
    used = set()
    for left, low, high in sorted(edges):
        # The companion horizontal marker may lie above or below its physical row.
        right_edges = {right for start, right, hy in spans
                       if start == left and min(abs(hy-low), abs(hy-high)) <= 2780
                       and (right, low, high) in edges}
        if not right_edges:
            right_edges = {x for x,b,t in edges if b==low and t==high and 5540<x-left<=8960}
        sy = (low + high) // 20
        right_edges = {right for right in right_edges if matches_gap(placed,library,left,right,sy)}
        if not right_edges:
            continue
        for y, fillers in rows.items():
            if not y <= sy < y + 480:
                continue
            repair = next((res for right in sorted(right_edges)
                           if (res := continuous_small_fillers(def_text,placed,library,left,right,y,used,target))),None)
            if repair:
                def_text,placed,change=repair
                used.update(change['edited'])
                changes.append(change)
                continue
            for inst, master, x, orient in fillers:
                _, width, height = library.outline(master, orient)
                if inst in used or width // 114 not in PATTERNS or not x*10 <= left <= (x+width)*10:
                    continue
                # Require a real 6/0 OD edge at the reported x and a free automatic
                # FILL2 immediately on its right. Keep any test probe or tap guard.
                edge_x = left//10-x
                row_slice = db.Region(db.Box(0, sy-y, width, sy-y+1))
                section = library.layer(master, orient, 6) & row_slice
                if not any(poly.bbox().right == edge_x for poly in section.each()):
                    continue
                adjacent = origins.get((x+width, y))
                if not adjacent:
                    continue
                small, small_master, rotation = adjacent
                if not (small.startswith('FILLER_') and small_master=='FILL2BWP240H8P57PDSVT'
                        and rotation==orient and small not in used):
                    continue
                parts = PATTERNS[width//114]
                new = []
                here = x
                replacements = {}
                for n, sites in enumerate(parts):
                    name = (inst, small)[n] if n<2 else f'od_retile_{small}_{n}'
                    if n>=2 and name in placed:
                        raise ValueError('duplicate instance '+name)
                    new.append(f'- {name} FILL{sites}BWP240H8P57PDSVT + SOURCE DIST + PLACED ( {here} {y} ) {orient} ;\n')
                    replacements[name] = (f'FILL{sites}BWP240H8P57PDSVT', here, y, orient)
                    here += sites*114
                if here != x+width+228:
                    raise ValueError('retile width mismatch')
                for old in (inst, small):
                    # Only reshape automatic, movable filler instances.
                    pat = r'^- '+re.escape(old)+r' \S+ [^;]*\+ PLACED [^;]*;\n'
                    def_text, count = re.subn(pat, '', def_text, flags=re.M)
                    if count!=1:
                        raise ValueError('expected movable filler '+old)
                def_text = def_text.replace('END COMPONENTS', ''.join(new)+'END COMPONENTS')
                placed.update(replacements)
                used.update(replacements)
                changes.append(dict(left=inst, small=small, start_x=x, row=y, old_sites=[width//114,2],
                                    new_sites=parts, marker_x=left, paired_right_edges=sorted(right_edges)))
    delta = sum(c.get('component_delta', len(c['new_sites'])-2) for c in changes)
    def_text = re.sub(r'^COMPONENTS (\d+) ;', lambda m:f'COMPONENTS {int(m[1])+delta} ;',def_text,flags=re.M)
    if not changes:
        raise ValueError('no supported movable filler pair on the reported OD edges; review the geometry')
    return def_text, changes
