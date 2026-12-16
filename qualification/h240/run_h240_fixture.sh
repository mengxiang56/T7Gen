#!/usr/bin/env bash
# Run T7DRC on a workstation with the H240 kit, Calibre, Innovus, Pegasus and Python KLayout.
set -euo pipefail
src=$(cd -- "$(dirname -- "$0")" && pwd)
if [[ ${1:-} == --full-library ]]; then
    shift
    exec python3 "$src/full_catalog.py" "$@"
fi
if [[ ${1:-} == --integrate-library ]]; then
    echo "Replaying prepared integration fixtures. For a new full catalog use --full-library." >&2
    if (( $# < 4 )); then echo "Expected --integrate-library PDK_ROOT QUALIFIED_FIXTURES NEW_OUTPUT [--frozen JOB ...]" >&2; exit 2; fi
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
if [[ ${1:-} == --qualify ]]; then
    shift
    if (( $# < 4 )); then echo "Expected PDK_ROOT GDS LEF NEW_OUTPUT" >&2; exit 2; fi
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
echo "T7DRC Usage: $src/run_h240_fixture.sh --full-library PDK_ROOT GDS LEF OUTPUT [--plan-only|--resume]" >&2
echo "       $src/run_h240_fixture.sh --qualify PDK_ROOT GDS LEF NEW_OUTPUT [--neighbor NAME ...]" >&2
exit 2
