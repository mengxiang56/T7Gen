"""Shared recording and H240 route diagnostics for the three sweep drivers."""
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import time


STAGES = {"route-result": "screen", "feedback-route": "feedback", "deep-route": "deep"}
MARKER = re.compile(r"\b(layout-best|native-layout|route-result|feedback-route|deep-route|access accepted|cell-budget) ")
PAIRS = re.compile(r"(\w+)=([^\s]*)")
TIME = re.compile(r"^\s*([0-9]+(?:\.[0-9]*)?(?:[eE][+-]?[0-9]+)?)\s+")
SINGLE_PATHS = ("H240 stack trails", "H240 paired diffusion", "H240 paired trail cover",
                "H240 connected channel", "H240 subset placement", "H240 width search",
                "H240 viable width", "H240 verified single row", "H240 footprint")


def _rank(record):
    # A task can split or merge between placements. Keep the denominator and
    # count every positive-job result, including attempts rejected at access.
    return record["disconnected"], -record["connected"]


def parse_log(log_path: Path) -> dict:
    """Summarize observed attempts. Only 'access accepted' proves publication here."""
    text = log_path.read_text(errors="replace")
    stages = {k: dict(attempts=0, empty=0, full_hits=0, best=None) for k in STAGES.values()}
    layouts, accepted, budget = {}, [], {}
    improvements = []
    feedback = dict(improved=0, same=0, worse=0, changed_jobs=0, accepted=0,
                    side_steps=text.count("feedback-side-step trial="),
                    replays=text.count("feedback-replay trial="))
    malformed = 0
    for number, line in enumerate(text.splitlines(), 1):
        # Associate interleaved workers via trial, never the nearest layout.
        markers = list(MARKER.finditer(line))
        for pos, match in enumerate(markers):
            label = match[1]
            tail = line[match.end():markers[pos + 1].start() if pos + 1 < len(markers) else None]
            fields = dict(PAIRS.findall(tail))
            timestamp = TIME.match(line)
            event = {"line": number, "wall_s": float(timestamp[1]) if timestamp else None}
            if label == "access accepted":
                if tail.strip():
                    candidate = tail.split()[0]
                    published = dict(event, id=candidate)
                    method = re.match(r"(native|deep|feedback)-(\d+)-(\d+)", candidate)
                    if method:
                        trial = int(method[2])
                        published.update(method=method[1], trial=trial, source=layouts.get(trial, {}).get("source"))
                        # The feedback ID encodes step and option instead of variant.
                        if method[1] != "feedback":
                            published["variant"] = int(method[3])
                    accepted.append(published)
                continue
            if label == "cell-budget":
                budget = fields
                continue
            try:
                if label == "layout-best":
                    if "elapsed_ms" in fields:
                        event["wall_s"] = int(fields["elapsed_ms"]) / 1000
                    event.update(id=fields["candidate"], width_cpp=int(fields["printed_cpp"]),
                                 row_cpp=int(fields["row_cpp"]), vias=int(fields["vias"]))
                    for key in ("m1_nm", "upper_nm"):
                        if key in fields:
                            event[key] = float(fields[key])
                    improvements.append(event)
                    continue
                trial = int(fields["trial"])
                if label == "native-layout":
                    layouts[trial] = {"source": fields.get("source"),
                                      "width_cpp": int(fields["printed_cpp"]) if "printed_cpp" in fields else None,
                                      "wall_s": event["wall_s"]}
                    continue
                stage = STAGES[label]
                jobs, disc = int(fields["jobs"]), int(fields["disconnected"])
                if not 0 <= disc <= jobs:
                    raise ValueError("invalid number of missing jobs")
                event.update(stage=stage, trial=trial, variant=int(fields["variant"]),
                             jobs=jobs, disconnected=disc, connected=jobs-disc)
                for key in ("step", "option", "accepted", "prior_missing", "prior_jobs", "inherited"):
                    if key in fields:
                        event[key] = int(fields[key])
                if "seconds" in fields:
                    event["seconds"] = float(fields["seconds"])
                if "missing" in fields:
                    event["missing"] = [s for s in fields["missing"].split(",") if s]
                layout = layouts.get(trial, {})
                event["source"] = fields.get("source", layout.get("source"))
                event["width_cpp"] = int(fields["width_cpp"]) if "width_cpp" in fields else layout.get("width_cpp")
            except (ValueError, KeyError):
                malformed += 1
                continue
            stats = stages[stage]
            if not jobs:
                stats["empty"] += 1
                continue
            stats["attempts"] += 1
            stats["full_hits"] += int(disc == 0)
            if stage == "feedback":
                if "prior_missing" in event:
                    change = disc - event["prior_missing"]
                    feedback["improved" if change < 0 else "worse" if change > 0 else "same"] += 1
                feedback["changed_jobs"] += int(event.get("prior_jobs", jobs) != jobs)
                feedback["accepted"] += int(event.get("accepted") == 1)
            if stats["best"] is None or _rank(event) < _rank(stats["best"]):
                stats["best"] = event
    best = min((s["best"] for s in stages.values() if s["best"]), key=_rank, default=None)
    widths = {}
    for layout in layouts.values():
        width = layout["width_cpp"]
        if width is not None:
            counts = widths.setdefault(str(width), dict(trials=0, first_wall_s=layout["wall_s"]))
            counts["trials"] += 1
    return {
        "trials": len(layouts),
        "best_connected": f"{best['connected']}/{best['jobs']}" if best else "-",
        "best_missing": best["disconnected"] if best else None,
        "best": best,
        "full_hits": sum(s["full_hits"] for s in stages.values()),
        "stages": stages,
        "feedback": feedback,
        "improvements": improvements,
        "access_accepted": accepted,
        "first_access_wall_s": accepted[0]["wall_s"] if accepted else None,
        "access_rejects": text.count("access rejected"),
        "draw_rejects": len(re.findall(r"draw_devices .*failed=", text)),
        "reject_reasons": dict(Counter(re.findall(r"(?:metal|access) rejected \S+ predicate=(\S+)", text))),
        "malformed": malformed,
        "observed_budget": budget,
        "layout_sources": dict(Counter(v["source"] or "unknown" for v in layouts.values())),
        "printed_widths_cpp": widths,
        "single_paths": [name for name in SINGLE_PATHS if name + ":" in text],
    }


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run_generator(generator, directory, config, env, log_name, index=0):
    """Record launch inputs before starting. Return wall time, output hashes and diagnostics."""
    generator = generator.resolve(strict=True)
    # Explicit archived executables read the original names. Keep their
    # launch records accurate even when --seed overrides the inherited seed.
    if generator.name in ("MGen", "StdGen", "stdgen-rebuilt"):
        env = env.copy()
        for key, value in list(env.items()):
            if key.startswith("T7GEN_"):
                suffix = key.removeprefix("T7GEN_")
                prefix = "MGEN_" if suffix in ("SNAPSHOT_DIR", "RECHECK", "RETRY_MS") else "STDGEN_"
                env[prefix + suffix] = value
    cfg = directory / "config.json"
    cfg.write_text(json.dumps(config, indent=2) + "\n")
    paths = config["paths"]
    runtime = {str(p.relative_to(generator.parent)): sha256(p)
               for p in sorted((generator.parent / "h240_lef").rglob("*.py"))}
    cmd = [str(generator), cfg.name, str(index)]
    if shutil.which("stdbuf"):
        cmd = ["stdbuf", "-oL", "-eL", *cmd]
    launch = dict(started_utc=datetime.now(timezone.utc).isoformat(), command=cmd,
                  generator_sha256=sha256(generator), runtime_sha256=runtime,
                  config_sha256=sha256(cfg), cdl_sha256=sha256(directory / paths["cdlPath"]),
                  fixed_sha256={k: sha256(directory / paths[k]) for k in ("h240FixedDevices", "h240FixedCpo")
                                if paths.get(k)},
                  environment={k: v for k, v in env.items() if k.startswith(("T7GEN_", "STDGEN_", "MGEN_", "H240_"))})
    (directory / "run.json").write_text(json.dumps(launch, indent=2) + "\n")
    # T7Gen has a watchdog covering search and publication.
    # Killing it at H240_SECONDS would also interrupt the normal unwind.
    start = time.monotonic()
    log_path = directory / log_name
    with log_path.open("wb") as log, subprocess.Popen(
            cmd, cwd=directory, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        for line in proc.stdout:
            log.write(f"{time.monotonic()-start:.6f}\t".encode() + line)
        rc = proc.wait()
    result = dict(returncode=rc, wall_s=round(time.monotonic()-start, 3),
                  launch_sha256=sha256(directory / "run.json"), log_sha256=sha256(log_path),
                  artifacts_sha256={p.name: sha256(p) for p in sorted((directory / "gds").iterdir())
                                    if p.is_file() and p.suffix in (".gds2", ".lef", ".candidates", ".device-rows")},
                  log=parse_log(log_path))
    (directory / "generation.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
