"""Local, worktree-shared research ledger. No generator dependency."""
import contextlib
import datetime as dt
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile
import uuid

ROOT = Path(__file__).resolve().parents[2]
DOC = ROOT / "docs/research"
STATES = {"task": "planned running blocked paused done cancelled".split(),
          "experiment": "planned running blocked promising inconclusive validated integrated rejected superseded".split()}


def default_home():
    path = os.getenv("T7GEN_RESEARCH_HOME", os.getenv("MGEN_RESEARCH_HOME"))
    if path:
        if not Path(path).is_absolute():
            raise ValueError("T7GEN_RESEARCH_HOME must be absolute")
        return Path(path)
    git = subprocess.run(["git", "rev-parse", "--git-common-dir"], cwd=ROOT,
                         text=True, capture_output=True)
    parent = (ROOT / git.stdout.strip()).resolve().parent if not git.returncode else ROOT
    return parent / "research_data"


def now():
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds")


def encode(obj):
    return json.dumps(obj, sort_keys=True, ensure_ascii=False, separators=(",", ":"))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def archive(home, data, suffix):
    """Publish a complete immutable blob, even when two imports race."""
    if suffix == "log.gz":
        data = gzip.compress(data, compresslevel=2, mtime=0)
    key = digest(data)
    rel = Path("objects") / key[:2] / (key + "." + suffix)
    path = home / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
            tmp.write(data)
            tmp.flush()
            os.fsync(tmp.fileno())
        try:
            os.link(tmp.name, path)
        except FileExistsError:
            pass
        finally:
            os.unlink(tmp.name)
    if digest(path.read_bytes()) != key:
        raise ValueError(f"damaged object {path}")
    return str(rel)


def connect(home):
    home.mkdir(parents=True, exist_ok=True, mode=0o700)
    db = sqlite3.connect(home / "memory.sqlite3", timeout=60, isolation_level=None)
    db.row_factory = sqlite3.Row
    db.execute("PRAGMA foreign_keys=ON")
    db.executescript("""
      CREATE TABLE IF NOT EXISTS entries(
        id TEXT PRIMARY KEY, kind TEXT NOT NULL, rev INTEGER NOT NULL,
        state TEXT NOT NULL, owner TEXT NOT NULL, body TEXT NOT NULL);
      CREATE TABLE IF NOT EXISTS events(
        id TEXT REFERENCES entries(id), rev INTEGER, stamp TEXT NOT NULL,
        body TEXT NOT NULL, PRIMARY KEY(id,rev));
      CREATE TABLE IF NOT EXISTS runs(
        id TEXT PRIMARY KEY, experiment TEXT NOT NULL REFERENCES entries(id),
        source TEXT NOT NULL, meta TEXT NOT NULL, checksum TEXT NOT NULL);
      CREATE TABLE IF NOT EXISTS near(
        run TEXT REFERENCES runs(id), trial INTEGER, phase TEXT, source TEXT,
        cpp INTEGER, jobs INTEGER, missing INTEGER, nets TEXT, line INTEGER,
        PRIMARY KEY(run,trial));
      CREATE INDEX IF NOT EXISTS nearest ON near(cpp,missing);
      CREATE TABLE IF NOT EXISTS evidence(
        name TEXT PRIMARY KEY, file TEXT NOT NULL);
    """)
    if not db.execute("SELECT 1 FROM entries LIMIT 1").fetchone():
        with write(db):
            for item in json.loads((DOC / "catalog/seed.json").read_text()):
                if not get(db, item["id"]):
                    put(db, item)
    return db


@contextlib.contextmanager
def write(db):
    db.execute("BEGIN IMMEDIATE")
    try:
        yield
        db.commit()
    except BaseException:
        db.rollback()
        raise


def get(db, key):
    row = db.execute("SELECT body FROM entries WHERE id=?", (key,)).fetchone()
    return json.loads(row[0]) if row else None


def overlaps(a, b):
    return a == b or a.startswith(b + "/") or b.startswith(a + "/")


def put(db, item, revision=None):
    """Called under BEGIN IMMEDIATE. The caller never silently overwrites a claim."""
    key, kind, state = item["id"], item["kind"], item["state"]
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,99}", key) or state not in STATES[kind]:
        raise ValueError("invalid ID or state")
    old = get(db, key)
    if (old and old["rev"] != revision) or (not old and revision is not None):
        raise ValueError("conflicting ID or stale revision, reload with show")
    if old and old["kind"] != kind:
        raise ValueError("kind cannot change")
    if old and old["state"] == "running" and old["owner"] != item.get("owner"):
        raise ValueError(f"claimed by {old['owner']}")
    parent = item.get("task")
    if parent and (kind != "experiment" or (get(db, parent) or {}).get("kind") != "task"):
        raise ValueError("unknown parent task")
    if not item["title"].strip() or not item["note"].strip():
        raise ValueError("title and checkpoint required")
    if state == "running":
        if not item.get("owner", "").strip() or not item.get("scope"):
            raise ValueError("running requires owner and exclusive scope(s)")
        for scope in item["scope"]:
            if not re.fullmatch(r"[\w.-]+(?:/[\w.-]+)*", scope) or any(
                    p in (".", "..") for p in scope.split("/")):
                raise ValueError("use canonical relative scopes")
        for row in db.execute("SELECT body FROM entries WHERE state='running' AND id<>?", (key,)):
            other = json.loads(row[0])
            if other["owner"] != item["owner"] and any(
                    overlaps(a, b) for a in item["scope"] for b in other["scope"]):
                raise ValueError(f"scope claimed by {other['id']} / {other['owner']}")
    if state in ("done", "validated", "integrated", "rejected") and not item.get("evidence"):
        raise ValueError("evidence required")
    item.update(rev=(revision or 0) + 1, updated=now())
    body = encode(item)
    db.execute("""INSERT INTO entries VALUES(?,?,?,?,?,?)
        ON CONFLICT(id) DO UPDATE SET rev=excluded.rev,state=excluded.state,
        owner=excluded.owner,body=excluded.body""",
               (key, kind, item["rev"], state, item.get("owner", ""), body))
    db.execute("INSERT INTO events VALUES(?,?,?,?)", (key, item["rev"], item["updated"], body))
    return item


def save_run(db, experiment, source, info, trials):
    if (get(db, experiment) or {}).get("kind") != "experiment":
        raise ValueError(f"register experiment {experiment} first")
    body = encode(info)
    checksum = digest(encode([experiment, source, info, trials]).encode())
    key = "run-" + checksum[:24]
    with write(db):
        res = db.execute("INSERT OR IGNORE INTO runs VALUES(?,?,?,?,?)",
                         (key, experiment, source, body, checksum))
        if res.rowcount:
            db.executemany("INSERT INTO near VALUES(?,?,?,?,?,?,?,?,?)",
                           [(key, *t) for t in trials])
    return key, bool(res.rowcount)
