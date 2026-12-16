#!/usr/bin/env bash
# Run inside a fresh route_neighbor_library.py output folder on an EDA host.
# N7_ROOT names the kit. Python requires klayout.db for stream preparation.
set -euo pipefail
tools=$(cd -- "$(dirname -- "$0")" && pwd)
context_top=$(python3 "$tools/fixture_names.py")
jobs_file=${1:-jobs}
bash qualification_eda.sh innovus "$jobs_file"
verdict=0
deck="$N7_ROOT/pdk/iPDK_CLN7_v1.2_2p2a_20200331/Calibre/online/drc_online/1P9M_1X1Xa1Ya4Y1R/calibre.drc"
while read -r job; do
    test -s "$job/routed.def" && test -s "$job/connectivity.rpt"
    for stage in placed routed; do
        out="$job/$stage"
        python3 "$tools/fixture_drc_input.py" "$job/$stage.gds" "$out/context.gds" --top "$context_top"
        rc=0
        python3 check_layout.py "$N7_ROOT" "$out" "$out/checks" "$context_top" \
            --only context --context-top "$context_top" || rc=$?
        if (( rc > 1 )); then exit "$rc"; fi
        test -s "$out/checks/context/DRC.rep"
        test -s "$out/checks/context/DRC_RES.db"
    done
    rc=0
    python3 "$tools/fill_neighbor_context.py" "$N7_ROOT" "$job" "$job/filled" || rc=$?
    if (( rc > 1 )); then exit "$rc"; fi
    rc=0
    python3 "$tools/library_integration_result.py" "$job" "$job/filled" "$job/filled/pegasus" \
        leaves.gds top "$deck" "$job/library-integration.json" || rc=$?
    # Only completed reports may contribute a physical failure or partial coverage.
    test -s "$job/library-integration.json" || exit 2
    case "$rc" in
        0) ;;
        1) verdict=1 ;;
        3) if (( verdict == 0 )); then verdict=3; fi ;;
        *) exit "$rc" ;;
    esac
done < "$jobs_file"
exit "$verdict"
