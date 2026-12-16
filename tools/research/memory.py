#!/usr/bin/env python3
"""T7Gen research CLI. Read docs/research/README.md for the data contract."""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re
import sqlite3
import sys
import uuid
from ingest import import_runs, read_run
from ledger import (DOC, STATES, archive, connect, default_home, digest, encode,
                    get, put, save_run, write)


def parser():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--home", type=Path, help="isolated data directory")
    cmd = p.add_subparsers(dest="cmd", required=True)
    for name in ("status", "pending"):
        cmd.add_parser(name)
    cmd.add_parser("audit").add_argument("--baseline", action="store_true",
        help="also require the complete December 2026 migration")
    f = cmd.add_parser("show")
    f.add_argument("id")
    f.add_argument("--history", action="store_true")
    f = cmd.add_parser("evidence")
    f.add_argument("key")
    f = cmd.add_parser("search")
    f.add_argument("term")
    f.add_argument("--limit", type=int, default=30)
    for name in ("task", "experiment", "update"):
        f = cmd.add_parser(name)
        if name == "update":
            f.add_argument("id")
            f.add_argument("--rev", required=True, type=int)
        else:
            f.add_argument("--id")
            f.add_argument("--title", required=True)
        if name == "experiment":
            f.add_argument("--task")
            f.add_argument("--plan", type=Path, help="JSON experiment inputs for duplicate detection")
            f.add_argument("--repeat-of", help="cite a previous completed matching plan")
        f.add_argument("--note", required=True)
        f.add_argument("--owner", required=True)
        f.add_argument("--state")
        f.add_argument("--scope", action="append")
        f.add_argument("--evidence")
    f = cmd.add_parser("import")
    f.add_argument("experiment")
    f.add_argument("path", type=Path)
    f.add_argument("--workers", type=int, default=2)
    f = cmd.add_parser("artifact")
    f.add_argument("experiment")
    f.add_argument("path", type=Path)
    f.add_argument("--rows", required=True, type=int)
    f.add_argument("--cap", required=True, type=int)
    f = cmd.add_parser("attach")
    f.add_argument("id")
    f.add_argument("name")
    f.add_argument("file", type=Path)
    for name in ("best", "near", "runs"):
        f = cmd.add_parser(name)
        for field in ("devices", "rows", "cpp", "cap"):
            f.add_argument("--"+field, type=int)
        for field in ("cdl", "experiment", "source", "binary", "cell"):
            f.add_argument("--"+field)
        f.add_argument("--limit", type=int)
        if name == "near":
            f.add_argument("--missing", type=int)
        if name == "best":
            f.add_argument("--artifacts", action="store_true")
            f.add_argument("--strict", action="store_true")
            f.add_argument("--isolated-fill", action="store_true",
                           help="exclude FILL3 with contacted poly after CPO cuts (requires KLayout)")
            f.add_argument("--across-rows", action="store_true")
            f.add_argument("--all", action="store_true")
    f = cmd.add_parser("compare")
    f.add_argument("left")
    f.add_argument("right")
    f = cmd.add_parser("backup")
    f.add_argument("destination", type=Path)
    f = cmd.add_parser("restore", help="restore archived logs and snapshots without overwriting files")
    f.add_argument("target", help="run ID, original file or directory under the ledger work directory")
    return p


def display(obj):
    print(json.dumps(obj, indent=2, ensure_ascii=False))


def entries(db):
    for row in db.execute("SELECT body FROM entries ORDER BY kind DESC,id"):
        yield json.loads(row[0])


# A display name can change, but the baseline still pins both the original
# evidence key (SHA-256 of its UTF-8 bytes) and the object in sources.tsv.
DOCUMENT_KEYS = {
    "R00/workspace/docs/T7DRC.md": "15307d52f2e20ba303a6b313e24d55bcffc897654293a7c2db075ac8a349687e",
}


def archived_documents(db):
    names = {digest(name.encode()): name for name, in db.execute(
        "SELECT name FROM evidence WHERE name LIKE 'R00/workspace/docs/%'")}
    return {key: names.get(checksum) for key, checksum in DOCUMENT_KEYS.items()}


def display_names(db):
    names = {"MGen": "T7Gen"}
    for current, original in archived_documents(db).items():
        if original:
            names[Path(original).stem] = Path(current).stem
    return names


def current_names(text, names):
    # Keep file names, paths and record IDs literal. Raw events remain available via show.
    return re.sub(r"(?<![\w./-])\w+(?![\w/-]|\.\w)",
                  lambda m: names.get(m[0], m[0]), text, flags=re.ASCII)


