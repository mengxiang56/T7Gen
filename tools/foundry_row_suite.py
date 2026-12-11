#!/usr/bin/env python3
"""Foundry TSMC 7nm H240 SVT multi-row control benchmark (original row heights).

Extracts a balanced 16-cell suite (1-row, 2-row, 3-row, 4-row) directly from
the licensed foundry LEF + SPICE netlist at --pdk, runs MGen at each cell's
exact original row height, and compares generated area/width and routability
against the original foundry footprints.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import time
from decimal import Decimal
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MGEN = REPO_ROOT / "bin" / "MGen"
DEFAULT_PDK = Path("/mnt/raid5/edacontainer/mnt/pdk/TSMC/7nm")
LIB_NAMES = (
    "tcbn07_bwph240l8p57pd_base_svt_120a",
    "tcbn07_bwph240l8p57pd_mb_svt_120b",
)
CPP_NM = 57
ROW_H_NM = 240

# Balanced 17-cell foundry TSMC 7nm H240 SVT control suite spanning 1/2/3/4 rows.
SUITE: list[tuple[str, str]] = [
    # 1-row (240 nm): 5 cells (4T-18T)
    ("ND2D1BWP240H8P57PDSVT", "1R-NAND2"),
    ("AOI22D1BWP240H8P57PDSVT", "1R-AOI22"),
    ("XOR2D1BWP240H8P57PDSVT", "1R-XOR2"),
    ("MUX2ND2BWP240H8P57PDSVT", "1R-MUX2"),
    ("LHQD1BWP240H8P57PDSVT", "1R-Latch"),
    # 2-row (480 nm): 6 cells (20T-98T)
    ("AOI221D2BWP240H8P57PDSVT", "2R-AOI221"),
    ("FA1D2BWP240H8P57PDSVT", "2R-FA1"),
    ("SDFQD1BWP240H8P57PDSVT", "2R-SDFF1B"),
    ("MUX4ND1BWP240H8P57PDSVT", "2R-MUX4"),
    ("MB2SRLSDFQD1BWP240H8P57PDSVT", "2R-MB2SDFF"),
    ("CMPE42D4BWP240H8P57PDSVT", "2R-CMPE42"),
    # 3-row (720 nm): 3 cells (42T-65T)
    ("CKBD16BWP240H8P57PDSVT", "3R-CKBD16"),
    ("SDFQOPTBCD1BWP240H8P57PDSVT", "3R-SDFF"),
    ("CKLNQD16BWP240H8P57PDSVT", "3R-ICG"),
    # 4-row (960 nm): 3 cells (64T-131T)
    ("INVD32BWP240H8P57PDSVT", "4R-INVD32"),
    ("BUFFD32BWP240H8P57PDSVT", "4R-BUFFD32"),
    ("MB4SRLSDFQD1BWP240H8P57PDSVT", "4R-MB4SDFF"),
]


def locate_library_files(pdk_root: Path) -> list[tuple[Path, Path]]:
    pairs: list[tuple[Path, Path]] = []
    for lib_name in LIB_NAMES:
        base = pdk_root / "standard_cells" / lib_name
        lefs = [
            p for p in base.rglob("*.lef")
            if p.is_file() and "par" not in p.name and "tech" not in p.name
        ]
        spis = [
            p for p in base.rglob("*.spi")
            if p.is_file() and "lpe_spice" not in p.parts
        ]
        if not lefs or not spis:
            raise FileNotFoundError(f"Could not find {lib_name} LEF/SPI under {base}")
        pairs.append((sorted(lefs, key=lambda p: p.stat().st_size, reverse=True)[0],
                      sorted(spis, key=lambda p: p.stat().st_size, reverse=True)[0]))
    return pairs


def parse_lef_footprints(lef_path: Path, wanted: set[str]) -> dict[str, tuple[int, int]]:
    macro_re = re.compile(r"^MACRO (\S+)\s*\n(.*?)^END \1[ \t]*$", re.M | re.S)
    out: dict[str, tuple[int, int]] = {}
    text = lef_path.read_text(errors="replace")
    for m in macro_re.finditer(text):
        name = m.group(1)
        if name not in wanted:
            continue
        sz = re.search(r"\bSIZE ([.\d]+) BY ([.\d]+) ;", m.group(2))
        if not sz:
            continue
        w_cpp = int(Decimal(sz.group(1)) / Decimal("0.057"))
        h_rows = int(Decimal(sz.group(2)) / Decimal("0.240"))
        out[name] = (h_rows, w_cpp)
    return out


def extract_subckts(spi_path: Path, wanted: set[str]) -> dict[str, tuple[str, int]]:
    out: dict[str, tuple[str, int]] = {}
    cur_name: str | None = None
    buf: list[str] = []
    fets = 0
    for line in spi_path.read_text(errors="replace").splitlines():
        s = line.strip()
        if s.upper().startswith(".SUBCKT "):
            toks = s.split()
            if len(toks) >= 2 and toks[1] in wanted:
                cur_name = toks[1]
                buf = [line]
                fets = 0
            else:
                cur_name = None
        elif cur_name is not None:
            buf.append(line)
            if s and s[0].upper() == "M":
                fets += 1
            if s.upper().startswith(".ENDS"):
                out[cur_name] = ("\n".join(buf) + "\n", fets)
                cur_name = None
    return out


def inspect_gds(gds_path: Path) -> dict[str, Any]:
    import klayout.db as db

    ly = db.Layout()
    ly.read(str(gds_path))
    top = ly.top_cell()
    bbox = top.bbox(ly.layer(108, 0))
    w_nm = bbox.width() * ly.dbu * 1000.0
    h_nm = bbox.height() * ly.dbu * 1000.0

    def layer_len(layer_num: int, horiz: bool) -> float:
        reg = db.Region()
        for dt in (255, 256):
            idx = ly.find_layer(layer_num, dt)
            if idx is not None and idx >= 0:
                reg += db.Region(top.begin_shapes_rec(idx))
        reg.merge()
        total = 0.0
        for poly in reg.each():
            b = poly.bbox()
            total += (b.width() if horiz else b.height()) * ly.dbu * 1000.0
        return round(total, 1)

    return {
        "width_nm": round(w_nm, 1),
        "height_nm": round(h_nm, 1),
        "width_cpp": round(w_nm / float(CPP_NM), 2),
        "height_rows": int(round(h_nm / float(ROW_H_NM))),
        "m1_nm": layer_len(31, False),
        "m2_nm": layer_len(32, True),
    }


def run_one(
    mgen: Path,
    cell_name: str,
    tag: str,
    orig_rows: int,
    orig_cpp: int,
    fets: int,
    cdl_text: str,
    out_root: Path,
    args: argparse.Namespace,
) -> dict[str, Any]:
    run_dir = out_root / tag
    if run_dir.exists():
        shutil.rmtree(run_dir)
    gds_dir = run_dir / "gds"
    gds_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "cell.cdl").write_text(cdl_text)

    cfg = {
        "technology": "tsmc7-h240-p57-svt",
        "paths": {"cdlPath": "cell.cdl", "outputPath": "./gds/"},
        "para": {
            "NUM_ROWS": orig_rows,
            "CPP": CPP_NM,
            "LG": 8,
            "NPPN": 1,
            "max_metal_layer": args.max_metal,
            "H240_SECONDS": args.seconds,
            "H240_GLOBAL_PLACER": "sa",
            "H240_SAT_FALLBACK": args.sat_fallback,
            "H240_SAT_TOP_K": args.sat_top_k,
            "H240_SAT_SECONDS": args.sat_seconds,
        },
    }
    (run_dir / "config.json").write_text(json.dumps(cfg, indent=2) + "\n")

    env = os.environ.copy()
    env["STDGEN_SEED"] = str(args.seed)
    env["STDGEN_LAYOUT_WORKERS"] = str(args.layout_workers)
    env["STDGEN_ROUTE_THREADS"] = str(args.route_threads)
    env["STDGEN_ASYNC_SAT_WORKERS"] = str(args.async_sat_workers if args.sat_fallback else 0)

    log_path = run_dir / "run.log"
    t0 = time.monotonic()
    with log_path.open("w") as lf:
        proc = subprocess.run(
            ["stdbuf", "-oL", "-eL", str(mgen), "config.json", "0"],
            cwd=run_dir,
            env=env,
            stdout=lf,
            stderr=subprocess.STDOUT,
        )
    wall_s = round(time.monotonic() - t0, 2)

    gds_files = sorted(gds_dir.glob("*.gds2"))
    primary = next((g for g in gds_files if g.name.count(".") == 1), gds_files[0] if gds_files else None)
    gds_info = inspect_gds(primary) if primary else None

    text = log_path.read_text(errors="replace")
    trials = len(re.findall(r"native-layout trial=", text))
    best = None
    for pat in (
        r"route-result .* jobs=(\d+) disconnected=(\d+)",
        r"feedback-route .* jobs=(\d+) disconnected=(\d+)",
        r"deep-route .* jobs=(\d+) disconnected=(\d+)",
    ):
        for j_s, d_s in re.findall(pat, text):
            j, d = int(j_s), int(d_s)
            if j == 0:
                continue
            cand = (d, -(j - d), j)
            if best is None or cand < best:
                best = cand
    err_lines = [l for l in text.splitlines() if l.startswith("MGen:") or "terminate called" in l]

    area_ratio = round(gds_info["width_cpp"] / float(orig_cpp), 3) if gds_info else None
    return {
        "tag": tag,
        "cell": cell_name,
        "fets": fets,
        "orig_rows": orig_rows,
        "orig_cpp": orig_cpp,
        "rc": proc.returncode,
        "status": "GDS" if gds_info else "NO_GDS",
        "wall_s": wall_s,
        "trials": trials,
        "best_disc": 0 if gds_info else (best[0] if best else None),
        "best_conn": f"{best[2]-best[0]}/{best[2]}" if best else ("1R-OK" if gds_info and orig_rows == 1 else "-"),
        "area_ratio": area_ratio,
        "gds": gds_info,
        "gds_path": str(primary) if primary else None,
        "log_path": str(log_path),
        "note": err_lines[-1] if err_lines and not gds_info else "",
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mgen", type=Path, default=DEFAULT_MGEN)
    ap.add_argument("--pdk", type=Path, default=DEFAULT_PDK)
    ap.add_argument("--out", type=Path, default=Path("/home/mengxiang/StdGen-worktrees/foundry-row-suite"))
    ap.add_argument("--seconds", type=int, default=180)
    ap.add_argument("--max-metal", type=int, default=2)
    ap.add_argument("--sat-fallback", action="store_true", help="Enable SAT fallback (default: off)")
    ap.add_argument("--sat-seconds", type=int, default=90)
    ap.add_argument("--sat-top-k", type=int, default=6)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--layout-workers", type=int, default=3)
    ap.add_argument("--route-threads", type=int, default=4)
    ap.add_argument("--async-sat-workers", type=int, default=2)
    ap.add_argument("--max-procs", type=int, default=17)
    args = ap.parse_args()

    if not args.mgen.is_file():
        print(f"ERROR: MGen not found: {args.mgen}", file=sys.stderr)
        return 2

    lib_pairs = locate_library_files(args.pdk)
    wanted = {name for name, _ in SUITE}
    footprints: dict[str, tuple[int, int]] = {}
    subckts: dict[str, tuple[str, int]] = {}
    for lef_path, spi_path in lib_pairs:
        footprints.update(parse_lef_footprints(lef_path, wanted))
        subckts.update(extract_subckts(spi_path, wanted))

    missing = sorted(wanted - set(footprints) | (wanted - set(subckts)))
    if missing:
        print(f"ERROR: missing cells in foundry LEF/SPI: {missing}", file=sys.stderr)
        return 2

    args.out.mkdir(parents=True, exist_ok=True)
    print(
        f"Running {len(SUITE)} foundry cells at original row heights "
        f"(sat={args.sat_fallback}, seconds={args.seconds}s, {args.layout_workers}x{args.route_threads}T) -> {args.out}",
        flush=True,
    )

    t_all = time.monotonic()
    results: list[dict[str, Any]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.max_procs) as pool:
        futs = []
        for cell_name, tag in SUITE:
            orig_rows, orig_cpp = footprints[cell_name]
            cdl_text, fets = subckts[cell_name]
            futs.append(
                pool.submit(
                    run_one, args.mgen, cell_name, tag, orig_rows, orig_cpp, fets, cdl_text, args.out, args
                )
            )
        for fut in concurrent.futures.as_completed(futs):
            r = fut.result()
            results.append(r)
            gen_s = f"{r['gds']['width_cpp']:4.1f}PP ({r['area_ratio']:.2f}x)" if r["gds"] else f"miss={r['best_disc']}"
            print(
                f"DONE {r['tag']:11s} {r['orig_rows']}R {r['fets']:2d}T orig={r['orig_cpp']:2d}PP | "
                f"{r['status']:6s} {gen_s:16s} wall={r['wall_s']:6.2f}s trials={r['trials']:3d}",
                flush=True,
            )

    order = {tag: idx for idx, (_, tag) in enumerate(SUITE)}
    results.sort(key=lambda r: order[r["tag"]])
    summary = {
        "total_wall_s": round(time.monotonic() - t_all, 2),
        "mgen": str(args.mgen),
        "pdk": str(args.pdk),
        "sat_fallback": args.sat_fallback,
        "seconds": args.seconds,
        "results": results,
    }
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")

    print("\n=== FOUNDRY ORIGINAL-ROW-HEIGHT SUITE SUMMARY ===")
    print(
        f"{'Tag':11s} {'Cell':28s} {'Fets':>4s} {'Orig':>7s} | {'Status':>6s} {'GenCPP':>6s} {'Ratio':>6s} {'Wall':>7s} {'Best':>7s} {'M1nm':>6s} {'M2nm':>6s}"
    )
    print("-" * 112)
    for r in results:
        orig_s = f"{r['orig_rows']}Rx{r['orig_cpp']:2d}"
        gen_w = f"{r['gds']['width_cpp']:6.1f}" if r["gds"] else "     -"
        rat_s = f"{r['area_ratio']:5.2f}x" if r["area_ratio"] is not None else "     -"
        m1_s = f"{r['gds']['m1_nm']:6.0f}" if r["gds"] else "     -"
        m2_s = f"{r['gds']['m2_nm']:6.0f}" if r["gds"] else "     -"
        short_cell = r["cell"].replace("BWP240H8P57PDSVT", "")
        print(
            f"{r['tag']:11s} {short_cell:28s} {r['fets']:3d}T {orig_s:>7s} | "
            f"{r['status']:>6s} {gen_w} {rat_s} {r['wall_s']:6.2f}s {r['best_conn']:>7s} {m1_s} {m2_s}"
        )

    print("\n=== BY ORIGINAL ROW COUNT ===")
    for rows in sorted({r["orig_rows"] for r in results}):
        sub = [r for r in results if r["orig_rows"] == rows]
        ok = [r for r in sub if r["gds"]]
        avg_r = sum(r["area_ratio"] for r in ok) / len(ok) if ok else 0.0
        avg_s = f"avg_area_ratio={avg_r:.2f}x" if ok else "avg_area_ratio=-"
        print(f"  {rows}-row: GDS {len(ok)}/{len(sub)}  ({avg_s})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
