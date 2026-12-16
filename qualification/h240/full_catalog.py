"""Run T7DRC, the H240 full neighbor qualification on a delivered GDS/LEF pair."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
from dataclasses import asdict
from datetime import datetime, timezone
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from catalog_settings import CatalogSettings

SRC = Path(__file__).resolve().parent
FLOW = SRC/'catalog_flow'


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def bind(root, kit):
    sys.path.insert(0, str(FLOW))
    load_module('run', FLOW/'run.py')
    lib = load_module('launch', FLOW/'launch.py')
    lib.HERE = lib.run.HERE = root
    lib.RAW = root/'raw'
    lib.ROOT = lib.run.ROOT = root/'fixtures'
    lib.run.KIT = kit
    lib.run.PLAN = lib.RAW/'design'
    lib.run.DUT = lib.RAW/'inputs'
    return lib


def prepare(lib, gds, lef):
    run = lib.run
    run.DUT.mkdir(parents=True)
    for name, source in [('single.gds', gds), ('single.lef', lef)]:
        shutil.copyfile(source, run.DUT/name)
    subprocess.run([sys.executable, SRC/'qualify_cell.py', run.KIT, run.DUT/'single.gds',
                    run.DUT/'single.lef', run.PLAN, '--all-neighbors', '--abutment-only'], check=True)
    with (run.PLAN/'neighbors.csv').open() as fp:
        masters = {r['master'] for r in csv.DictReader(fp)}
    if len(masters) != 1122 or (run.PLAN/'delivered.lef').read_bytes() != lef.read_bytes():
        raise ValueError('Unexpected H240 catalog or delivered LEF')
    lib.setup()


def measure_all(lib, workers):
    lib.MASTER = (lib.run.PLAN/'top').read_text().strip()
    analyze = load_module('catalog_measure', FLOW/'analyze.py')
    jobs = lib.jobs()
    if not jobs or len(set(jobs)) != len(jobs):
        raise ValueError('Expected unique qualification jobs')

    def process(base):
        tag = base.parent.name+'-'+base.name
        complete = lib.RAW/'measured'/tag/'three.json'
        if complete.is_file():
            selected = (base/'selected').read_text()
            meta = json.loads((complete.parent/'job.json').read_text())
            extra = json.loads(complete.read_text())
            if 'routed_physical' not in extra:
                raise ValueError(f'Inconsistent completed fixture {base}')
            if meta['path'] == selected and meta['placed_gate'] and meta['filled_gate'] and extra['routed_gate']:
                return
            # An interrupted replay may have switched selection. Never accept stale measurements.
            if meta['path'] != selected and meta['placed_gate']:
                raise ValueError(f'Inconsistent completed fixture {base}')
            # Both measurement stages have independent short-cuts keyed on
            # path. Retire their completion flags together before replay, so
            # a restart cannot combine a new job with an old routed report.
            complete.replace(complete.with_name('rejected-three.json'))
            job = complete.parent/'job.json'
            job.replace(job.with_name('rejected-job.json'))
        lib.process(base)
        analyze.analyze_job(base)
        print('MEASURED', tag, flush=True)

    with ThreadPoolExecutor(workers) as pool:
        list(pool.map(process, jobs))
    load_module('catalog_collect', FLOW/'collect.py').collect()
    controls = load_module('endcap_controls', FLOW/'endcaps.py')
    from summarize import read
    from measure import write
    with ThreadPoolExecutor(workers) as pool:
        rows = [row for batch in pool.map(controls.check, read(lib.HERE/'jobs.csv')) for row in batch]
    write(lib.HERE/'endcap-controls.csv',
          ['job','rule','box','unwired_count','persists_without_endcaps','removed_boundary_instances','control_report'], rows)
    print('T7DRC CATALOG COMPLETE', lib.HERE/'coverage-1122.csv', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('pdk', 'gds', 'lef', 'output'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--plan-only', action='store_true', help='prepare all fixtures without starting EDA')
    parser.add_argument('--resume', action='store_true', help='reuse this run and its completed measurements')
    args = parser.parse_args()
    os.umask(0o002)
    settings = CatalogSettings.load()
    kit = args.pdk.resolve(strict=True)
    out = args.output.resolve()
    inputs = {k: hashlib.sha256(getattr(args,k).read_bytes()).hexdigest() for k in ('gds','lef')}
    record = dict(inputs=inputs, pdk=str(kit), settings=asdict(settings))
    if args.resume:
        if not (out/'run.lock').is_file():
            raise ValueError('Expected an existing full-library output directory')
    else:
        out.mkdir(parents=True)
    with (out/'run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        result = out/'results'
        if result.exists():
            root = result.resolve(strict=True)
            previous = json.loads((root/'run.json').read_text())
            previous['settings']['fixture_workers'] = settings.fixture_workers
            if previous != record:
                raise ValueError('Input, PDK or configuration differs from the original run')
            lib = bind(root, kit)
            for name, digest in inputs.items():
                snapshot = lib.run.DUT/('single.'+name)
                if hashlib.sha256(snapshot.read_bytes()).hexdigest() != digest:
                    raise ValueError(f'Archived {name} differs from the input')
        else:
            root = Path(tempfile.mkdtemp(prefix='catalog-', dir=out))
            root.chmod(0o775)
            lib = bind(root, kit)
            prepare(lib, args.gds, args.lef)
            (root/'run.json').write_text(json.dumps(record, indent=2)+'\n')
            result.symlink_to(root.name, target_is_directory=True)
        print(f'T7DRC {len(lib.jobs())} fixtures, {settings.fixture_workers} workers; {result}', flush=True)
        if not args.plan_only:
            with (root/'executions.jsonl').open('a') as history:
                history.write(json.dumps(dict(start=datetime.now(timezone.utc).isoformat(),
                                              settings=asdict(settings)))+'\n')
            measure_all(lib, settings.fixture_workers)


if __name__ == '__main__':
    main()