def describe(item, names):
    return " ".join([item["id"], "v"+str(item["rev"]), item["state"], item.get("owner",""),
                     current_names(item["title"], names), current_names(item["note"], names)])


def change(db, args):
    with write(db):
        if not args.owner.strip():
            raise ValueError("owner required")
        if args.cmd == "update":
            item = get(db, args.id)
            if not item:
                raise ValueError("unknown ID")
        else:
            item = dict(id=args.id or args.cmd[0].upper()+"-"+uuid.uuid4().hex,
                        title=args.title, kind=args.cmd, state="planned")
            if args.cmd == "experiment":
                item["task"] = args.task
                if args.repeat_of and not args.plan:
                    raise ValueError("--repeat-of requires --plan")
                if args.plan:
                    plan = json.loads(args.plan.read_text())
                    required = {"binary", "cdl", "config", "budget", "seeds", "environment"}
                    if not isinstance(plan, dict) or not required <= plan.keys():
                        raise ValueError("plan requires " + ", ".join(sorted(required)))
                    fingerprint = digest(encode(plan).encode())
                    matches = {i["id"]:i for i in entries(db) if i.get("fingerprint")==fingerprint}
                    if args.repeat_of and args.repeat_of not in matches:
                        raise ValueError("incorrect repeat reference")
                    if matches and (not args.repeat_of or any(
                            i["state"] in ("running","planned") for i in matches.values())):
                        raise ValueError("duplicate plan, check " + ", ".join(matches))
                    item.update(plan=plan, fingerprint=fingerprint, repeat_of=args.repeat_of)
        if args.state in ("done","integrated","validated","rejected") and not args.evidence:
            raise ValueError("cite evidence for this decision")
        for field in ("state", "note", "owner", "scope", "evidence"):
            if getattr(args, field) is not None:
                item[field] = getattr(args, field)
        item = put(db, item, getattr(args, "rev", None))
    display(item)


def runs(db):
    for row in db.execute("SELECT * FROM runs ORDER BY id"):
        yield dict(json.loads(row["meta"]), id=row["id"], experiment=row["experiment"],
                   source=row["source"])


def select_runs(db, args):
    for r in runs(db):
        if any(getattr(args,k) is not None and getattr(args,k) != r.get(k)
               for k in ("devices","rows","cap","cell","experiment")):
            continue
        if args.source and args.source not in r["source"]:
            continue
        if any(getattr(args,k) and not (r.get(k) or "").startswith(getattr(args,k))
               for k in ("cdl","binary")):
            continue
        if args.cmd != "near" and args.cpp and args.cpp != r.get("cpp"):
            continue
        yield r


def winners(records, strict=False, across=False, all_results=False, artifacts=False):
    best = {}
    for r in records:
        if r["result"] != ("artifact" if artifacts else "eligible") or (strict and not r["strict"]):
            continue
        key = (r["cdl"], r["cap"], 0 if across else r["rows"], r["id"] if all_results else "")
        if key not in best or (r["rank"],r["id"]) < (best[key]["rank"],best[key]["id"]):
            best[key] = r
    return sorted(best.values(), key=lambda r:(r["cell"],r["cap"],r["rows"],r["rank"]))


def tabulate(db, args, home):
    out = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
    selected = list(select_runs(db, args))
    if args.cmd == "near":
        matched = {r["id"]:r for r in selected}
        out.writerow("run case rows cpp trial phase jobs missing nets log_line".split())
        query = """SELECT * FROM near WHERE (? IS NULL OR cpp=?) AND (? IS NULL OR missing<=?)
                   ORDER BY missing,cpp,run,trial"""
        n = 0
        for t in db.execute(query, (args.cpp,args.cpp,args.missing,args.missing)):
            if t["run"] in matched:
                r = matched[t["run"]]
                out.writerow([t["run"],r["source"],r["rows"],t["cpp"],t["trial"],t["phase"],
                              t["jobs"],t["missing"],t["nets"],t["line"]])
                n += 1
                if n >= (args.limit or 20):
                    break
        return
    if args.cmd == "best":
        if args.isolated_fill:
            from fill_screen import screened
            selected = screened(home, selected, args.artifacts, args.strict)
        selected = winners(selected,args.strict,args.across_rows,args.all,args.artifacts)
    out.writerow("id experiment source result cell devices cap rows cpp area weighted_nm vias floating cdl_sha256".split())
    for r in selected[:args.limit]:
        out.writerow([r.get(k) for k in ("id","experiment","source","result","cell","devices","cap","rows","cpp")]
                     + r.get("rank", [None]*3)[:3] + [r.get("floating"),r["cdl"]])


