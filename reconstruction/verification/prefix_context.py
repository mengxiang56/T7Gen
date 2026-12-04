"""Repeat the same target record with different preceding and trailing subcircuits."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re

from matrix import Case, measure


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rebuilt", type=Path)
    parser.add_argument("cdl", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    source = args.cdl.read_text()
    blocks = re.findall(r"^[ \t]*\.subckt\s+[^\n]+\n[\s\S]*?^[ \t]*\.ends[^\n]*",
                        source, re.MULTILINE | re.IGNORECASE)
    names = [block.split()[1] for block in blocks]
    inverter = names.index("INVx1_ASAP7_6t_L")
    cfg = json.loads((repo / "reconstruction/results/three-row/cfg.json").read_text())
    cfg["para"]["NUM_ROWS"] = 1
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    jobs = []
    for name in ("AND2x2_ASAP7_6t_L", "OA21x2_ASAP7_6t_L"):
        index = names.index(name)
        prefix, suffix = list(range(index)), list(range(index+1, len(blocks)))
        contexts = [
            ("full", prefix, suffix), ("prefix-only", prefix, []),
            ("solo", [], []), ("solo-plus-suffix", [], suffix),
            ("last-one", prefix[-1:], []), ("last-two", prefix[-2:], []),
            ("last-eight", prefix[-8:], []), ("first-one", [0], []),
            ("two-different", [0, index-1], []), ("inverter", [inverter], []),
            ("three-inverters", [inverter]*3, []), ("three-identical-previous", [index-1]*3, []),
        ]
        for label, lead, trail in contexts:
            cdl = source if label == "full" else "\n\n".join(blocks[j] for j in [*lead, index, *trail]) + "\n"
            jobs.append((Case(label, name, cdl, index=len(lead)), index, lead, len(trail)))

    def pair(job):
        case, index, lead, trailing = job
        folder = root / f"{index}-{case.title}"
        record = {"index": index, "cell": case.cell, "context": case.title,
                  "preceding_indices": lead, "trailing_count": trailing,
                  "target_record_sha256": hashlib.sha256(blocks[index].encode()).hexdigest()}
        for key, binary in (("original", repo/"StdGen"), ("rebuilt", args.rebuilt.resolve())):
            result, _ = measure(folder/key, case, binary, cfg, key == "original", 120)
            record[key] = {k: result[k] for k in ("exit", "width", "circuit", "error")}
        return record

    with ThreadPoolExecutor(args.jobs) as pool:
        records = list(pool.map(pair, jobs))
    (root/"results.json").write_text(json.dumps(records, indent=2) + "\n")
    differences = [r for r in records if r["original"]["width"] != r["rebuilt"]["width"]]
    print(f"{len(records)} contexts, {len(differences)} width differences")
    for r in differences:
        print(r["cell"], r["context"], r["original"]["width"], r["rebuilt"]["width"])
    if differences or any(r[key]["exit"] != 0 or r[key]["circuit"] is not True
                          for r in records for key in ("original", "rebuilt")):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
