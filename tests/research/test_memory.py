"""Run with python3 -B -m unittest discover -s tests/research."""
from concurrent.futures import ThreadPoolExecutor
import gzip
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

TOOLS = Path(__file__).resolve().parents[2]/"tools/research"
sys.path.insert(0, str(TOOLS))
import ingest
import memory
from ledger import archive, connect, digest


class Memory(unittest.TestCase):
    def test_fill_screen(self):
        try:
            import klayout.db as db
        except ImportError:
            self.skipTest("optional KLayout check")
        from fill_screen import contacted_sites
        layout = db.Layout()
        layout.dbu = 0.0005
        cell = layout.create_cell("fixture")
        cell.shapes(layout.layer(6, 0)).insert(db.Box(49, 64, 293, 140))
        cell.shapes(layout.layer(17, 0)).insert(db.Box(49, 0, 65, 600))
        cell.shapes(layout.layer(84, 2)).insert(db.Box(37, 490, 77, 530))
        sites = [dict(x_nm=85.5, y_nm=51)]
        path = self.path / "screen.gds"
        layout.write(str(path))
        self.assertEqual(contacted_sites(path, sites), [(171, 102)])
        cell.shapes(layout.layer(17, 11)).insert(db.Box(0, 460, 114, 480))
        layout.write(str(path))
        self.assertEqual(contacted_sites(path, sites), [])

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name)
        self.home = self.path/"data"

    def runcli(self, *args, ok=True, home=None):
        result = subprocess.run([sys.executable,"-B",str(TOOLS/"memory.py"),"--home",
                                 str(home or self.home),*args], capture_output=True, text=True)
        if ok is not None:
            self.assertEqual(result.returncode == 0, ok, result.stdout+result.stderr)
        return result

    def create(self):
        self.runcli("experiment","--id","E1","--title","test","--task","R01",
                    "--owner","alice","--note","paired")

    def test_contention_history(self):
        self.create()
        def claim(owner):
            return self.runcli("update","E1","--rev","1","--state","running","--owner",owner,
                               "--scope","src/placement","--note","started",ok=None)
        with ThreadPoolExecutor(2) as pool:
            results = list(pool.map(claim,["alice","bob"]))
        self.assertEqual(sum(r.returncode == 0 for r in results),1)
        item = json.loads(self.runcli("show","E1").stdout)
        owner = item["owner"]
        self.runcli("task","--owner","third","--state","running","--scope","src/placement/x",
                    "--title","other","--note","conflict",ok=False)
        self.runcli("update","E1","--owner","third","--rev","2","--note","oops",ok=False)
        self.runcli("update","E1","--owner",owner,"--rev","1","--note","stale",ok=False)
        self.runcli("update","E1","--owner",owner,"--rev","2","--state","integrated",
                    "--note","no evidence",ok=False)
        self.runcli("update","E1","--owner",owner,"--rev","2","--state","promising","--note","open")
        self.assertEqual(len(json.loads(self.runcli("show","E1","--history").stdout)),3)
        self.assertIn("E1",self.runcli("pending").stdout)
        self.assertIn("paired",self.runcli("search","paired").stdout)

    def test_parallel_registration(self):
        def create(i):
            return self.runcli("task","--title","parallel","--owner",str(i),"--note","test").stdout
        with ThreadPoolExecutor(6) as pool:
            self.assertEqual(len({json.loads(s)["id"] for s in pool.map(create,range(12))}),12)
        self.runcli("audit")
        self.runcli("audit","--baseline",ok=False)

    def test_renamed_history(self):
        note = "MGen 生成，T7DRC 验收，E26-MGen-pair，/tmp/MGen"
        self.runcli("task", "--owner", "test", "--id", "test-legacy", "--title", "MGen", "--note", note)
        self.assertIn("T7Gen 生成，T7DRC 验收，E26-MGen-pair，/tmp/MGen", self.runcli("status").stdout)
        for term in ("T7DRC", "mgen", "T7Gen"):
            self.assertIn("test-legacy", self.runcli("search", term, "--limit", "100").stdout)
        self.assertEqual(json.loads(self.runcli("show", "test-legacy").stdout)["note"], note)

    def test_archived_document_identity(self):
        old = "R00/workspace/docs/Legacy.md"
        key = "R00/workspace/docs/T7DRC.md"
        db = connect(self.home)
        self.addCleanup(db.close)
        blob = archive(self.home, b"report", "blob")
        db.execute("INSERT INTO evidence VALUES (?,?)", (old, blob))
        catalog = self.path / "catalog"
        catalog.mkdir()
        (catalog / "migration.ids").write_text("")
        (catalog / "seed.json").write_text("[]")
        (catalog / "sources.tsv").write_text(f"key\tsha256\n{key}\t{digest(b'report')}\n")
        with patch("builtins.print"), patch.object(memory, "DOC", self.path), patch.object(
                memory, "DOCUMENT_KEYS", {key: digest(old.encode())}):
            names = memory.display_names(db)
            self.assertEqual(memory.current_names("Legacy 验收，E-Legacy，Legacy.md", names),
                             "T7DRC 验收，E-Legacy，Legacy.md")
            memory.audit(db, self.home, baseline=True)
            db.execute("UPDATE evidence SET file=?", (archive(self.home, b"other", "blob"),))
            with self.assertRaisesRegex(ValueError, "missing or replaced"):
                memory.audit(db, self.home, baseline=True)
            db.execute("UPDATE evidence SET name=?, file=?", (key, blob))
            with self.assertRaisesRegex(ValueError, "missing or replaced"):
                memory.audit(db, self.home, baseline=True)

    def test_seed_compatibility(self):
        (self.path/"cell.cdl").write_text("M0 dummy\n")
        (self.path/"config.json").write_text('{"para":{"NUM_ROWS":1}}')
        for env, seed in [({"STDGEN_SEED":"2"}, "2"), ({"T7GEN_SEED":"4","STDGEN_SEED":"2"}, "4")]:
            (self.path/"status.json").write_text(json.dumps(dict(rc=124, env=env)))
            summary, _ = ingest.read_run((self.home, self.path))
            self.assertEqual(summary["seed"], seed)

    def test_plan_deduplication(self):
        plan = dict(binary="bin", cdl="input", config="cfg", budget=60, seeds=[1],
                    environment={"threads":3})
        def create(owner):
            path = self.path/owner
            path.write_text(json.dumps(plan,sort_keys=owner=="alice"))
            return self.runcli("experiment","--owner",owner,"--id",owner,"--plan",path,
                               "--title","test","--note","fixed",ok=None)
        with ThreadPoolExecutor(2) as pool:
            results = list(pool.map(create,["alice","bob"]))
        self.assertEqual(sum(r.returncode == 0 for r in results),1)
        winner, = (json.loads(r.stdout) for r in results if r.returncode == 0)
        key = winner["id"]
        repeat = ("experiment","--owner","carol","--plan",self.path/key,
                  "--title","repeat","--note","verify","--repeat-of",key)
        self.runcli(*repeat,ok=False)
        self.runcli("update",key,"--owner",key,"--state","inconclusive","--rev","1",
                    "--note","no difference")
        self.runcli(*repeat)
        self.assertIn(key,self.runcli("search",winner["fingerprint"]).stdout)
        self.runcli("audit")

    def test_import(self):
        self.create()
        d = self.path/"input"
        (d/"gds").mkdir(parents=True)
        (d/"config.json").write_text('{"para":{"NUM_ROWS":8}}')
        (d/"cell.cdl").write_text("M0 dummy\n")
        (d/"status.json").write_text('{"rc":124}')
        (d/"gds/out.gds2").write_text("residual")
        (d/"native.log").write_text(
            "native-layout trial=40 source=tiles x printed_cpp=18 cap=M2\n"
            "route-result trial=40 variant=3 jobs=0 disconnected=0 missing=\n"
            "route-result trial=40 variant=3 jobs=54 disconnected=5 missing=a,b,c,d,e,\n"
            "deep-route trial=40 variant=3 jobs=54 disconnected=4 missing=a,b,c,d,\n")
        self.assertIn("failed",self.runcli("import","E1",d).stdout)
        self.assertIn("unchanged",self.runcli("import","E1",d).stdout)
        plain, packed = d/"native.log", d/"native.log.gz"
        original = plain.read_bytes()
        packed.write_bytes(gzip.compress(original))
        plain.unlink()
        self.assertIn("unchanged",self.runcli("import","E1",d).stdout)
        packed.write_bytes(b"broken")
        self.assertIn("unreadable compressed log",self.runcli("import","E1",d,ok=False).stderr)
        plain.write_bytes(original)
        self.assertIn("unchanged",self.runcli("import","E1",d).stdout)
        self.assertIn("a,b,c,d",self.runcli("near","--cpp","18","--missing","4").stdout)
        self.assertNotIn("run-",self.runcli("best").stdout)
        (d/"status.json").write_text('{"rc":0,"cdl":"stale"}')
        self.runcli("import","E1",d,ok=False)
        db = connect(self.home)
        db.execute("UPDATE near SET missing=1")
        db.close()
        self.runcli("audit",ok=False)

    def test_restore_work(self):
        self.create()
        db = connect(self.home)
        data = b'{"trial":1}\n'
        name = digest(data) + ".json"
        pack = self.path/"records.zip"
        with zipfile.ZipFile(pack, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr(name, data)
        def record(path, raw):
            return [path, digest(raw), len(raw), 0o600, 1234567890000000000]
        snap = "case/snapshots/" + name
        groups = [
            dict(run="run-test", sidecar="case/snapshots/records.zip",
                 object=archive(self.home, pack.read_bytes(), "blob"), files=[record(snap, data)]),
            dict(run="run-test", sidecar="case/native.log.gz",
                 object=archive(self.home, b"log", "log.gz"), files=[record("case/native.log", b"log")])]
        index = gzip.compress(json.dumps(dict(version=1, groups=groups)).encode())
        db.execute("INSERT INTO evidence VALUES(?,?)",
                   ("E1/work-index-v1.json.gz",archive(self.home,index,"blob")))
        db.close()
        copy = self.path/"copy"
        self.runcli("backup",copy)
        work = copy/"work"
        self.runcli("restore",work/snap,home=copy)
        self.assertEqual((work/snap).read_bytes(),data)
        self.assertFalse((work/"case/native.log").exists())
        self.runcli("restore","run-test",home=copy)
        self.assertEqual((work/"case/native.log").read_bytes(),b"log")
        (work/snap).write_bytes(b"new")
        self.runcli("restore",work/"case",home=copy,ok=False)
        self.assertEqual((work/snap).read_bytes(),b"new")
        (work/snap).unlink()
        (copy/groups[0]["object"]).write_bytes(b"broken")
        self.runcli("restore",work/snap,home=copy,ok=False)
        self.assertFalse((work/snap).exists())

    def test_backup(self):
        self.create()
        p = self.path/"evidence"
        p.write_bytes(b"immutable")
        cli = ("attach","E1","result",p)
        f = Path(self.runcli(*cli).stdout.strip())
        self.runcli(*cli,ok=False)
        self.assertEqual(str(f),self.runcli("evidence","E1/result").stdout.strip())
        other = self.path/"copy"
        self.runcli("backup",other)
        f.write_bytes(b"bad")
        self.runcli("audit",ok=False)
        self.runcli("audit",home=other)

    def test_ranking(self):
        def row(i, area, cost, **values):
            return dict(dict(id=i,cdl="original",cap=2,cell="c",result="eligible",
                             rows=2,strict=True,rank=[area,cost,10,4,2,0]),**values)
        rs = [row(1,21,30), row(2,20,50), row(3,20,40,strict=False),
              row(4,18,30,result="failed"),row(5,18,30,cap=3),row(6,18,20,cdl="different"),
              row(7,17,20,rows=4),row(8,15,10,result="artifact")]
        ids = lambda **kw: {r["id"] for r in memory.winners(rs,**kw)}
        self.assertEqual(ids(),{3,5,6,7})
        self.assertEqual(ids(strict=True),{2,5,6,7})
        self.assertEqual(ids(across=True),{5,6,7})
        self.assertEqual(ids(artifacts=True),{8})

    def test_lef(self):
        text = "MACRO X\n SIZE 1.140 BY 1.92 ;\n PIN A\n"
        def valid(t):
            return ingest.check_lef(t,dict(cell="X",cpp=20,rows=8),{"A"})
        self.assertTrue(valid(text))
        for t in [text.replace("X","Y"),text.replace("1.92","1.93"),text+" PIN B\n",text+" PIN A\n"]:
            self.assertFalse(valid(t))


if __name__ == "__main__":
    unittest.main()
