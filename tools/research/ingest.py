"""Import finished run directories without executing their scripts or trusting old scores."""
from concurrent.futures import ProcessPoolExecutor
from collections import Counter
from pathlib import Path
import gzip
import json
import re
import sys
import signal
import zlib
from ledger import ROOT, archive, digest, encode, get, save_run

LAYOUT = re.compile(r"^native-layout trial=(\d+) source=(\w+) .*?printed_cpp=(\d+)\b")
RESULT = re.compile(r"^(route-result|deep-route|feedback-route) trial=(\d+) .*?\bjobs=(\d+) disconnected=(\d+) missing=([^\s]*)")


def near_trials(log):
    """One best positive-missing diagnostic per trial. Never call feedback replayable."""
    layouts, best = {}, {}
    for line_no, line in enumerate(log.splitlines(), 1):
        if line.startswith("native-layout"):
            m = LAYOUT.match(line)
            if m:
                layouts[int(m[1])] = (m[2], int(m[3]))
            continue
        m = RESULT.match(line)
        if not m:
            continue
        trial, jobs, missing = map(int, (m[2], m[3], m[4]))
        if trial not in layouts or not 0 < missing < jobs:
            continue
        source, width = layouts[trial]
        if trial not in best or missing < best[trial][5]:
            best[trial] = [trial, m[1], source, width, jobs, missing, m[5].rstrip(","), line_no]
    return [best[k] for k in sorted(best)]


def check_lef(text, report, pins):
    size = re.findall(r"\bSIZE\s+([\d.]+)\s+BY\s+([\d.]+)\s*;", text)
    names = re.findall(r"^\s*PIN\s+(\S+)", text, re.M)
    return (re.findall(r"^\s*MACRO\s+(\S+)", text, re.M) == [report["cell"]]
            and len(size) == 1 and set(names) == pins and len(names) == len(pins)
            and abs(float(size[0][0])*1000 - 57*report["cpp"]) < 1e-5
            and abs(float(size[0][1])*1000 - 240*report["rows"]) < 1e-5)


def expired(*_):
    raise TimeoutError("readback exceeded 30 seconds")