def show(db, home, args):
    item = get(db, args.id)
    if item:
        if args.history:
            display([json.loads(x[0]) for x in db.execute(
                "SELECT body FROM events WHERE id=? ORDER BY rev",(args.id,))])
        else:
            item["evidence_files"] = {n:str(home/f) for n,f in db.execute(
                "SELECT * FROM evidence WHERE instr(name,?)=1",(args.id+"/",))}
            display(item)
        return
    r = next((x for x in runs(db) if x["id"] == args.id), None)
    if not r:
        raise ValueError("unknown ID")
    r["files"] = {k:str(home/f) for k,f in r["files"].items()}
    display(r)


def search(db, args):
    names = display_names(db)
    term = args.term.casefold()
    aliases = {old.casefold(): new.casefold() for old, new in names.items()}
    alias = aliases.get(term, current_names(args.term, names).casefold())

    def matches(line):
        folded = line.casefold()
        return term in folded or alias in folded

    count = 0
    def lines():
        for i in entries(db):
            yield describe(i, names) + (" " + i["fingerprint"] if "fingerprint" in i else "")
        for event in db.execute("SELECT body FROM events ORDER BY stamp DESC"):
            item = json.loads(event[0])
            if get(db,item["id"])["rev"] != item["rev"]:
                yield "history " + describe(item, names)
        for p in sorted(DOC.rglob("*.md")):
            for num,line in enumerate(p.read_text().splitlines(),1):
                if matches(line):
                    yield f"{p.relative_to(DOC)}:{num} {line}"
        for row in db.execute("SELECT name FROM evidence ORDER BY name"):
            yield row[0]
        for r in runs(db):
            yield f"{r['id']} {r['source']} {r.get('cell','')} {r['result']} {r['cdl']}"
    for line in lines():
        if matches(line):
            print(line)
            count += 1
            if count >= args.limit:
                break


def audit(db, home, baseline=False):
    errors, blobs = [], set()
    for row in db.execute("PRAGMA integrity_check"):
        if row[0] != "ok":
            errors.append(row[0])
    errors.extend(str(tuple(r)) for r in db.execute("PRAGMA foreign_key_check"))
    for row in db.execute("SELECT * FROM entries"):
        i = json.loads(row["body"])
        if "plan" in i and digest(encode(i["plan"]).encode()) != i.get("fingerprint"):
            errors.append(i["id"]+" invalid plan")
        if any(row[k] != i.get(k,"") for k in ("kind","id","rev","state","owner")):
            errors.append(row["id"]+" mismatched fields")
        versions = list(db.execute("SELECT rev,body FROM events WHERE id=? ORDER BY rev",(i["id"],)))
        if ([x[0] for x in versions] != list(range(1,i["rev"]+1))
                or json.loads(versions[-1][1]) != i or i["state"] not in STATES[i["kind"]]):
            errors.append(i["id"])
    for key, exp, source, meta, checksum in db.execute("SELECT * FROM runs"):
        info = json.loads(meta)
        trials = [list(t)[1:] for t in db.execute("SELECT * FROM near WHERE run=? ORDER BY trial",(key,))]
        if (checksum != digest(encode([exp,source,info,trials]).encode())
                or key != "run-"+checksum[:24]):
            errors.append(key)
        blobs.update(info["files"].values())
        if info["result"] == "eligible" and (info["rc"] or not info.get("rank")
                or not {"cdl","gds","lef","readback"} <= info["files"].keys()):
            errors.append(key+" invalid eligibility")
    for name,path in db.execute("SELECT * FROM evidence"):
        if not get(db,name.split("/")[0]):
            errors.append(name+" orphan")
        blobs.add(path)
    if baseline:
        catalog = DOC / "catalog"
        sources = dict(db.execute("SELECT name,file FROM evidence"))
        documents = archived_documents(db)
        with (catalog/"sources.tsv").open() as f:
            for row in csv.DictReader(f, delimiter="\t"):
                key = documents.get(row["key"], row["key"])
                if Path(sources.get(key, "")).stem != row["sha256"]:
                    errors.append(row["key"]+" missing or replaced")
        expected = set((catalog/"migration.ids").read_text().splitlines())
        actual = {row[0] for row in db.execute("SELECT id FROM runs")}
        errors.extend(sorted(expected - actual))
        for item in json.loads((catalog/"seed.json").read_text()):
            if not get(db,item["id"]):
                errors.append(item["id"]+" missing")
    for path in sorted(blobs):
        file = home/path
        if not file.resolve().is_relative_to((home/"objects").resolve()) or not file.is_file() or digest(file.read_bytes()) != file.name.split(".")[0]:
            errors.append(path)
    print(f"checked {len(blobs)} objects, {len(errors)} errors")
    if errors:
        raise ValueError(str(errors[:15]))


