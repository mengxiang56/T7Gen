"""Check allowed LEF orientations and actual tap sides in a final H240 DEF."""
import json
import sys
from pathlib import Path

if not Path(__file__).with_name('library_placement_checks.py').is_file():
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'qualification' / 'h240'))

from library_placement_checks import TapFlanks
from surround import read_def



def main():
    base=Path(__file__).resolve().parents[1]
    instances,_=read_def(Path(sys.argv[1]))
    placed={i:(k,x,y,o) for i,k,x,y,o in instances}
    rules={c['master']:c for c in json.loads((base/'manifest.json').read_text())['cells']}
    errors=[]
    for instance,(master,x,y,orient) in placed.items():
        if master not in rules: continue
        rule=rules[master]
        phase=x//114 if orient not in ('FN','S') else -(x//114+rule['width_sites'])
        allowed=rule.get('allowed_N_x_sites',rule['allowed_N_x_parities'])
        if (orient not in rule['orientations'] or x%114 or
                phase%rule.get('x_period_sites',2) not in allowed):
            errors.append(dict(instance=instance,master=master,orientation=orient,x_dbu=x))
    geo=TapFlanks(base/'views/leaves.gds')
    # Filler-only findings can occur in several of the per-master checks.
    for master in sorted(set(rules) & {v[0] for v in placed.values()}):
        errors.extend(geo.conflicts(placed,master))
    for issue in sorted({json.dumps(z,sort_keys=True) for z in errors}):
        print(issue)
    raise SystemExit(int(bool(errors)))


if __name__ == '__main__':
    main()
