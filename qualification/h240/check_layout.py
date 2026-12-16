"""Run Calibre LVS or context DRC with the N7 deck."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

STACK = "1P9M_1X1Xa1Ya4Y1R"
DECK_ROOT = Path("pdk/iPDK_CLN7_v1.2_2p2a_20200331/Calibre/online")


def change(text, old, new):
    if text.count(old) != 1:
        raise ValueError("Unexpected deck version for " + repr(old))
    return text.replace(old, new)


def lvs_input_hashes(inputs):
    return {name+'_sha256': hashlib.sha256((inputs/name).read_bytes()).hexdigest()
            for name in ('single.gds', 'single.cdl')}


def check(pdk, inputs, output, check_name, top, port_model="physical"):
    if check_name not in ('lvs', 'context'):
        raise ValueError(f'unsupported Calibre check: {check_name}')
    lvs = check_name == "lvs"
    if lvs and port_model not in ('physical', 'physical-no-joins', 'body', 'library-supplies'):
        raise ValueError(f'unsupported LVS port model: {port_model}')
    kind = "lvs" if lvs else "drc"
    source = pdk / DECK_ROOT / (kind + "_online") / STACK
    deck = source / ("calibre." + kind)
    dest = output / check_name
    dest.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        for f in source.iterdir():
            if f != deck:
                (work/f.name).symlink_to(f)
        text = deck.read_bytes()
        if lvs:
            # This H240 library labels its well ports separately from VDD/VSS.
            text = change(text, b"//#define WELL_TEXT ", b"#define WELL_TEXT ")
            if port_model == "physical-no-joins":
                text=change(text,b"\nVIRTUAL CONNECT COLON YES\n",b"\nVIRTUAL CONNECT COLON NO\n")
            elif port_model != "physical":
                # A library macro can expose separate physical PORTs for one
                # bulk/supply pin. Restrict name joining to these pins only.
                names = 'VPP VBB' if port_model == 'body' else 'VPP VBB VDD VSS'
                directive=b'\nVIRTUAL CONNECT COLON YES\n'
                text=change(text,directive,('\nVIRTUAL CONNECT COLON NO\nVIRTUAL CONNECT NAME '+names+'\nVIRTUAL CONNECT REPORT YES\n').encode())
            text = change(text, b'LAYOUT PRIMARY "lvs_top"', b'LAYOUT PRIMARY "'+top.encode()+b'"')
            text = change(text, b'SOURCE PRIMARY "lvs_top"', b'SOURCE PRIMARY "'+top.encode()+b'"')
            (work/'lvs_top.cdl').symlink_to(inputs/'single.cdl')
            (work/'lvs_top.gds').symlink_to(inputs/'single.gds')
            args = ['calibre','-lvs','-hier','-spice','extracted.spi','run.svrf']
        else:
            for opt in (b'FULL_CHIP ', b'WITH_SEALRING '):
                text = change(text, b'\n#DEFINE '+opt, b'\n//#DEFINE '+opt)
            text = change(text, b'LAYOUT PRIMARY "TOPCELLNAME"', b'LAYOUT PRIMARY "'+top.encode()+b'"')
            (work/'GDSFILENAME').symlink_to(inputs/(check_name+'.gds'))
            args = ['calibre','-drc','-hier','run.svrf']
        (work/'run.svrf').write_bytes(text)
        with (dest/'run.log').open('wb') as log:
            rc = subprocess.run(args,cwd=work,stdout=log,stderr=subprocess.STDOUT).returncode
        for name in ['lvs.rep','extracted.spi','calibre_drc.sum','calibre_drc.db','DRC.rep','DRC_RES.db']:
            if (work/name).is_file():
                shutil.copyfile(work/name,dest/name)
        record = dict(top=top,returncode=rc,deck=str(DECK_ROOT / (kind+'_online') / STACK / deck.name),
                      original_sha256=hashlib.sha256(deck.read_bytes()).hexdigest(),
                      configured_sha256=hashlib.sha256(text).hexdigest(),command=args)
        if lvs:
            record['port_model']=port_model
            record.update(lvs_input_hashes(inputs))
            report=dest/'lvs.rep'
            pattern=r'^\s*(CORRECT|INCORRECT)\s+'+re.escape(top)+r'\s+'+re.escape(top)+r'\s*$'
            match=re.search(pattern,report.read_text(),re.M) if report.is_file() else None
            status=match[1].lower() if match else 'incomplete'
        else:
            report=dest/'DRC.rep'
            match=re.search(r'TOTAL DRC Results Generated:\s+(\d+)\s+\((\d+)\)',report.read_text()) if report.is_file() else None
            status='incomplete' if not match else ('markers' if int(match[1]) else 'clean')
            if match:
                record.update(results=int(match[1]),expanded_results=int(match[2]))
        if rc and status not in ('markers','incorrect'):
            status='incomplete'
        record['status']=status
        (dest/'invocation.json').write_text(json.dumps(record,indent=2)+'\n')
        print(check_name,status)
        return 2 if status=='incomplete' else int(status in ('incorrect','markers'))


if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for arg in ['pdk','inputs','output']:
        p.add_argument(arg,type=Path)
    p.add_argument('top')
    p.add_argument('--only', choices=['lvs','context'], required=True)
    p.add_argument('--context-top',default='T7GEN_CONTEXT')
    p.add_argument('--lvs-port-model', choices=['physical','physical-no-joins','body','library-supplies'],default='physical',
                   help='explicit isolated-macro port assumption; physical disables named joins')
    a=p.parse_args()
    if a.lvs_port_model!='physical' and a.only!='lvs':
        p.error('named supply ports apply only to isolated LVS')
    top = a.context_top if a.only == 'context' else a.top
    raise SystemExit(check(a.pdk.resolve(), a.inputs.resolve(), a.output.resolve(), a.only, top, a.lvs_port_model))