def main():
    args = parser().parse_args()
    home = args.home.resolve() if args.home else default_home()
    if args.cmd in ("audit","backup","restore") and not (home/"memory.sqlite3").is_file():
        raise ValueError("missing ledger")
    db = connect(home)
    if not db.execute("SELECT 1 FROM runs LIMIT 1").fetchone():
        print("No local runs. Showing seed records only. See docs/research/README.md", file=sys.stderr)
    if args.cmd in ("task","experiment","update"):
        change(db, args)
    elif args.cmd == "show":
        show(db, home, args)
    elif args.cmd in ("status","pending"):
        print(home)
        names = display_names(db)
        for i in entries(db):
            if ((i["kind"] == "task" and args.cmd == "status")
                    or i["state"] == "running" or (args.cmd == "pending" and i["state"]
                    in ("paused","planned","blocked","promising","inconclusive"))):
                print(describe(i, names), ",".join(i.get("scope",[])) if i["state"]=="running" else "")
        print("runs",dict(Counter(r["result"] for r in runs(db))),
              "diagnostic trials",db.execute("SELECT count(*) FROM near").fetchone()[0])
    elif args.cmd == "evidence":
        key = archived_documents(db).get(args.key) or args.key
        row = db.execute("SELECT file FROM evidence WHERE name=?", (key,)).fetchone()
        if not row:
            raise ValueError("unknown evidence ID")
        print(home/row[0])
    elif args.cmd == "import":
        path = args.path.resolve()
        items = [(args.experiment,str(p.parent),p.parent) for p in sorted(path.rglob("status.json"))]
        display(import_runs(db, home, items, args.workers))
    elif args.cmd == "artifact":
        path = args.path.resolve()
        result, trials = read_run((home,path,args.rows,args.cap))
        print(save_run(db,args.experiment,str(path),result,trials)[0], result["result"])
    elif args.cmd == "attach":
        if not get(db,args.id) or "/" in args.name:
            raise ValueError("unknown entry or invalid name")
        f = archive(home,args.file.read_bytes(),"blob")
        with write(db):
            db.execute("INSERT INTO evidence VALUES(?,?)",(args.id+"/"+args.name,f))
        print(home/f)
    elif args.cmd in ("runs","best","near"):
        tabulate(db,args,home)
    elif args.cmd == "compare":
        by_id = {r["id"]:r for r in runs(db)}
        l,r = by_id[args.left],by_id[args.right]
        if l["result"] != r["result"] or l["cdl"] != r["cdl"] or l["cap"] != r["cap"] or not l.get("rank") or not r.get("rank"):
            raise ValueError("requires eligible results, identical CDL and metal cap")
        display(dict(winner="tie" if l["rank"]==r["rank"] else min((l,r),key=lambda i:i["rank"])["id"],
                     left=l["rank"],right=r["rank"],delta_area_metal_vias=[b-a for a,b in zip(l["rank"][:3],r["rank"])]))
    elif args.cmd == "search":
        search(db,args)
    elif args.cmd == "restore":
        from restore import restore
        print(restore(db, home, args.target))
    elif args.cmd == "backup":
        import shutil
        dest = args.destination.resolve()
        if dest.is_relative_to(home):
            raise ValueError("use a new directory outside the live store")
        dest.mkdir(mode=0o700, parents=True)
        copy = sqlite3.connect(dest/"memory.sqlite3")
        db.backup(copy)
        copy.row_factory = sqlite3.Row
        if (home/"objects").exists():
            shutil.copytree(home/"objects",dest/"objects",ignore=shutil.ignore_patterns("tmp*"))
        audit(copy,dest)
    else:
        db.execute("BEGIN")
        audit(db,home,args.baseline)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, sqlite3.Error, IndexError, TypeError) as e:
        sys.exit(f"memory: {e}")