def read_run(args):
    home, d = args[:2]
    files = {}

    def store(role, path, ext):
        data = path.read_bytes()
        files[role] = archive(home, data, ext)
        return data

    if len(args) == 4:
        _, _, rows, cap = args
        if (d/"status.json").exists() or rows < 1 or cap not in (2,3,4):
            raise ValueError("standalone artifacts require explicit rows and cap, no status.json")
        cdl = store("cdl", d/"cell.cdl", "cdl")
        gds, = d.glob("*.gds2")
        store("gds", gds, "gds2")
        store("lef", d/"generated-macro.lef", "lef")
        info = dict(rc=None, rows=rows, cap=cap, files=files, cdl=digest(cdl))
        return validate(home, info), []

    s = json.loads(store("status", d/"status.json", "json"))
    cfg = json.loads(store("config", d/"config.json", "json"))
    cdl = store("cdl", d/"cell.cdl", "cdl")
    for name, field in [("config", "config"), ("cdl", "cdl")]:
        if field in s and s[field] != Path(files[name]).stem:
            raise ValueError(f"{d} {name} hash mismatch")
    para = cfg["para"]
    rows = int(para["NUM_ROWS"])
    cap = int(para.get("max_metal_layer", 2))
    if cfg.get("technology", "tsmc7-h240-p57-svt") != "tsmc7-h240-p57-svt" or cap not in (2, 3, 4):
        raise ValueError(f"{d} unsupported process or metal cap")
    if rows <= 0 or ("rows" in s and int(s["rows"]) != rows):
        raise ValueError(f"{d} row mismatch")
    rc = next((s[k] for k in ("rc", "exit_code", "exit") if k in s), None)
    if type(rc) is not int:
        raise ValueError(f"{d} requires a completed exit code")
    env = s.get("env", {})
    summary = dict(files=files, rc=rc, rows=rows, cap=cap, cdl=digest(cdl),
                   devices=len(re.findall(rb"(?im)^\s*m\S*\s+", cdl)),
                   seed=env.get("T7GEN_SEED", env.get("STDGEN_SEED", s.get("seed"))), binary=s.get("binary"),
                   budget=para.get("H240_SECONDS", s.get("budget")),
                   seconds=s.get("wall", s.get("wall_seconds", s.get("sec", s.get("wall_s")))),
                   result="failed" if rc else "no_single_gds")
    trials = []
    for name in ("native.log", "run.log"):
        plain, packed = d/name, d/(name + ".gz")
        if plain.is_file():
            data = plain.read_bytes()
        elif packed.is_file() or packed.is_symlink():
            # Recreate the original run identity even after local log compression.
            try:
                data = gzip.decompress(packed.read_bytes())
            except (OSError, EOFError, zlib.error) as exc:
                raise ValueError(f"unreadable compressed log {packed}") from exc
        else:
            continue
        files["log"] = archive(home, data, "log.gz")
        trials = near_trials(data.decode(errors="replace"))
        break
    if (d/"run.json").is_file():
        store("run", d/"run.json", "json")
    paths = sorted((d/"gds").glob("*.gds*")) + sorted(d.glob("*.gds*"))
    paths = [p for p in paths if p.suffix in (".gds", ".gds2")]
    if len(paths) != 1:
        return summary, trials
    gds = paths[0]
    store("gds", gds, "gds2")
    if rc:
        return summary, trials
    declared = s.get("files", s.get("gds"))
    if isinstance(declared, list) and [Path(p).name for p in declared] != [gds.name]:
        raise ValueError(f"{d} GDS inventory mismatch")
    lef = d/"lef/generated-macro.lef"
    if not lef.exists():
        lef = d/"generated-macro.lef"
    if not lef.exists():
        lef = gds.with_suffix(".lef")
    if lef.exists():
        store("lef", lef, "lef")
    else:
        summary["result"] = "missing_lef"
        return summary, trials
    return validate(home, summary), trials


def validate(home, summary):
    files = summary["files"]
    if str(ROOT/"tools") not in sys.path:
        sys.path.insert(0, str(ROOT/"tools"))
    import h240_readback as R
    summary["checker"] = digest(Path(R.__file__).read_bytes())
    previous = signal.signal(signal.SIGALRM, expired)
    try:
        signal.alarm(30)
        j = R.check(home/files["gds"], home/files["cdl"], summary["rows"], max_metal_layer=summary["cap"])
        signal.alarm(0)
        j["path"] = files["gds"]
        files["readback"] = archive(home, encode(j).encode(), "json")
        summary.update(cell=j["cell"], devices=j["expected_mos"], cpp=j["cpp"],
                       floating=j["floating"], strict=j["strict"], m1=j["m1_nm"], m2=j["m2_nm"])
        if not j["electrical"]:
            summary["result"] = "electrical_fail"
        elif not check_lef((home/files["lef"]).read_text(), j, R.read_cdl(home/files["cdl"], j["cell"])[0]):
            summary["result"] = "lef_mismatch"
        else:
            summary.update(result="artifact" if summary["rc"] is None else "eligible", rank=list(R.packing_rank(j)))
    except (ValueError, RuntimeError, TimeoutError) as exc:
        summary.update(result="readback_error", error=str(exc))
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, previous)
    return summary


def import_runs(db, home, items, workers):
    for exp in {k for k, _, _ in items}:
        if (get(db, exp) or {}).get("kind") != "experiment":
            raise ValueError(f"unknown experiment {exp}")
    stats = Counter()
    if not items:
        raise ValueError("no status.json found")
    with ProcessPoolExecutor(max_workers=workers) as pool:
        results = pool.map(read_run, [(home, p) for _, _, p in items], chunksize=2)
        for (exp, source, _), (info, trials) in zip(items, results):
            key, created = save_run(db, exp, source, info, trials)
            stats[info["result"] if created else "unchanged"] += 1
            if len(items) == 1:
                print(key)
    return dict(stats)
