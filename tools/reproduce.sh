#!/usr/bin/env bash
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
repo=$(dirname -- "$here")
if (( $# > 1 )); then
    echo 'usage: reproduce.sh [NEW_OUTPUT_DIRECTORY]' >&2
    exit 2
fi
if (( $# == 1 )); then
    mkdir -- "$1"
    work=$(cd -- "$1" && pwd)
else
    work=$(mktemp -d "${TMPDIR:-/tmp}/stdgen-nand2-XXXXXXXX")
fi
echo "Working directory: $work"
cmake -S "$repo" -B "$work/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --parallel 4
for variant in original rebuilt; do
    mkdir "$work/$variant"
    cp "$repo"/reverse/examples/nand2/{cfg.json,nand.cdl} "$work/$variant/"
done
(cd "$work/original" && LD_LIBRARY_PATH="$repo/libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$repo/StdGen" cfg.json 0 debug > run.log 2>&1)
(cd "$work/rebuilt" && STDGEN_SEED=1 "$work/build/MGen" cfg.json 0 debug > run.log)
python3 "$here/compare.py" "$work/original" "$work/rebuilt" "$work/comparison-fresh.md"
python3 "$here/compare.py" --require-exact "$repo/tests/fixtures/original" "$work/rebuilt" "$work/comparison-reference.md"
echo "Fresh original vs rebuilt: $work/comparison-fresh.md"
echo "Saved reference vs rebuilt: $work/comparison-reference.md"
