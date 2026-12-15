"""Recover invalid H240 fixture environments without accepting failed gates."""
import json
from pathlib import Path
import re


def viable(meta):
    """Slots for unplaced physical-only cells are normalized separately."""
    return (meta['checkPlace'] and not meta['verifyWellTap'] and not meta['checkFiller']
            and not meta['tap_flanks'] and meta['connectivity'] and not meta['bad_nets']
            and meta['routed_expected'] == meta['nets'] and meta['dm0'] and meta['checks'] == 7277)


def shift_taps(text, placed, geo, target):
    """Open a two-site guard on the tap side when the DUT cannot slide.

    Translate only a requested single-row TAP and its existing opposite guard
    into automatic filler space. Keep the tap master, orientation and phase.
    """
    edits = []
    placed = placed.copy()
    for issue in geo.conflicts(placed, target):
        tap = issue['tap']
        master, x, y, orient = placed[tap]
        _, width, height = geo.outline(master, orient)
        if (issue['master'] != target or issue['gap_nm'] or height != 480 or width < 228
                or not master.startswith('TAPCELL') or issue['side'] not in ('left', 'right')
                or not tap.startswith('q_') or any(e['tap'] == tap for e in edits)):
            raise ValueError(f'Unsupported guard conflict {issue}')
        step = 228 if issue['side'] == 'left' else -228
        far = x + width if step > 0 else x - 228
        guard = 'guard_' + tap + ('_right' if step > 0 else '_left')
        filler = 'FILL2BWP240H8P57PDSVT'
        if placed.get(guard) != (filler, far, y, orient):
            raise ValueError(f'Missing opposite guard for {tap}')
        start = far + step
        occupied = []
        covered = 0
        for inst, (m, px, py, po) in placed.items():
            _, w, h = geo.outline(m, po)
            if px < start + 228 and px + w > start and py < y + 480 and py + h > y:
                if not (inst.startswith('FILLER_') and m.startswith('FILL') and py == y and h == 480):
                    raise ValueError(f'Cannot move {tap} through {inst}')
                occupied.append(inst)
                covered += min(px + w, start + 228) - max(px, start)
        if covered != 228:
            raise ValueError(f'Insufficient filler space behind {tap}')
        for inst in occupied:
            text, n = re.subn(r'^- '+re.escape(inst)+r' [^;]*\+ PLACED [^;]*;\n', '', text, flags=re.M)
            if n != 1:
                raise ValueError(inst)
            del placed[inst]
        for inst in (tap, guard):
            m, px, py, po = placed[inst]
            text, n = re.subn(r'^(- '+re.escape(inst)+r' [^;]*?\+ (?:FIXED|PLACED) \( )'
                              +str(px)+' '+str(py)+r'( \) '+po+r'\b)',
                              lambda match: match[1]+f'{px+step} {py}'+match[2], text, flags=re.M)
            if n != 1:
                raise ValueError(inst)
            placed[inst] = (m, px + step, py, po)
        gx = x if step > 0 else x + width - 228
        name = 'guard_final_' + tap + '_' + issue['side']
        if name in placed:
            raise ValueError(name)
        placed[name] = (filler, gx, y, orient)
        text = text.replace('END COMPONENTS',
                            f'- {name} {filler} + SOURCE DIST + FIXED ( {gx} {y} ) {orient} ;\nEND COMPONENTS')
        text = re.sub(r'^COMPONENTS (\d+) ;', lambda m: f'COMPONENTS {int(m[1])+1-len(occupied)} ;',
                      text, flags=re.M)
        edits.append(dict(tap=tap, guard=name, removed=occupied, dx=step))
    if not edits or geo.conflicts(placed, target):
        raise ValueError('Unresolved tap conflict')
    return text, edits


def repair(base):
    from recover import version, run_job, positions, TapFlanks
    current = Path((base/'selected').read_text())
    meta = json.loads((current/'library-integration.json').read_text())
    if viable(meta):
        return
    # An optional OD retile may displace a necessary automatic tap. Prefer
    # the valid earlier geometry, retaining every remaining OD marker.
    if meta['verifyWellTap']:
        while current != base and current.parent.name.startswith(base.parent.name + '-'):
            group = current.parent.name
            group = group.removesuffix('-actual-slots') if group.endswith('-actual-slots') else group.rsplit('-', 1)[0]
            current = current.parents[1]/group/current.name
            if (current/'complete').is_file() and viable(json.loads((current/'library-integration.json').read_text())):
                (base/'selected').write_text(str(current))
                return
            if current == base:
                break
    elif meta['tap_flanks']:
        geo = TapFlanks(current.parent/'leaves.gds')
        target = (current.parent/'top').read_text().strip()
        before = positions(current/'fixture.def')
        text = re.sub(r'^NETS \d+ ;.*?^END NETS\n', '', (current/'fixture.def').read_text(), flags=re.M|re.S)
        text, edits = shift_taps(text, before, geo, target)
        out = version(current, 'isolate')
        v = current/'integration-route.v'
        files = {n: (current/n).read_bytes() for n in ('qualification.tcl', 'plan.json', 'released-fillers.json')}
        files['probe.v'] = (v if v.exists() else current/'probe.v').read_bytes()
        files['frozen-placement.def'] = text.encode()
        files['adjustments.json'] = json.dumps(dict(isolate=edits)).encode()
        for name, data in files.items():
            f = out/name
            if f.exists() and f.read_bytes() != data:
                raise ValueError(f'Inconsistent TAP replay input {f}')
            if not f.exists():
                f.write_bytes(data)
        if not (out/'complete').exists():
            run_job(out)
        if not (out/'complete').exists() or not viable(json.loads((out/'library-integration.json').read_text())):
            raise ValueError(f'Invalid TAP replay at {out}')
        after = positions(out/'routed.def')
        deltas = {e['tap']: e['dx'] for e in edits}
        for inst, (m, x, y, o) in before.items():
            if inst.startswith('q_') and after.get(inst) != (m, x + deltas.get(inst, 0), y, o):
                raise ValueError(f'Requested placement changed unexpectedly: {inst}')
        (base/'selected').write_text(str(out))
        return
    raise ValueError(f'No gate-valid recovery for {base}')
