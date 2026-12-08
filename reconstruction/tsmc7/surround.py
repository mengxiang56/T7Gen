"""Read H240 DEF placement and expose its orientations."""
import re
import klayout.db as db

ORIENT = {'N':db.Trans.R0, 'FS':db.Trans.M0, 'FN':db.Trans.M90, 'S':db.Trans.R180}


def read_def(path, allow_unplaced_probes=False):
    text = path.read_text()
    if not re.search(r'UNITS DISTANCE MICRONS 2000\s*;', text):
        raise ValueError('expected 2000 DEF units per micron')
    count, body = re.search(r'^COMPONENTS (\d+) ;(.*?)^END COMPONENTS',text,re.S|re.M).groups()
    die = re.search(r'DIEAREA \( 0 0 \) \( (\d+) (\d+) \)',text)
    insts = []
    unplaced = 0
    for stmt in body.split(';'):
        if not stmt.strip():
            continue
        name,master = re.match(r'\s*- (\S+) (\S+)',stmt).groups()
        xy = re.search(r'\+ (?:PLACED|FIXED|COVER) \( (-?\d+) (-?\d+) \) (\w+)',stmt)
        if not xy and allow_unplaced_probes and re.fullmatch(r'\s*- q_\d+_\d+ \S+\s*(?:\+ UNPLACED\s*)?',stmt):
            unplaced+=1
            continue
        if not xy or re.search(r'\+ MASKSHIFT\s+\d*[1-9]',stmt):
            raise ValueError('unsupported placement: '+stmt)
        insts.append((name,master,int(xy[1]),int(xy[2]),xy[3]))
    if len(insts)+unplaced!=int(count):
        raise ValueError('incomplete component list')
    return insts,db.Box(0,0,int(die[1]),int(die[2]))
