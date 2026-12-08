"""Check FOLDCHAIN's seven recovered optimizer inputs against the original traces."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / 'tests/fixtures/three-row'
# Capture the model immediately before each real Z3 solve.
CAPTURE = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <z3.h>
Z3_lbool Z3_optimize_check(Z3_context ctx, Z3_optimize opt, unsigned n, Z3_ast const assumptions[]) {
    typedef Z3_lbool (*check_fn)(Z3_context, Z3_optimize, unsigned, Z3_ast const*);
    typedef const char *(*show_fn)(Z3_context, Z3_optimize);
    check_fn check = (check_fn)dlsym(RTLD_NEXT, "Z3_optimize_check");
    show_fn show = (show_fn)dlsym(RTLD_NEXT, "Z3_optimize_to_string");
    static unsigned index;
    char name[64];
    snprintf(name, sizeof(name), "model-%02u.smt2", index++);
    FILE *out = fopen(name, "w");
    if (!check || !show || !out || fputs(show(ctx, opt), out) < 0 || fclose(out)) abort();
    return check(ctx, opt, n, assumptions);
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('generator', nargs='?', type=Path, default=ROOT / 'bin/MGen')
    exe = parser.parse_args().generator.resolve(strict=True)
    expected = json.loads((FIXTURE / 'evidence/matched-models.json').read_text())
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        for name in ('input.cdl', 'cfg.json'):
            shutil.copyfile(FIXTURE / name, work / name)
        (work / 'capture.c').write_text(CAPTURE)
        hook = work / 'capture.so'
        subprocess.run(['cc', '-shared', '-fPIC', 'capture.c', '-ldl', '-o', hook], cwd=work, check=True)
        result = subprocess.run([exe, 'cfg.json', '0'], cwd=work, capture_output=True, text=True,
                                env={**os.environ, 'STDGEN_SEED': '1', 'LD_PRELOAD': str(hook)}, timeout=1800)
        if result.returncode:
            raise SystemExit(result.stderr or result.stdout)
        observed = sorted(work.glob('model-*.smt2'))
        if len(observed) != len(expected):
            raise SystemExit(f'expected {len(expected)} models, observed {len(observed)}')
        for file, reference in zip(observed, expected):
            digest = hashlib.sha256(file.read_bytes()).hexdigest()
            if digest != reference['native_and_rebuilt_sha256']:
                raise SystemExit(f"{reference['stage']} model mismatch: {digest}")
            print(reference['stage'], digest)


if __name__ == '__main__':
    main()
