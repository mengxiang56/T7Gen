"""Assemble qualified H240/P57 physical views into a private P&R library."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import shutil
import sys
import zipfile

import klayout.db as db

SRC = Path(__file__).resolve().parent
QUALIFICATION = SRC.parent / 'qualification' / 'h240'
LEF_RUNTIME = SRC.parent / 'runtime' / 'h240_lef'
RESULTS = SRC.parent / 'archive' / 'results'
sys.path.insert(0, str(QUALIFICATION))
sys.path.insert(0, str(LEF_RUNTIME))

from library_abutment import colored_site_phases, orientations, rail_and_track
from prepare_trial import LIB
from qualify_cell import MACRO, SUFFIX, describe

SELECTION = ('BUFFD6', 'BUFFD8', 'INVD8', 'INVD10', 'INVD12', 'ND2D4', 'ND2D6')


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def assemble(pdk, dest, repaired_release=None):
    kit = pdk / 'standard_cells' / LIB
    source_lef, = kit.glob('**/lef/*/lef/*svt.lef')
    source_gds, = kit.glob('**/gds/*/*.gds')
    text = source_lef.read_text()
    gds = db.Layout()
    gds.read(str(source_gds))
    macros = {m[1]: m for m in MACRO.finditer(text)}
    if len(macros) != 1122 or gds.dbu != .0005:
        raise ValueError('unexpected source release')
    nine = RESULTS/'tsmc7-qualification/nine-cells'
    with (nine/'inputs.csv').open() as f:
        signed = {r['cell']:r for r in csv.DictReader(f)}
    with (nine/'release.csv').open() as f:
        passed = {r['cell'] for r in csv.DictReader(f) if r['physical_release']=='可受控使用'}
    if passed != set(SELECTION)-{'BUFFD6'}:
        raise ValueError('qualification decisions differ from release selection')
    additions = {}
    if repaired_release is not None:
        with repaired_release.open() as f:
            decisions = list(csv.DictReader(f))
        for row in decisions:
            if row['physical_release'] != '可受控使用':
                continue
            short = row['cell']
            if short in additions or short in SELECTION:
                raise ValueError('duplicate qualified master '+short)
            additions[short] = row
    views = dest/'views'
    views.mkdir(exist_ok=True, parents=True)
    replacements = {}
    entries = []
    d6 = RESULTS/'tsmc7-qualification/BUFFD6/integrated-library'
    with zipfile.ZipFile(d6/'replay.zip') as replay:
        files=replay.namelist()
        replay_lef=replay.read(next(f for f in files if f.endswith('main/cell-library.lef'))).decode()
    for short in (*SELECTION, *additions):
        name = short + SUFFIX
        src = RESULTS/'tsmc7-m2-access/cells'/short
        leaf, lef = src/'single.gds', src/'fixture/generated-macro.lef'
        if short in additions:
            cert = additions[short]
            src = RESULTS/'tsmc7-qualification/backend-repair'/short/cert['candidate']
            leaf, lef = src/'single.gds', src/'generated-macro.lef'
            if json.loads((src/'result.json').read_text())['lvs'] != 'correct':
                raise ValueError('LVS was not verified for '+name)
        else:
            if not json.loads((src/'result.json').read_text())['passed']:
                raise ValueError('missing verified layout for '+name)
            cert = signed.get(short)
        if short!='BUFFD6' and (digest(leaf),digest(lef))!=(cert['gds_sha256'],cert['lef_sha256']):
            raise ValueError('qualification input hash differs for '+name)
        m, = MACRO.finditer(lef.read_text())
        if m[1]!=name or (short=='BUFFD6' and m[0] not in replay_lef):
            raise ValueError('delivered macro mismatch for '+name)
        ly=db.Layout()
        ly.read(str(leaf))
        top=ly.top_cell()
        old=gds.cell(name)
        if top.name!=name or not top.is_leaf() or old is None or not old.is_leaf() or ly.dbu!=gds.dbu:
            raise ValueError('unexpected cell hierarchy for '+name)
        old.clear()
        old.copy_tree(top)
        info=describe(m[2])
        rail,phase=rail_and_track(m[2])
        period,sites=colored_site_phases(m[2])
        if not sites: raise ValueError('no legal coloured track origin for '+name)
        replacements[name]=m[0]
        entries.append(dict(master=name,symmetry=info['sym'],orientations=orientations(info['sym']),
                            x_period_sites=period,allowed_N_x_sites=sorted(sites),
                            bottom_rail_N=rail,allowed_N_x_parities=sorted(phase),width_sites=info['w'],height_rows=info['h'],
                            leaf_gds_sha256=digest(leaf),macro_lef_sha256=digest(lef)))
        if short in additions:
            entries[-1]['qualification_candidate'] = cert['candidate']
        shutil.copyfile(leaf,views/(short+'.gds'))
        shutil.copyfile(lef,views/(short+'.lef'))
    (views/'cell-library.lef').write_text(MACRO.sub(lambda m:replacements.get(m[1],m[0]),text))
    options=db.SaveLayoutOptions()
    options.gds2_write_timestamps=False
    gds.write(str(views/'leaves.gds'),options)
    settings=dict(library=LIB,master_count=len(macros),source_lef_sha256=digest(source_lef),source_gds_sha256=digest(source_gds),
                  merged_lef_sha256=digest(views/'cell-library.lef'),merged_gds_sha256=digest(views/'leaves.gds'),cells=entries,
                  dm0=True,use_pr_boundary=True,tap_guard_sites=2)
    (dest/'manifest.json').write_text(json.dumps(settings,indent=2)+'\n')
    policy=dest/'policy'
    policy.mkdir(exist_ok=True)
    for file in ['library_placement_checks.py','library_integration.tcl','configure_fixture_fill.py','surround.py','fixture_drc_input.py']:
        shutil.copyfile(QUALIFICATION/file,policy/file)
    shutil.copyfile(LEF_RUNTIME/'prepare_trial.py',policy/'prepare_trial.py')
    for name in ('innovus.tcl','README.md'):
        shutil.copyfile(SRC/'controlled_library'/name,dest/name)
    for name in ('placement.py','fill.py'):
        shutil.copyfile(SRC/'controlled_library'/name,policy/name)
    if additions:
        instructions = dest/'README.md'
        added_names={short+SUFFIX for short in additions}
        names='、'.join(e['master'].removesuffix(SUFFIX)+'（'+', '.join(e['orientations'])+'）'
                       for e in entries if e['master'] in added_names)
        instructions.write_text(f'# H240/P57 SVT 受控物理集成库（{len(entries)} 颗生成单元）\n\n'
                                f'本版新增单元及通过验证的朝向为 {names}。请同时遵循清单中的站点相位和下文的 tap、filler 与 DM0 约束。'
                                'release.csv 记录本轮三颗候选的验证决定与交付散列。'
                                '下文七颗联合实测对应基础版，本版合并视图的联合实测见 smoke/。\n\n'
                                +instructions.read_text().replace('# H240/P57 SVT 受控物理集成库','## 基础版与使用方法',1))
        shutil.copyfile(repaired_release,dest/'release.csv')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pdk',type=Path)
    parser.add_argument('destination',type=Path)
    parser.add_argument('--repaired-release',type=Path,help='final release decisions for the repaired GDS/LEF candidates')
    args=parser.parse_args()
    assemble(args.pdk,args.destination,args.repaired_release)
