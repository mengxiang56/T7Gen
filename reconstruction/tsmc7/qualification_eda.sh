#!/usr/bin/env bash
# Run inside the generated working directory. N7_ROOT points to the licensed kit.
set -eu
work=$PWD
case "$1" in
    innovus)
        export MGEN_FIXTURE=1 MGEN_SITES=1
        while read -r job; do
            (cd "$job"
             if [[ -e placed.gds || -e routed.gds ]]; then echo "Output already exists in $job, use a fresh job directory"; exit 2; fi
             ln -sf ../cell-library.lef ../leaves.gds ../route_fixture.tcl .
             if [[ -s placement-probes.v && ! -e frozen-placement.def ]]; then
                 STDGEN_BUILD_PLACEMENT=1 innovus -nowin -batch -files "$work/surround.tcl" > placement-build.log 2>&1 || exit 2
                 test -s placement.rpt && test -s fixture.def || { tail -40 placement-build.log; exit 2; }
                 # Keep the actual swapped physical masters; all signal bindings must survive.
                 python3 - <<'PYTHON' || exit 2
from pathlib import Path
import re
geometry = Path('fixture.def').read_text()
components = {
    inst: (master, attributes) for inst, master, attributes in
    re.findall(r'^- (q_\d+_\d+) ([^\s;]+)([^;]*);', geometry, re.M)
}
def selected(match):
    master, inst, pins = match.groups()
    actual, attributes = components[inst]
    if pins.strip() and not re.search(r'\+ (?:PLACED|FIXED|COVER)\b', attributes):
        raise ValueError(f'unplaced signal instance {inst}: {actual}')
    if master != actual and (pins.strip() or not master.startswith(('FILL','TAPCELL'))):
        raise ValueError(f'unexpected swap of {inst}: {master} -> {actual}')
    return f'{actual} {inst} ({pins});'
verilog = re.sub(r'^(\S+) (q_\d+_\d+) \(([^;\n]*)\);$', selected,
                 Path('probe.v').read_text(), flags=re.M)
Path('integration-route.v').write_text(verilog)
Path('frozen-placement.def').write_text(re.sub(r'^NETS \d+ ;.*?^END NETS\n', '', geometry, flags=re.M|re.S))
PYTHON
                 mv placement.rpt placement-build.rpt
             fi
             innovus -nowin -batch -files "$work/surround.tcl" > fixture.log 2>&1 || exit 2
             test -s placement.rpt && test -s fixture.def && test -s placed.gds || exit 2
             if [[ $job == access-* ]]; then test -s routed.gds && test -s routed.def && test -s connectivity.rpt; fi) || { tail -40 "$job/fixture.log"; exit 2; }
        done < "${2:-jobs}"
        ;;
    calibre)
        check() {
            python3 check_layout.py "$N7_ROOT" "$1" "$1/checks" "$2" --only "$3" --context-top "$2" || test $? = 1
        }
        check . "$(cat top)" single
        while read -r job; do
            check "$job/placed" MGEN_CONTEXT context
            if [[ $job == access-* ]]; then check "$job/routed" MGEN_CONTEXT context; fi
        done < "${2:-jobs}"
        ;;
    *) exit 2 ;;
esac
