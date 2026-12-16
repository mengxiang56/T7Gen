"""Attach signal nets to every coupon in an archived full-library abutment run."""
import argparse
from collections import defaultdict, deque
import json
from pathlib import Path
import re
import shutil

from catalog_settings import write_route
from fixture_names import TOP, fixture_top
from qualify_cell import MACRO, describe, verilog_identifier
from library_placement_checks import TapFlanks, reserve_test_guards, guard_released_slots
from replay_library_placement import release_requested_fillers
from routed_neighbor_report import positions


def connect(instances, macros, edge, top=TOP):
    groups = defaultdict(list)
    for master, inst in instances:
        groups[int(inst.split('_')[1])].append((master, inst))

    # Follow the six-column packing order in a snake, keeping each pair adjacent.
    cases = list(groups)
    if not edge:
        strips = [cases[i:i + 6] for i in range(0, len(cases), 6)]
        cases = [case for i, strip in enumerate(strips) for case in (strip[::-1] if i % 2 else strip)]

    recent = deque(maxlen=32)
    pending = deque()
    inputs = []
    nets = {}
    bindings = {}
    for case in cases:
        for master, inst in groups[case]:
            pins = macros[master]
            bindings[inst] = {}
            used = set()
            for pin, direction in pins.items():
                if direction == 'output':
                    continue
                net = pending.popleft() if pending else next((n for n in recent if n not in used), None)
                if net is None:
                    net = f'SRC_{len(inputs)}'
                    inputs.append(net)
                    nets[net] = [['PIN', net]]
                    recent.append(net)
                nets[net].append([inst, pin])
                bindings[inst][pin] = net
                used.add(net)
            for pin, direction in pins.items():
                if direction == 'output':
                    net = f'NET_{len(nets)}'
                    nets[net] = [[inst, pin]]
                    bindings[inst][pin] = net
                    pending.append(net)
                    recent.appendleft(net)

    outputs = list(pending)
    if not outputs:
        # A final input-heavy instance can consume every pending driver.
        # Observe an already driven signal at the block boundary in that case.
        outputs = [net for net in reversed(nets) if nets[net][0][0] != 'PIN'][:1]
    for net in outputs:
        nets[net].append(['PIN', net])
    if not inputs or not outputs or any(len(ends) < 2 for ends in nets.values()):
        raise ValueError('fixture needs a source and a load on every signal net')
    ports = ['input ' + n for n in inputs] + ['output ' + n for n in outputs]
    lines = [f'module {top}(' + ', '.join(ports) + ');']
    lines.extend('wire ' + n + ';' for n in nets if n not in inputs and n not in outputs)
    for master, inst in instances:
        pins = ', '.join(f'.{verilog_identifier(p)}({n})' for p, n in bindings[inst].items())
        lines.append(f'{verilog_identifier(master)} {inst} ({pins});')
    return '\n'.join(lines + ['endmodule', '']), nets


