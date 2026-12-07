#!/usr/bin/env bash
# Run on a workstation with the H240 kit, Calibre, Innovus, Pegasus and Python KLayout.
set -euo pipefail
if [[ ${1:-} == --full-library ]]; then
    shift
    exec python3 "$(dirname "$0")/full_catalog.py" "$@"
fi
if [[ ${1:-} == --integrate-library ]]; then
    echo "Replaying prepared integration fixtures. For a new full catalog use --full-library." >&2
    if (( $# < 4 )); then echo "Expected --integrate-library PDK_ROOT QUALIFIED_FIXTURES NEW_OUTPUT [--frozen JOB ...]" >&2; exit 2; fi
    src=$(cd "$(dirname "$0")" && pwd)
    export N7_ROOT=$(realpath "$2")
    original=$(realpath "$3")
    work=$(realpath -m "$4")
    shift 4
    mkdir "$work"
    groups=(main)
    if [[ -s "$original/tap-fixtures/jobs" ]]; then groups+=(taps); fi
    verdict=0
    for group in "${groups[@]}"; do
        input=$original
        options=()
        if [[ $group == taps ]]; then input="$original/tap-fixtures"; else options=("$@"); fi
        python3 "$src/route_neighbor_library.py" "$input" "$work/$group" "${options[@]}"
        rc=0
        (cd "$work/$group" && bash "$src/check_routed_library.sh") || rc=$?
        # A verdict requires a completed per-job report for the whole group.
        while read -r job; do test -s "$work/$group/$job/library-integration.json" || exit 2; done < "$work/$group/jobs"
        case "$rc" in
            0) ;;
            1) verdict=1 ;;
            3) if (( verdict == 0 )); then verdict=3; fi ;;
            *) exit "$rc" ;;
        esac
    done
    exit "$verdict"
fi
legacy=0
if [[ ${1:-} == --legacy-array ]]; then
    legacy=1
    shift
