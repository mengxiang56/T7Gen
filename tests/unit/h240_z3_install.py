"""Run after a Release build using the project's Z3. All installs are temporary."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOLVER = ROOT / 'libs/libz3.so.4.13'
LIB = Path('lib/t7gen') / SOLVER.name


def sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.digest()


def check(build, work):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('LD_', 'T7GEN_', 'STDGEN_', 'MGEN_', 'DESTDIR'))}

    def install(prefix, component=None, reject=None):
        cmd = ['cmake', '--install', build, '--prefix', prefix]
        if component:
            cmd.extend(['--component', component])
        result = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=90)
        if reject:
            assert result.returncode and reject in result.stderr, result
        else:
            assert result.returncode == 0, result.stderr

    def smoke(prefix, library, search=None):
        variables = dict(env, T7GEN_SEED='1')
        if search:
            variables['LD_LIBRARY_PATH'] = str(search)
        binary = prefix/'bin/T7Gen'
        for alias in ('MGen', 'StdGen', 'stdgen-rebuilt'):
            assert (binary.parent/alias).samefile(binary)
        assert (binary.parent/'h240_lef/prepare_routed_fixture.py').is_file()
        deps = subprocess.check_output(['ldd', binary], text=True, env=variables)
        line, = [line for line in deps.splitlines() if SOLVER.name in line]
        resolved = line.split('=>', 1)[1].rsplit(' (', 1)[0].strip()
        assert Path(resolved).samefile(library), deps
        with tempfile.TemporaryDirectory(dir=work) as d:
            for name in ('nand2.json', 'nand2.cdl'):
                shutil.copyfile(ROOT/'tests/fixtures/h240_nand2'/name, Path(d)/name)
            subprocess.run([binary, 'nand2.json', '0'], cwd=d, env=variables, check=True,
                           stdout=subprocess.DEVNULL, timeout=180)
            assert (Path(d)/'T7GEN_NAND2.gds2').stat().st_size > 0

    original = sha256(SOLVER)
    shared = work/'experiment A'
    install(shared)
    install(shared)
    assert (shared/LIB).is_symlink() and (shared/LIB).samefile(SOLVER)
    install(shared, 'BundledSolver', reject='fresh Runtime prefix')
    other = work/'moved'
    shared.rename(other)
    smoke(other, SOLVER)

    bare = work/'runtime'
    install(bare, 'Runtime')
    assert not list(bare.rglob('libz3*'))
    external = work/'external'
    external.mkdir()
    (external/SOLVER.name).symlink_to(SOLVER)
    smoke(bare, SOLVER, external)

    install(bare, 'BundledSolver')
    bundled = bare/LIB
    assert not bundled.is_symlink() and not bundled.samefile(SOLVER)
    assert sha256(bundled) == original
    smoke(bare, bundled)
    install(bare)
    assert bundled.is_symlink() and bundled.samefile(SOLVER)

    conflict = work/'conflict'
    (conflict/LIB).parent.mkdir(parents=True)
    (conflict/LIB).write_bytes(b'unrelated')
    install(conflict, reject='Refusing to replace')
    assert (conflict/LIB).read_bytes() == b'unrelated'
    assert sha256(SOLVER) == original


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    with tempfile.TemporaryDirectory() as temp:
        check(parser.parse_args().build.resolve(), Path(temp))
    print('PASS shared Z3, Runtime with external Z3, explicit bundle, migration and conflicts')
