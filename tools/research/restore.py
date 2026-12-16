"""Restore original work files from indexed ledger evidence, including a backup."""
import gzip
import io
import json
import os
from pathlib import Path
import tempfile
import zipfile
import zlib

from ledger import digest


def checked_object(home, name):
    path = home/name
    if not path.resolve().is_relative_to((home/"objects").resolve()):
        raise ValueError(f"invalid object path {name}")
    data = path.read_bytes()
    if digest(data) != path.name.split(".")[0]:
        raise ValueError(f"damaged object {name}")
    return data


def publish(root, record, data):
    name, checksum, size, mode, mtime = record[:5]
    if len(data) != size or digest(data) != checksum:
        raise ValueError(f"content mismatch {name}")
    path = root/name
    if path.is_symlink() or not path.resolve().is_relative_to(root) or path.resolve() != path:
        raise ValueError(f"unsafe restore path {name}")
    if path.exists():
        if not path.is_file() or digest(path.read_bytes()) != checksum:
            raise ValueError(f"refusing to overwrite {path}")
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent) as tmp:
        tmp.write(data)
        tmp.flush()
        os.fchmod(tmp.fileno(), mode & 0o777)
        os.utime(tmp.name, ns=(mtime, mtime))
        os.fsync(tmp.fileno())
        os.link(tmp.name, path)


def restore(db, home, target):
    root = home.resolve()/"work"
    run = target.startswith("run-") and "/" not in target
    if not run:
        path = Path(os.path.abspath(target))
        prefix = path.relative_to(root).as_posix()
    found = False
    indexes = db.execute("SELECT file FROM evidence WHERE name LIKE '%/work-index-v1.json.gz'")
    try:
        for (name,) in indexes:
            index = json.loads(gzip.decompress(checked_object(home, name)))
            if index["version"] != 1:
                raise ValueError("unknown work archive format")
            for group in index["groups"]:
                if run and group.get("run") != target:
                    continue
                records = group["files"] + group.get("inputs", [])
                if not run:
                    records = [r for r in records if prefix == "." or r[0] == prefix
                               or r[0].startswith(prefix + "/")]
                if not records:
                    continue
                data = checked_object(home, group["object"])
                if group["sidecar"].endswith(".zip"):
                    with zipfile.ZipFile(io.BytesIO(data)) as pack:
                        for record in records:
                            publish(root, record, pack.read(Path(record[0]).name))
                    directory = Path(group["sidecar"]).parent.parent
                else:
                    record, = records
                    publish(root, record, gzip.decompress(data))
                    directory = Path(record[0]).parent
                if run:
                    path = root/directory
                found = True
    except (EOFError, zipfile.BadZipFile, zlib.error) as exc:
        raise ValueError("damaged work archive") from exc
    if not found:
        raise ValueError(f"no archived files for {target}")
    return path