fi
if [[ ${1:-} == --qualify || ( $legacy == 0 && ${3:-} == *.lef ) ]]; then
    if [[ ${1:-} == --qualify ]]; then shift; fi
    if (( $# < 4 )); then echo "Expected PDK_ROOT GDS LEF NEW_OUTPUT" >&2; exit 2; fi
    src=$(cd "$(dirname "$0")" && pwd)
    export N7_ROOT=$(realpath "$1")
    work=$(realpath -m "$4")
    python3 "$src/qualify_cell.py" "$@"
    cd "$work"
    bash qualification_eda.sh innovus
    python3 "$src/qualification_report.py" flatten .
    bash qualification_eda.sh calibre
    python3 "$src/qualification_report.py" report .
    if [[ " $* " == *" --all-neighbors "* && " $* " != *" --placement-case "* && " $* " != *" --explicit-only "* ]]; then
        variants=(TAPCELLL1R1BWP240H8P57PDSVT TAPCELLL2R1BWP240H8P57PDSVT)
        python3 "$src/observed_taps.py" "$work" "$work/inserted-taps" "${variants[@]}"
        extra=()
        if [[ -s inserted-taps/coverage.csv ]]; then extra+=(--extra inserted-taps inserted-taps); fi
        python3 "$src/tap_flanks.py" "$work" "$N7_ROOT" "$work/tap-fixtures"
        if [[ -s tap-fixtures/jobs ]]; then
            (cd tap-fixtures
             bash qualification_eda.sh innovus
             python3 "$src/qualification_report.py" flatten .
             bash qualification_eda.sh calibre)
            python3 "$src/observed_taps.py" "$work/tap-fixtures" "$work/two-flanks" "${variants[0]}"
            if [[ -s two-flanks/coverage.csv ]]; then extra+=(--extra two-flanks two-flanks); fi
        fi
        python3 "$src/library_coverage.py" . . "${extra[@]}"
    fi
    cat summary.json
    python3 "$src/qualification_report.py" verdict .
    exit $?
fi
if (( $# < 4 || (legacy && $# != 4) )); then
    echo "Usage: $0 PDK_ROOT LIBRARY.spi CELL_NAME NEW_OUTPUT_DIRECTORY" >&2
    echo "       $0 --legacy-array PDK_ROOT LIBRARY.spi CELL_NAME NEW_OUTPUT_DIRECTORY" >&2
    echo "       $0 --qualify PDK_ROOT DELIVERED.gds DELIVERED.lef NEW_OUTPUT [--neighbor NAME ...]" >&2
    exit 2
fi
src=$(cd "$(dirname "$0")" && pwd)
export N7_ROOT=$(realpath "$1")
library=$(realpath "$2")
cell=$3
mkdir "$4"
cd "$4"
work=$PWD
python3 - "$library" "$cell" "$legacy" <<'PY'
import json, re, sys
from pathlib import Path
text = Path(sys.argv[1]).read_text()
pattern = r'^\.subckt[ \t]+' + re.escape(sys.argv[2]) + r'(?=[ \t])[^\n]*\n.*?^\.ends\b[^\n]*'
matches = re.findall(pattern, text, re.I | re.M | re.S)
if len(matches) != 1:
    raise ValueError('expected one source subcircuit')
Path('single.cdl').write_text(matches[0]+'\n')
config = {'technology':'tsmc7-h240-p57-svt', 'paths':{'cdlPath':'single.cdl', 'outputPath':'./n7/'},
          'para':{'NUM_ROWS':1, 'CPP':57, 'LG':8, 'H240_ROUTE_ALTERNATIVES':1, 'H240_LIBRARY_NEIGHBORS':1-int(sys.argv[3])}}
Path('n7.json').write_text(json.dumps(config, indent=2)+'\n')
PY
mkdir n7
producer="$src/../bin/MGen"
if (( legacy )) && [[ -x "$src/../bin/MGen-before-library-neighbors" ]]; then
    producer="$src/../bin/MGen-before-library-neighbors"
fi
STDGEN_SEED=${STDGEN_SEED:-1} timeout -k 2s 1800s "$producer" n7.json 0 > n7.log
if (( ! legacy )); then
    shift 4
    gds="$work/n7/$cell.gds2"
    python3 "$src/prepare_routed_fixture.py" "$N7_ROOT" "$gds" abstract --abstract-only
    exec bash "$src/run_h240_fixture.sh" --qualify "$N7_ROOT" "$gds" "$work/abstract/generated-macro.lef" "$work/qualification" "$@"
fi
# Test a GDS and its corresponding LEF as a pair. Preserve every attempted
# pair and promote only a complete LVS, connectivity and filled DRC pass.
drc() {
    python3 "$src/check_layout.py" "$@" || test "$?" = 1
}
verify_pair() (
    local gds=$1 spacing=$2 attempt=$3
    mkdir "$attempt"
    cd "$attempt"
    cp "$gds" single.gds
    cp "$work/single.cdl" single.cdl
    if python3 "$src/check_layout.py" "$N7_ROOT" . reports "$cell" --only lvs; then :
    else
        status=$?
        [[ $status == 1 ]] || exit "$status"
        printf '%s\n' '{"passed":false,"stage":"lvs"}' > rejected.json
        return
    fi
    drc "$N7_ROOT" . reports "$cell" --only single
    python3 "$src/prepare_routed_fixture.py" "$N7_ROOT" single.gds fixture --m2-spacing "$spacing"
    python3 "$src/catalog_settings.py" fixture/route_fixture.tcl
    export MGEN_FIXTURE=1
    export MGEN_SITES
    MGEN_SITES=$(cat fixture/sites)
    (cd fixture && innovus -nowin -batch -files "$src/surround.tcl" > fixture.log 2>&1)
    if python3 "$src/check_fixture_result.py" . --routing-only > routing-result.json; then :
    else
        status=$?
        [[ $status == 1 ]] || exit "$status"
        cp routing-result.json rejected.json
        return
    fi
    local prep="$src/fixture_drc_input.py"
    python3 "$prep" fixture/leaves.gds placed/context.gds --placement fixture/fixture.def
    python3 "$prep" fixture/routed.gds routed/context.gds
    for stage in placed routed; do
        drc "$N7_ROOT" "$stage" "$stage-reports" MGEN_CONTEXT --only context --context-top MGEN_CONTEXT
    done
    (cd routed && python3 "$src/configure_fixture_fill.py" "$N7_ROOT/rules/techfiles/Dummy_BEOL_Pegasus_7nm_001.13a" --routed-def ../fixture/routed.def && python3 "$src/catalog_settings.py" --run-fill > fill.log 2>&1)
    python3 "$prep" routed/context.gds filled/context.gds --fill routed/BEOL.gds
    drc "$N7_ROOT" filled filled-reports MGEN_CONTEXT --only context --context-top MGEN_CONTEXT
)
mkdir attempts
primary="$work/n7/$cell.gds2"
list="$work/n7/$cell.candidates"
test -s "$list"
# Exhaust all access shapes and LEF profiles at a width before widening.
spacings=("${MGEN_M2_OBS_SPACING:-default}")
if [[ -z "${MGEN_M2_OBS_SPACING:-}" ]]; then spacings+=(exact ends); fi
declare -A seen=()
# Stable sorting preserves the access ranking inside each width and M2 count.
while read -r sites pins jumps; do
    gds=$primary
    if [[ $pins != primary ]]; then gds="$work/n7/$cell.$pins.gds2"; fi
    hash=$(sha256sum "$gds")
    hash=${hash%% *}
    for spacing in "${spacings[@]}"; do
        if [[ $spacing != default && $jumps == 0 && -z "${MGEN_M2_OBS_SPACING:-}" ]]; then continue; fi
        key="$spacing/$hash"
        if [[ -n "${seen[$key]:-}" ]]; then continue; fi
        seen[$key]=1
        attempt="attempts/$pins-$spacing"
        verify_pair "$gds" "$spacing" "$attempt" </dev/null
        if [[ -s "$attempt/rejected.json" ]]; then continue; fi
        if python3 "$src/check_fixture_result.py" "$attempt" > "$attempt/result.json"; then
            for item in single.gds fixture placed routed filled reports placed-reports routed-reports filled-reports result.json; do
                ln -s "$attempt/$item" "$item"
            done
            printf '%s\n' "$attempt" > accepted-profile
            echo "Accepted $attempt. GDS, generated LEF and reports in $work"
            exit 0
        else
            status=$?
            if [[ $status != 1 ]]; then exit "$status"; fi
        fi
    done
done < <(LC_ALL=C sort -s -n -k1,1 -k3,3 "$list")
echo "No candidate passed physical verification. Reports in $work/attempts" >&2
exit 1
