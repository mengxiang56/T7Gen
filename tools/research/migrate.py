"""Replay the local Dec 2026 evidence migration from the original archive root."""
import argparse
import csv
from pathlib import Path
from ingest import import_runs, read_run
from ledger import connect, default_home, get, save_run


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("base", type=Path)
    p.add_argument("--workers", type=int, default=6)
    args = p.parse_args()
    base = args.base.resolve()
    home = default_home()
    db = connect(home)
    items = []
    for path in sorted(base.rglob("status.json")):
        d = path.parent
        name = d.relative_to(base)
        group = name.parts[0]
        exp = "H-" + ("seam" if group.startswith("seam-regression-") else group)
        if get(db,exp):
            items.append((exp, str(name), d))
    print("runs", len(items), flush=True)
    for i in range(0,len(items),200):
        print(i, import_runs(db,home,items[i:i+200],args.workers), flush=True)
    with (base/"parallel-review/checks.csv").open() as f:
        for row in csv.DictReader(f):
            d = base/"parallel-review"/row["name"]
            info, near = read_run((home,d,int(row["rows"]),int(row["highest_signal_metal"])))
            if info["cdl"] != row["cdl_sha256"] or Path(info["files"]["gds"]).stem != row["sha256"]:
                raise ValueError(d)
            print(save_run(db,"H-parallel-review",str(d.relative_to(base)),info,near),info["result"])


if __name__ == "__main__":
    main()
