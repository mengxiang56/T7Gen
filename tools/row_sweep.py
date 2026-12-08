"""Generate H240 row counts in independent directories and inventory every GDS."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import copy
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time
import tempfile

import klayout.db as db


def fingerprint(path):
    data = bytearray(path.read_bytes())
    i = 0
    while i < len(data):
        size, tag = struct.unpack_from('>HH', data, i)
        if size < 4 or size % 2 or i + size > len(data):
            raise ValueError(f'invalid GDS record in {path}')
        if tag in (0x0102, 0x0502):
            data[i+4:i+size] = bytes(size-4)
        i += size
    return hashlib.sha256(data).hexdigest()


def multirow_manifest(path, name, rows, metal_cap):
    candidates = {}
    for line_no, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.split()
        if len(fields) != 6:
            raise ValueError(f'{path}:{line_no}: expected six candidate fields')
        sites, label, top, via, occupied, cross = fields
        sites, top, via, occupied, cross = map(int, (sites, top, via, occupied, cross))
        if (sites <= 0 or not 0 <= top <= metal_cap or via < 0 or
                not 0 <= occupied <= rows or cross < 0):
            raise ValueError(f'{path}:{line_no}: candidate statistics out of range')
        if Path(label).name != label:
            raise ValueError(f'{path}:{line_no}: invalid candidate ID {label}')
        suffix = '' if label == 'primary' else '.' + label
        filename = name + suffix + '.gds2'
        if filename in candidates:
            raise ValueError(f'{path}:{line_no}: duplicate candidate ID {label}')
        candidates[filename] = (sites, dict(highest_metal=top, via_count=via,
                                            occupied_rows=occupied, cross_row_signals=cross))
    return candidates


def fully_occupied(candidate, rows):
    if candidate.get('occupied_rows') is not None:
        return candidate['occupied_rows'] == rows
    return True if rows == 1 else None


def run_count(rows, config, args, root, name):
    directory = root / f'r{rows}'
    directory.mkdir()
    layouts = directory / 'gds'
    layouts.mkdir()
    config = copy.deepcopy(config)
    config['paths']['outputPath'] = './gds/'
    config['para'].update(NUM_ROWS=rows, H240_ROUTE_ALTERNATIVES=1, H240_KEEP_WIDTH_STEPS=1)
    config['para']['H240_SECONDS']=args.seconds
    if rows>1:
        if args.max_metal_layer is not None:
            config['para']['max_metal_layer']=args.max_metal_layer
    (directory / 'config.json').write_text(json.dumps(config, indent=2)+'\n')
    # Multirow MGen enforces the main and SAT clocks and an outer watchdog.
    # An additional main-only timeout here would kill the fallback.
    timeout = None if args.seconds == 0 or (rows > 1 and config['para'].get('H240_SAT_FALLBACK')) else args.seconds
    start = time.monotonic()
    with (directory / 'generation.log').open('w') as log:
        try:
            proc = subprocess.run([args.generator, 'config.json', str(args.index)], cwd=directory,
                                  env={**os.environ, 'STDGEN_SEED': str(args.seed)},
                                  stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
            status = 'finished' if proc.returncode == 0 else ('timeout' if proc.returncode == 124 else 'failed')
            rc = proc.returncode
        except subprocess.TimeoutExpired:
            status, rc = 'timeout', None
    result = dict(rows=rows, status=status, returncode=rc, seconds=round(time.monotonic()-start, 3),
                  candidates=[])
    stats = {}
    manifest = layouts / (name+'.candidates')
    if rows > 1 and manifest.exists():
        stats = multirow_manifest(manifest, name, rows, config['para'].get('max_metal_layer', 2))
    for gds in sorted(layouts.glob('*.gds2')):
        ly = db.Layout()
        ly.read(str(gds))
        top = ly.top_cell()
        if not top or top.name != name or abs(ly.dbu-.0005)>1e-12:
            raise ValueError(f'unexpected cell or grid in {gds}')
        bounds = top.bbox(ly.layer(108, 0))
        if bounds.empty() or bounds.height() != rows*480 or bounds.width()%114:
            raise ValueError(f'unexpected H240 footprint in {gds}')
        w, h = bounds.width()//2, bounds.height()//2
        details = {}
        if gds.name in stats:
            sites, details = stats[gds.name]
            if sites != bounds.width() // 114:
                raise ValueError(f'candidate width does not match {gds}')
        result['candidates'].append(dict(file=str(gds.relative_to(root)), primary=gds.name==name+'.gds2',
                                         width_nm=w, height_nm=h, area_nm2=w*h, geometry=fingerprint(gds),
                                         lvs='unverified', fully_occupied=fully_occupied(details, rows), **details))
    if status == 'finished' and not any(c['primary'] for c in result['candidates']):
        result['status'] = 'missing_primary'
    (directory / 'result.json').write_text(json.dumps(result, indent=2)+'\n')
    return result


def save_index(root,index):
    """Update each row and both evaluation indexes, retaining all aliases."""
    results=index['runs']
    def atomic(path,content):
        with tempfile.NamedTemporaryFile('w',dir=path.parent,delete=False) as temp:
            temp.write(content)
        Path(temp.name).replace(path)
    table=io.StringIO()
    writer=csv.writer(table,delimiter='\t',lineterminator='\n')
    writer.writerow(['rows','run','GDS','primary','width_nm','height_nm','area_nm2','geometry_sha256',
                     'LVS','evidence','occupied_rows','cross_row_signals','highest_metal','via_count'])
    selected = io.StringIO()
    picks = csv.writer(selected, delimiter='\t', lineterminator='\n')
    picks.writerow(['rows', 'criterion', 'width_nm', 'height_nm', 'GDS', 'evidence'])
    for row in results:
        for candidate in row['candidates']:
            candidate['fully_occupied'] = fully_occupied(candidate, row['rows'])
        for label, eligible in (
            ('generated', row['candidates']),
            ('LVS_correct', [c for c in row['candidates'] if c['lvs']=='correct'])):
            eligible=[c for c in eligible if c['fully_occupied']]
            if eligible:
                chosen=min(eligible, key=lambda c:(c['width_nm'], not c['primary'], c['file']))
                picks.writerow([row['rows'],label,chosen['width_nm'],chosen['height_nm'],
                                chosen['file'],chosen.get('evidence','')])
        atomic(root/f"r{row['rows']}"/'result.json',json.dumps(row,indent=2)+'\n')
        if not row['candidates']:
            writer.writerow([row['rows'],row['status']]+['']*12)
        for c in row['candidates']:
            writer.writerow([row['rows'],row['status'],c['file'],c['primary'],c['width_nm'],c['height_nm'],
                             c['area_nm2'],c['geometry'],c['lvs'],
                             c.get('evidence',''),*(c.get(k,'') for k in ('occupied_rows','cross_row_signals','highest_metal','via_count'))])
    atomic(root/'selection.tsv',selected.getvalue())
    atomic(root/'candidates.tsv',table.getvalue())
    atomic(root/'index.json',json.dumps(index,indent=2)+'\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('config', type=Path, help='configuration with paths relative to its directory')
    p.add_argument('index', type=int)
    p.add_argument('output', type=Path, help='new archive directory')
    p.add_argument('--generator', type=Path, default=Path(__file__).resolve().parents[1]/'bin/MGen')
    p.add_argument('--rows', default='1,2,3,4')
    p.add_argument('--seconds', type=int, default=3600, help='main search budget per row count, 0 for untimed multirow search')
    p.add_argument('--max-metal-layer',type=int,choices=range(2,6),help='multi-row internal metal ceiling (default M2)')
    p.add_argument('--seed', type=int, default=1)
    args = p.parse_args()
    counts = sorted(set(int(v) for v in args.rows.split(',')))
    if not counts or min(counts)<1 or args.index<0:
        p.error('positive row counts and nonnegative cell index required')
    if 1 in counts and not 1 <= args.seconds <= 3600:
        p.error('runs including one row require --seconds in 1..3600')
    if not 0 <= args.seconds <= 3600:
        p.error('multirow runs require --seconds in 0..3600')
    args.generator = args.generator.resolve(strict=True)
    config = json.loads(args.config.read_text())
    if config.get('technology', 'tsmc7-h240-p57-svt') != 'tsmc7-h240-p57-svt':
        p.error('expected an H240 technology configuration')
    base = args.config.resolve().parent
    for key in ('h240LefKit', 'h240FixedDevices', 'h240FixedCpo'):
        if config['paths'].get(key):
            config['paths'][key] = str((base / config['paths'][key]).resolve())
    source = (base / config['paths']['cdlPath']).resolve(strict=True)
    records = list(re.finditer(r'^[ \t]*\.subckt[ \t]+(\S+)[^\n]*\n.*?^[ \t]*\.ends\b[^\n]*',
                               source.read_text(), re.I|re.S|re.M))
    if args.index >= len(records):
        p.error('cell index outside source')
    record = records[args.index]
    name = record[1]
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    (root/'single.cdl').write_text(record[0]+'\n')
    # Use the supplied library and cell index for each row count.
    (root/'source.cdl').write_bytes(source.read_bytes())
    config['paths']['cdlPath'] = '../source.cdl'
    with ThreadPoolExecutor(max_workers=min(4,len(counts))) as pool:
        results = list(pool.map(lambda rows: run_count(rows,config,args,root,name),counts))
    index = dict(cell=name, cell_index=args.index, source=str(source),
                 source_sha256=hashlib.sha256((root/'source.cdl').read_bytes()).hexdigest(), generator_sha256=hashlib.sha256(args.generator.read_bytes()).hexdigest(),
                 seed=args.seed, seconds_per_count=args.seconds, runs=results)
    save_index(root,index)
    print(root/'candidates.tsv')
    return int(not any(r['candidates'] for r in results))


if __name__ == '__main__':
    raise SystemExit(main())
