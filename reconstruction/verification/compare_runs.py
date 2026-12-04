"""Compare two matrix runs against the same saved original GDS per input."""
import argparse
import json
from pathlib import Path

from matrix import masks_and_labels, same_masks, signatures


def read_run(folder):
    records = json.loads((folder / "results.json").read_text())
    by_case = {row["case"]: row for row in records}
    if len(by_case) != len(records):
        raise ValueError(f"duplicate case in {folder}")
    return by_case


def gds_path(folder, cell):
    config = json.loads((folder / "cfg.json").read_text())
    return folder / (config["paths"]["outputPath"] + cell + ".gds2")


def compare(before, after):
    old, new = read_run(before), read_run(after)
    if old.keys() != new.keys():
        raise ValueError("matrix selections differ")
    records = []
    for case, a in old.items():
        b = new[case]
        if any(a[k] != b[k] for k in ("cell", "rows", "expected_circuit")):
            raise ValueError(f"case metadata differs for {case}")
        ref_dir = before / case / "original"
        dirs = [before / case / "rebuilt", after / case / "rebuilt"]
        for filename in ("cfg.json", "input.cdl"):
            expected = (ref_dir / filename).read_bytes()
            if any((d / filename).read_bytes() != expected for d in dirs):
                raise ValueError(f"changed {filename} in {case}")
        ref = a["original"]
        record = {"case": case, "cell": a["cell"], "rows": a["rows"],
                  "reference_width": ref["width"], "reference_fitness": ref["best"]}
        reference = None
        if ref["exit"] == 0 and ref["error"] is None:
            path = gds_path(ref_dir, a["cell"])
            reference = signatures(path)
            ref_masks = masks_and_labels(path)
        for label, row, folder in zip(("before", "after"), (a, b), dirs):
            rebuilt = row["rebuilt"]
            entry = {"width": rebuilt["width"], "fitness": rebuilt["best"],
                     "same_stripes": rebuilt["stripes"] == ref["stripes"],
                     "same_geometry": None, "same_masks_and_labels": None, "routing_difference": None}
            if reference is not None and rebuilt["exit"] in (0, 255):
                path = gds_path(folder, a["cell"])
                actual = signatures(path)
                entry["same_geometry"] = actual == reference
                entry["same_masks_and_labels"] = same_masks(ref_masks, masks_and_labels(path))
                # Upper routing metals, their two via layers and external signal
                # labels. Count both missing and additional elements, with multiplicity.
                difference = (reference - actual) + (actual - reference)
                entry["routing_difference"] = sum(
                    count for (layer, _, _), count in difference.items() if layer in (20, 21, 25, 30))
            record[label] = entry
        records.append(record)
    return records


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_text(json.dumps(compare(args.before, args.after), indent=2) + "\n")
