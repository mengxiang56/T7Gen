#!/usr/bin/env bash
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
exec "$repo/qualification/h240/run_h240_fixture.sh" "$@"