def prepare(source, out, frozen=()):
    # Preserve the original top for frozen DEF and configured deck comparisons.
    context = fixture_top(source)
    jobs = (source / 'jobs').read_text().splitlines()
    if set(frozen) - set(jobs):
        raise ValueError('unknown frozen fixture')
    out.mkdir(parents=True)
    macros = {m[1]: describe(m[2])['pins'] for m in MACRO.finditer((source / 'cell-library.lef').read_text())}
    tools = Path(__file__).resolve().parent
    target=(source/'top').read_text().strip()
    (out/'top').write_text(target+'\n')
    geometry_reader=TapFlanks(source/'leaves.gds')
    for name in ('cell-library.lef', 'leaves.gds'):
        shutil.copyfile(source/name,out/name)
    write_route(out/'route_fixture.tcl')
    for name in ('qualification_eda.sh','tap_fixture.tcl','check_layout.py',
                 'boundary_abutment.tcl','library_integration.tcl'):
        shutil.copyfile(tools/name,out/name)
    marker='setDesignMode -process 7\n'
    template=(tools/'surround.tcl').read_text().replace(f'set init_top_cell {TOP}', f'set init_top_cell {context}')
    if template.count(marker)!=1:
        raise ValueError('unexpected placement template')
    (out/'surround.tcl').write_text(template.replace(marker,marker+(tools/'route_frozen.tcl').read_text()))
    (out / 'jobs').write_text('\n'.join(jobs) + '\n')
    for job in jobs:
        old, new = source / job, out / job
        new.mkdir()
        placement = (old / 'qualification.tcl').read_text()
        placement=placement.replace('set pin_test 0', 'set pin_test 1')+'\nset require_legal_placement 1\nset library_integration 1\n'
        instances = re.findall(r'^\s*(\S+) (q_\d+_\d+)\s*\(\s*\);', (old / 'probe.v').read_text(), re.M)
        requested = re.findall(r'\{(q_\d+_\d+) [\d.]+ [\d.]+ \w+\}', placement)
        if sorted(requested) != sorted(i for _, i in instances):
            raise ValueError('instance mismatch in ' + job)
        if job in frozen:
            # A filled, scan-rich fixture may require a scan definition for global placement.
            # Import its accepted placement and the final tap masters selected by the original flow.
            geometry = re.sub(r'^NETS \d+ ;.*?^END NETS\n', '', (old / 'fixture.def').read_text(), flags=re.M | re.S)
            placed = dict(re.findall(r'^- (q_\d+_\d+) ([^\s;]+)(?=[\s;])', geometry, re.M))
            instances = [(placed[i], i) for _, i in instances]
        verilog, nets = connect(instances, macros, job.startswith('edge-'), top=context)
        if job in frozen:
            current=positions(old/'fixture.def')
            geometry,verilog,released=release_requested_fillers(geometry,verilog,current,current)
            geometry=guard_released_slots(geometry,released,geometry_reader,current)
            (new/'frozen-placement.def').write_text(geometry)
        else:
            planned={}
            masters=dict((inst,m) for m,inst in instances)
            pattern=r'^([ \t]*)\{(q_\d+_\d+) ([\d.]+) ([\d.]+) (N|S|FN|FS)\}[ \t]*$'
            for _,inst,x,y,o in re.findall(pattern,placement,re.M):
                planned[inst]=(masters[inst],round(float(x)*2000),round(float(y)*2000),o)
            guards=reserve_test_guards(geometry_reader,planned,target)
            released={}
            for inst,(m,x,y,o) in planned.items():
                if m.startswith('FILL1NOBCM'):
                    released[inst]=dict(requested=inst,master=m,x=x,y=y,orient=o)
                    verilog,count=re.subn(r'^\S+ '+inst+r' \(\);\n','',verilog,flags=re.M)
                    if count!=1: raise ValueError('expected physical filler '+inst)
            physical=[f'module {context}();']
            physical.extend(f'{verilog_identifier(m)} {i} ();' for m,i in instances if i not in released)
            (new/'placement-probes.v').write_text('\n'.join(physical+['endmodule','']))
            def position(match):
                indent,inst=match[1],match[2]
                _,x,y,o=planned[inst]
                return '' if inst in released else f'{indent}{{{inst} {x/2000:.4f} {y/2000:.4f} {o}}}'
            placement=re.sub(pattern,position,placement,flags=re.M)
            placement+='\nset integration_guards {\n'+''.join(
                f'    {{{i} {x/2000:.4f} {y/2000:.4f} {o}}}\n' for i,x,y,o in guards)+'}\n'
        (new/'released-fillers.json').write_text(json.dumps(released,indent=2)+'\n')
        (new/'qualification.tcl').write_text(placement)
        (new / 'probe.v').write_text(verilog)
        (new / 'plan.json').write_text(json.dumps(nets, separators=(',', ':')))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('source', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--frozen', nargs='*', default=[], help='import the baseline DEF for these fixtures')
    a = p.parse_args()
    prepare(a.source, a.output, a.frozen)
