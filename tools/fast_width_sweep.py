#!/usr/bin/env python3
"""Fast multi-width parallel screening benchmark for TSMC 7nm H240 MGen.

Exploits multi-core hosts by launching (target, width_cpp) runs concurrently
with short wall-clock budgets (default 300s) and bounded per-process thread
counts to map the exact width-vs-routability / GDS frontier in 3-5 minutes.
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
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MGEN = REPO_ROOT / "bin" / "MGen"
DEFAULT_TASK3 = Path("/tmp/mgen-task3-tenfour/fusion")
DEFAULT_CMPE42D4 = (
    REPO_ROOT
    / "archive/results/tsmc7-native-multirow/final/CMPE42D4-M2/single.cdl"
)

# Half-CPP step is 57 nm per CPP in TSMC 7nm H240 (P57).
CPP_NM = 57


def make_shared_clk_mbff(src: Path, dst: Path) -> None:
    lines = src.read_text().splitlines()
    out = []
    drop_names = {
        "M0_MDMY4", "M0_MDMY45", "M0_MDMY3", "M0_MDMY002",
        "M1_MDMY4", "M1_MDMY45", "M1_MDMY3", "M1_MDMY002",
        "M1_MM8", "M1_MM14", "M1_MM13", "M1_MM23",
    }
    fet_count = 0
    for line in lines:
        s = line.strip()
        if not s or s.startswith("*"):
            out.append(line)
            continue
        if s.upper().startswith(".SUBCKT "):
            out.append(line.replace("TF_MBFF", "TF_MBFF_SHARED", 1))
            continue
        if s.upper().startswith(".ENDS"):
            out.append(line.replace("TF_MBFF", "TF_MBFF_SHARED", 1))
            continue
        parts = s.split()
        if parts[0] in drop_names:
            continue
        remapped = [
            "L0_clkb" if tok == "L1_clkb" else ("L0_clkbb" if tok == "L1_clkbb" else tok)
            for tok in parts
        ]
        out.append(" ".join(remapped))
        fet_count += 1
    if fet_count != 44:
        raise RuntimeError(f"Expected 44 active FETs in shared-clk MBFF, got {fet_count}")
    dst.write_text("\n".join(out) + "\n")


def default_cases(out_root: Path) -> list[dict[str, Any]]:
    shared_cdl = out_root / "mbff_shared.cdl"
    mbff_src = DEFAULT_TASK3 / "mbff.cdl"
    if mbff_src.is_file():
        make_shared_clk_mbff(mbff_src, shared_cdl)
    cases = [
        {
            "id": "P10",
            "cdl": DEFAULT_TASK3 / "sum_carry.cdl",
            "ref_cpp": 10.0,
            "ref_area_um2": 0.27360,
            "widths_cpp": [12, 13, 14, 15],
        },
        {
            "id": "P07_shared_clk",
            "cdl": shared_cdl,
            "ref_cpp": 20.0,
            "ref_area_um2": 0.54720,
            "widths_cpp": [21, 22, 23, 25],
        },
        {
            "id": "P07_exact",
            "cdl": mbff_src,
            "ref_cpp": 20.0,
            "ref_area_um2": 0.54720,
            "widths_cpp": [26, 28, 30, 32],
        },
        {
            "id": "P08_exact",
            "cdl": DEFAULT_TASK3 / "logic_dff.cdl",
            "ref_cpp": 27.5,
            "ref_area_um2": 0.75240,
            "widths_cpp": [32, 34, 36, 38],
        },
        {
            "id": "P03",
            "cdl": DEFAULT_TASK3 / "compressor.cdl",
            "ref_cpp": 29.0,
            "ref_area_um2": 0.79344,
            "widths_cpp": [24, 26, 28, 30],
        },
        {
            "id": "CMPE42D4",
            "cdl": DEFAULT_CMPE42D4,
            "ref_cpp": 31.0,
            "ref_area_um2": 0.84816,
            "widths_cpp": [32, 34, 36, 38],
        },
    ]
    return cases


def inspect_gds(gds_path: Path) -> dict[str, Any]:
    import klayout.db as db

    ly = db.Layout()
    ly.read(str(gds_path))
    top = ly.top_cell()
    bbox = top.bbox(ly.layer(108, 0))
    w_nm = bbox.width() * ly.dbu * 1000.0
    h_nm = bbox.height() * ly.dbu * 1000.0
    w_cpp = round(w_nm / float(CPP_NM), 2)
    area_um2 = (w_nm * h_nm) / 1e6

    def layer_stats(layer_num: int, dts: tuple[int, ...], horiz: bool) -> tuple[int, float]:
        reg = db.Region()
        for dt in dts:
            idx = ly.find_layer(layer_num, dt)
            if idx is not None and idx >= 0:
                reg += db.Region(top.begin_shapes_rec(idx))
        reg.merge()
        segs = 0
        total_nm = 0.0
        for poly in reg.each():
            b = poly.bbox()
            span = (b.width() if horiz else b.height()) * ly.dbu * 1000.0
            segs += 1
            total_nm += span
        return segs, round(total_nm, 1)

    m1_segs, m1_nm = layer_stats(31, (255, 256), False)
    m2_segs, m2_nm = layer_stats(32, (255, 256), True)
    return {
        "gds": str(gds_path),
        "width_nm": round(w_nm, 1),
        "height_nm": round(h_nm, 1),
        "width_cpp": w_cpp,
        "area_um2": round(area_um2, 5),
        "m1_segs": m1_segs,
        "m1_nm": m1_nm,
        "m2_segs": m2_segs,
        "m2_nm": m2_nm,
    }


def parse_log(log_path: Path) -> dict[str, Any]:
    text = log_path.read_text(errors="replace")
    trials = len(re.findall(r"native-layout trial=", text))
    routes = re.findall(
        r"route-result trial=(\d+) variant=(\d+) seconds=([0-9.]+) jobs=(\d+) disconnected=(\d+)",
        text,
    )
    deep_routes = re.findall(
        r"deep-route trial=(\d+) variant=(\d+) prior_missing=(\d+) seconds=([0-9.]+) jobs=(\d+) disconnected=(\d+)",
        text,
    )
    best_disc = None
    best_conn = 0
    best_jobs = 0
    full_hits = 0
    for _, _, _, jobs_s, disc_s in routes:
        jobs_i, disc_i = int(jobs_s), int(disc_s)
        if disc_i == 0 and jobs_i > 0:
            full_hits += 1
        if best_disc is None or (disc_i, -(jobs_i - disc_i)) < (best_disc, -best_conn):
            best_disc = disc_i
            best_conn = jobs_i - disc_i
            best_jobs = jobs_i
    for _, _, _, _, jobs_s, disc_s in deep_routes:
        jobs_i, disc_i = int(jobs_s), int(disc_s)
        if disc_i == 0 and jobs_i > 0:
            full_hits += 1
        if best_disc is None or (disc_i, -(jobs_i - disc_i)) < (best_disc, -best_conn):
            best_disc = disc_i
            best_conn = jobs_i - disc_i
            best_jobs = jobs_i

    sat_statuses = [int(x) for x in re.findall(r"(?:async-)?sat-result status=(\d+)", text)]
    access_rej = len(re.findall(r"access rejected", text))
    draw_rej = len(re.findall(r"draw_devices .*failed=", text))
    return {
        "trials": trials,
        "best_connected": f"{best_conn}/{best_jobs}" if best_jobs else "-",
        "best_missing": best_disc,
        "full_hits": full_hits,
        "access_rejects": access_rej,
        "draw_rejects": draw_rej,
        "sat_runs": len(sat_statuses),
        "sat_solved": sum(1 for s in sat_statuses if s == 0),
        "sat_unsat": sum(1 for s in sat_statuses if s == 1),
        "sat_timeout": sum(1 for s in sat_statuses if s == 2),
    }


def run_one(
    mgen: Path,
    case: dict[str, Any],
    width_cpp: int,
    out_root: Path,
    args: argparse.Namespace,
) -> dict[str, Any]:
    case_id = case["id"]
    run_dir = out_root / f"{case_id}_w{width_cpp}"
    if run_dir.exists():
        shutil.rmtree(run_dir)
    gds_dir = run_dir / "gds"
    gds_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(case["cdl"], run_dir / "cell.cdl")
    log_path = run_dir / "run.log"
    width_nm = width_cpp * CPP_NM

    cfg = {
        "technology": "tsmc7-h240-p57-svt",
        "paths": {"cdlPath": "cell.cdl", "outputPath": "./gds/"},
        "para": {
            "NUM_ROWS": args.rows,
            "CPP": CPP_NM,
            "LG": 8,
            "NPPN": 1,
            "max_metal_layer": 2,
            "H240_SECONDS": args.seconds,
            "H240_GLOBAL_PLACER": "sa",
            "H240_SAT_FALLBACK": True,
            "H240_SAT_TOP_K": args.sat_top_k,
            "H240_SAT_SECONDS": args.sat_seconds,
            "H240_FIXED_WIDTH_NM": width_nm,
        },
    }
    (run_dir / "config.json").write_text(json.dumps(cfg, indent=2) + "\n")

    cmd = ["stdbuf", "-oL", "-eL", str(mgen), "config.json", "0"]
    env = os.environ.copy()
    env["STDGEN_SEED"] = str(args.seed)
    env["STDGEN_LAYOUT_WORKERS"] = str(args.layout_workers)
    env["STDGEN_ROUTE_THREADS"] = str(args.route_threads)
    env["STDGEN_ASYNC_SAT_WORKERS"] = str(args.async_sat_workers)

    t0 = time.monotonic()
    with log_path.open("w") as lf:
        proc = subprocess.run(
            cmd,
            cwd=run_dir,
            stdout=lf,
            stderr=subprocess.STDOUT,
            env=env,
            timeout=args.seconds + args.sat_seconds * max(args.sat_top_k, 2) + 120,
        )
    wall_s = round(time.monotonic() - t0, 1)

    gds_files = sorted(gds_dir.glob("*.gds2"))
    primary = next((g for g in gds_files if g.name.count(".") == 1), gds_files[0] if gds_files else None)
    gds_info = inspect_gds(primary) if primary else None
    log_info = parse_log(log_path)
    area_ratio = (
        round(gds_info["area_um2"] / case["ref_area_um2"], 3)
        if gds_info and case.get("ref_area_um2")
        else None
    )
    return {
        "case": case_id,
        "width_cpp": width_cpp,
        "width_nm": width_nm,
        "ref_cpp": case["ref_cpp"],
        "returncode": proc.returncode,
        "status": "GDS" if gds_info else "NO_GDS",
        "wall_s": wall_s,
        "area_ratio": area_ratio,
        "gds": gds_info,
        "log": log_info,
        "log_path": str(log_path),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mgen", type=Path, default=DEFAULT_MGEN)
    parser.add_argument("--out", type=Path, default=Path("/tmp/mgen-fast-sweep"))
    parser.add_argument("--rows", type=int, default=2)
    parser.add_argument("--seconds", type=int, default=300, help="Main budget per (target, width)")
    parser.add_argument("--sat-seconds", type=int, default=90, help="Per-attempt SAT wall limit")
    parser.add_argument("--sat-top-k", type=int, default=6)
    parser.add_argument("--max-procs", type=int, default=24, help="Max concurrent MGen processes")
    parser.add_argument("--layout-workers", type=int, default=4, help="STDGEN_LAYOUT_WORKERS per process")
    parser.add_argument("--route-threads", type=int, default=2, help="STDGEN_ROUTE_THREADS per layout")
    parser.add_argument("--async-sat-workers", type=int, default=2, help="STDGEN_ASYNC_SAT_WORKERS per process")
    parser.add_argument("--seed", type=int, default=1, help="STDGEN_SEED")
    parser.add_argument(
        "--targets",
        type=str,
        default="",
        help="Comma-separated subset of target IDs (default: all available)",
    )
    args = parser.parse_args()

    if not args.mgen.is_file():
        print(f"ERROR: MGen binary not found: {args.mgen}", file=sys.stderr)
        return 2

    args.out.mkdir(parents=True, exist_ok=True)
    cases = default_cases(args.out)
    wanted = {t.strip() for t in args.targets.split(",") if t.strip()}
    if wanted:
        cases = [c for c in cases if c["id"] in wanted]

    jobs: list[tuple[dict[str, Any], int]] = []
    for case in cases:
        if not Path(case["cdl"]).is_file():
            print(f"SKIP {case['id']}: missing CDL {case['cdl']}", file=sys.stderr)
            continue
        for w in case["widths_cpp"]:
            jobs.append((case, w))

    if not jobs:
        print("ERROR: no runnable jobs found", file=sys.stderr)
        return 2

    print(
        f"Launching {len(jobs)} jobs (max_procs={args.max_procs}, seconds={args.seconds}s, "
        f"layout_workers={args.layout_workers}, route_threads={args.route_threads}, "
        f"async_sat={args.async_sat_workers}) -> {args.out}",
        flush=True,
    )
    t_all = time.monotonic()
    results: list[dict[str, Any]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.max_procs) as pool:
        futs = {
            pool.submit(run_one, args.mgen, case, w, args.out, args): (case["id"], w)
            for case, w in jobs
        }
        for fut in concurrent.futures.as_completed(futs):
            res = fut.result()
            results.append(res)
            ratio_s = f"{res['area_ratio']:.2f}x" if res["area_ratio"] is not None else "-"
            m1_s = f"{res['gds']['m1_nm']:.0f}" if res["gds"] else "-"
            m2_s = f"{res['gds']['m2_nm']:.0f}" if res["gds"] else "-"
            print(
                f"DONE {res['case']:14s} w={res['width_cpp']:2d}CPP  {res['status']:6s} "
                f"wall={res['wall_s']:5.1f}s  trials={res['log']['trials']:3d}  "
                f"best={res['log']['best_connected']:>7s}  sat={res['log']['sat_solved']}/{res['log']['sat_runs']}  "
                f"ratio={ratio_s:>5s}  M1={m1_s}nm  M2={m2_s}nm",
                flush=True,
            )

    order = {c["id"]: idx for idx, c in enumerate(cases)}
    results.sort(key=lambda r: (order.get(r["case"], 999), r["width_cpp"]))

    summary = {
        "total_wall_s": round(time.monotonic() - t_all, 1),
        "mgen": str(args.mgen),
        "args": {k: str(v) if isinstance(v, Path) else v for k, v in vars(args).items()},
        "results": results,
    }
    summary_path = args.out / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n")

    print("\n=== FAST WIDTH SWEEP SUMMARY ===")
    print(f"Total wall: {summary['total_wall_s']}s | Saved: {summary_path}")
    print(
        f"{'Target':14s} {'Width':>6s} {'Ref':>5s} {'Status':>6s} {'Wall':>6s} "
        f"{'Trials':>6s} {'Best':>7s} {'Full':>4s} {'SAT':>5s} {'AreaX':>6s} {'M1nm':>7s} {'M2nm':>7s}"
    )
    for r in results:
        ratio_s = f"{r['area_ratio']:.2f}x" if r["area_ratio"] is not None else "-"
        m1_s = f"{r['gds']['m1_nm']:.0f}" if r["gds"] else "-"
        m2_s = f"{r['gds']['m2_nm']:.0f}" if r["gds"] else "-"
        print(
            f"{r['case']:14s} {r['width_cpp']:4d}PP {r['ref_cpp']:5.1f} {r['status']:>6s} "
            f"{r['wall_s']:5.1f}s {r['log']['trials']:6d} {r['log']['best_connected']:>7s} "
            f"{r['log']['full_hits']:4d} {r['log']['sat_solved']}/{r['log']['sat_runs']:<3d} "
            f"{ratio_s:>6s} {m1_s:>7s} {m2_s:>7s}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
