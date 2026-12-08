"""Run both StdGen implementations and measure layout, routes and template connectivity."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import re
import subprocess

import klayout.db as k
from circuit import equivalent


def subckt(name, ports, nmos, pmos):
    lines = [f".SUBCKT {name} {ports} VDD VSS"]
    for polarity, bulk, devices in [("P", "VDD", pmos), ("N", "VSS", nmos)]:
        for i, (drain, gate, source, fins) in enumerate(devices):
            lines.append(f"M{polarity}{i} {drain} {gate} {source} {bulk} {polarity.lower()}mos_rvt w=54n l=20n nfin={fins}")
    return "\n".join([*lines, ".ENDS", ""])


def inverter(fins):
    return subckt("INV", "A Y", [("Y","A","VSS",fins)], [("Y","A","VDD",fins)])


def chain(length):
    gates = ["A", *[f"i{i}" for i in range(1, length)], "Y"]
    def row(rail):
        return [(d,g,rail,2) for g,d in zip(gates,gates[1:])]
    return subckt("CHAIN", "A Y", row("VSS"),row("VDD"))


@dataclass
class Case:
    title: str
    cell: str
    cdl: str
    params: dict = field(default_factory=dict)
    index: int = 0
    debug: bool = False
    remove: tuple = ()
    prefix: str = "./"
    valid_circuit: bool = True


def cases(repo):
    nand = (repo / "reverse/examples/nand2/nand.cdl").read_text()
    folded = Path(__file__).with_name("foldchain.cdl").read_text()
    nor = subckt("NOR2","A B Y",
                 [("Y","A","VSS",2),("Y","B","VSS",2)],
                 [("VDD","A","s",2),("s","B","Y",2)])
    aoi = subckt("AOI21","A B C Y",
                 [("Y","A","n",2),("n","B","VSS",2),("Y","C","VSS",2)],
                 [("Y","C","p",2),("p","A","VDD",2),("p","B","VDD",2)])
    # Transmission-gate XOR and a clocked latch exercise internal gate nets and pass devices.
    xor = subckt("XOR2", "A B Y",
                 [("an","A","VSS",2), ("bn","B","VSS",2), ("Y","an","B",2), ("Y","A","bn",2)],
                 [("an","A","VDD",2), ("bn","B","VDD",2), ("Y","A","B",2), ("Y","an","bn",2)])
    latch = subckt("LATCH", "D CK Q",
                   [("cn","CK","VSS",2),("x","CK","D",2),("qb","x","VSS",2),
                    ("Q","qb","VSS",2),("x","cn","Q",2)],
                   [("cn","CK","VDD",2),("x","cn","D",2),("qb","x","VDD",2),
                    ("Q","qb","VDD",2),("x","CK","Q",2)])
    return [
        Case("nand","NAND2",nand,debug=True), Case("prefix","NAND2",nand,prefix="batch-"),
        Case("cpp56","NAND2",nand,{"CPP":56}), Case("cpp55","NAND2",nand,{"CPP":55}),
        Case("dimensions","NAND2",nand,{"LG":18,"LEXT":6,"TFIN":8,"VT":99,"GS_RELAX":1},debug=True),
        Case("nppn0","NAND2",nand,{"NPPN":0}), Case("defaults","NAND2",nand,remove=("GS_RELAX","NPPN")),
        Case("mos-record","INV",".GLOBAL VDD VSS\n"+inverter(2).replace("MP0","XP0").replace("MN0","XN0")),
        Case("unknown-nmos","INV",inverter(2).replace("nmos_rvt","unknown_device")),
        Case("isolated-bulk","INV",inverter(2).replace(".SUBCKT INV A Y ", ".SUBCKT INV A Y BIAS ")
             .replace("VSS VSS nmos", "VSS BIAS nmos"), valid_circuit=False),
        Case("fin1","INV",inverter(1)), Case("fin3","INV",inverter(3)),
        Case("fin4","INV",inverter(4)), Case("fin5","INV",inverter(5)),
        Case("indexed","NOR2",nand+nor,index=1), Case("aoi21","AOI21",aoi,debug=True),
        Case("xor2","XOR2",xor), Case("latch","LATCH",latch),
        Case("buf-row2","CHAIN",chain(2),{"NUM_ROWS":2}),
        Case("chain4","CHAIN",chain(4)), Case("chain8-row2","CHAIN",chain(8),{"NUM_ROWS":2}),
        Case("chain10-row3","CHAIN",chain(10),{"NUM_ROWS":3}),
        Case("fold-row2","FOLDCHAIN",folded,{"NUM_ROWS":2}),
        Case("fold-reversed","FOLDCHAIN",folded,{"NUM_ROWS":2,"NPPN":0},debug=True),
        Case("fold-row3","FOLDCHAIN",folded,{"NUM_ROWS":3}),
        Case("nand-row2","NAND2",nand,{"NUM_ROWS":2}),
        Case("rail-gate","RAILGATE",subckt("RAILGATE","Y",[("Y","VSS","VSS",2)],
                                            [("Y","VSS","VDD",2)]), valid_circuit=False),
        Case("opposite-rail","OTHER",subckt("OTHER","A Y",[("Y","A","VDD",2)],
                                            [("Y","A","VDD",2)]), valid_circuit=False),
    ]


def signatures(file):
    layout = k.Layout()
    layout.read(str(file))
    cell = layout.top_cell()
    data = Counter()
    for i in layout.layer_indices():
        info = layout.get_info(i)
        for shape in cell.shapes(i).each():
            data[info.layer,info.datatype,str(shape)] += 1
    return data


def masks_and_labels(file):
    layout = k.Layout()
    layout.read(str(file))
    cell = layout.top_cell()
    masks, labels = {}, Counter()
    for index in layout.layer_indices():
        info = layout.get_info(index)
        key = (info.layer, info.datatype)
        region = k.Region()
        for shape in cell.shapes(index).each():
            if shape.is_text():
                labels[key, str(shape.text)] += 1
            else:
                region.insert(shape.polygon)
        if not region.is_empty():
            masks[key] = region.merged()
    return layout.dbu, masks, labels


def same_masks(first, second):
    unit_a, masks_a, labels_a = first
    unit_b, masks_b, labels_b = second
    if unit_a != unit_b or labels_a != labels_b or masks_a.keys() != masks_b.keys():
        return False
    return all((region ^ masks_b[key]).is_empty() for key, region in masks_a.items())


def measure(folder, case, binary, config, original, timeout):
    folder.mkdir(parents=True, exist_ok=False)
    (folder/"input.cdl").write_text(case.cdl)
    (folder/"cfg.json").write_text(json.dumps(config))
    env = os.environ.copy()
    if original:
        env["LD_LIBRARY_PATH"] = str(binary.parent / "libs") + (":"+env["LD_LIBRARY_PATH"] if env.get("LD_LIBRARY_PATH") else "")
    else:
        env["STDGEN_SEED"] = "1"
    with (folder/"run.log").open("wb") as log:
        try:
            status = subprocess.run([str(binary),"cfg.json",str(case.index),*(["debug"] if case.debug else [])],
                                    cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
    log = (folder/"run.log").read_text(errors="replace")
    basename = case.prefix + case.cell
    file = folder / (basename + ".gds2")
    widths = re.findall(r"Cell width: (\d+)",log)
    flags = re.findall(r"^\d+ : \S+ - ([01])$",log,re.M)
    fitness = re.findall(r"Best fitness: ([0-9.eE+-]+)", log)
    grid = log.partition("---SdcPlacement::printResult() : " + case.cell + "\n")[2].splitlines()
    stripes = []
    for line in grid[:2*config["para"].get("NUM_ROWS",1)]:
        if not line.strip() or line.startswith(("skip ", "GA seed", "Generation ")):
            break
        stripes.append(line.split())
    check = {"exit":status, "best":float(fitness[-1]) if fitness else None,
             "generations":len(fitness), "stripes":stripes, "width":int(widths[-1]) if widths else None,
             "route":f"{flags.count('1')}/{len(flags)}" if flags else None,
             "debug":(folder/(basename+"_routing.gds2")).exists(), "smt":(folder/"test.smt2").exists(),
             "circuit":None,"error":None}
    if status in (0,255) and file.is_file():
        try:
            check["circuit"] = equivalent(file, folder/"input.cdl",case.cell,case.index)
        except (RuntimeError,ValueError) as exc:
            check["error"] = str(exc)
    return check, file


def check_reference_smt(folder, rebuilt, width):
    dump = folder / "test.smt2"
    if not dump.is_file() or width is None:
        return None
    model = dump.read_text()
    log = (rebuilt / "run.log").read_text(errors="replace")
    fets = re.findall(r"^(\S+) : (\d+) - (true|false) - (?:true|false) - (?:true|false)$",log,re.M)
    if not fets or len(re.findall(r'^\(declare-fun (?:\|[^|]+_x\||[^\s|]+_x) \(\) Int\)',model,re.M)) != len(fets):
        return "incomplete-device-list"
    checks = [f"(= cell_width {width})"]
    for name, x, flip in fets:
        if "|" in name or "\\" in name:
            raise ValueError("unsupported identifier in SMT probe")
        for suffix, val in [("_x",x),("_flip",flip)]:
            symbol = name + suffix
            if f"(declare-fun {symbol} " not in model and f"(declare-fun |{symbol}| " not in model:
                # Z3 omits flips that simplify out of all hard constraints.
                if suffix == "_flip":
                    continue
                return "different-symbols"
            checks.append(f"(= |{symbol}| {val})")
    source = model.rsplit("(check-sat)",1)[0]+"(assert (and "+" ".join(checks)+"))\n(check-sat)\n"
    run = subprocess.run(["z3", "-in", "-T:12"], input=source, text=True, capture_output=True,timeout=18)
    return run.stdout.strip()


def reference_ok(result):
    ref = result["original"]
    if ref["exit"] == 0 and ref["error"] is None and ref["circuit"] is result["expected_circuit"]:
        return True
    # Original direct placement emits just one row pair for this two-row input.
    # Depending on its memory state it dies writing GDS or emits an orphan rail label.
    return result["case"] == "nand-row2" and (ref["exit"] == -11 or
           (ref["exit"] == 0 and ref["error"] in ("port VSS has 0 labels-to-metal matches",
                                                  "port VDD has 0 labels-to-metal matches")))


def foldchain_join_ok(result):
    if result["case"] != "fold-row3":
        return True
    # Either global reflection is legal. Block 4's two NMOS fingers
    # must expose VSS on both ends to share diffusion with block 1.
    stripes = result["rebuilt"]["stripes"]
    nmos = stripes[0] if stripes else []
    return result["rebuilt"]["width"] == 9 and any(
        nmos[i:i+5] == ["VSS", "n3", "Y", "n3", "VSS"] for i in range(len(nmos)-4))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rebuilt",type=Path)
    parser.add_argument("new_directory",type=Path)
    parser.add_argument("--timeout",type=int,default=90)
    parser.add_argument("--jobs",type=int,default=2)
    parser.add_argument("--only", nargs="+", help="built-in case IDs or subcircuit names from --cdl")
    parser.add_argument("--cdl", type=Path, help="compare the indicated flat CDL library through its actual subcircuit indices")
    parser.add_argument("--selection", type=Path, help="repeat the subcircuit indices in a saved library results.json")
    parser.add_argument("--rows", type=int, default=1, help="row pairs for --cdl")
    args = parser.parse_args()
    saved_selection = None
    if args.selection:
        if not args.cdl or args.only:
            parser.error("--selection requires --cdl and is exclusive with --only")
        saved_selection = json.loads(args.selection.read_text())
        if not isinstance(saved_selection, list):
            parser.error("expected a saved results list")
    repo = Path(__file__).resolve().parents[2]
    root = args.new_directory.resolve()
    root.mkdir(parents=True,exist_ok=False)
    base = json.loads((repo/"reverse/examples/nand2/cfg.json").read_text())
    def pair(case):
        config = {"paths":{"outputPath":case.prefix,"cdlPath":"input.cdl"},
                  "para":{**base["para"],**case.params}}
        for key in case.remove:
            config["para"].pop(key)
        a, file_a = measure(root/case.title/"original",case,repo/"StdGen",config,True,args.timeout)
        b, file_b = measure(root/case.title/"rebuilt",case,args.rebuilt.resolve(),config,False,args.timeout)
        equal = mask_equal = None
        if a["exit"] in (0,255) and b["exit"] in (0,255) and file_a.is_file() and file_b.is_file():
            sig_a, sig_b = signatures(file_a), signatures(file_b)
            equal = sig_a == sig_b
            mask_equal = same_masks(masks_and_labels(file_a), masks_and_labels(file_b))
        debug_equal = None
        if a["debug"] and b["debug"]:
            debug_name = file_a.stem + "_routing.gds2"
            debug_equal = signatures(file_a.with_name(debug_name)) == signatures(file_b.with_name(debug_name))
        same_dump = None
        if a["smt"] and b["smt"]:
            same_dump = file_a.parent.joinpath("test.smt2").read_bytes() == file_b.parent.joinpath("test.smt2").read_bytes()
        smt = check_reference_smt(root/case.title/"original", root/case.title/"rebuilt", b["width"])
        result = {"original_smt_accepts_rebuilt":smt,"case":case.title,"cell":case.cell,"rows":config["para"]["NUM_ROWS"],"expected_circuit":case.valid_circuit,
                  "original":a,"rebuilt":b,"same_main_geometry":equal,"same_masks_and_labels":mask_equal,
                  "same_debug_geometry":debug_equal,"same_smt_dump":same_dump}
        print(json.dumps(result,ensure_ascii=False),flush=True)
        return result
    if args.cdl:
        source = args.cdl.read_text()
        names = re.findall(r"^\s*\.subckt\s+(\S+)", source, flags=re.I|re.M)
        if saved_selection is not None:
            indices = []
            for row in saved_selection:
                case = row.get("case") if isinstance(row, dict) else None
                match = re.fullmatch(r"cell-(0|[1-9][0-9]*)", case) if isinstance(case, str) else None
                if not match:
                    parser.error(f"invalid saved case ID {case!r}")
                i = int(match[1])
                if (i >= len(names) or (indices and i <= indices[-1]) or row.get("cell") != names[i]
                        or type(row.get("rows")) is not int or row["rows"] != args.rows):
                    parser.error(f"{case}: saved index, order, name or row count differs from requested run")
                indices.append(i)
        else:
            if args.only and set(args.only) - set(names):
                parser.error("requested subcircuit absent from CDL")
            indices = [i for i, name in enumerate(names) if not args.only or name in args.only]
        selected = [Case(f"cell-{i}", names[i], source, {"NUM_ROWS":args.rows}, i) for i in indices]
    else:
        selected = [c for c in cases(repo) if not args.only or c.title in args.only]
    if not selected:
        parser.error("no matching cases")
    with ThreadPoolExecutor(args.jobs) as workers:
        results = list(workers.map(pair,selected))
    (root/"results.json").write_text(json.dumps(results,ensure_ascii=False,indent=2)+"\n")
    if any(not reference_ok(r) or not foldchain_join_ok(r) or
           r["original_smt_accepts_rebuilt"] not in (None,"sat") or
           r["rebuilt"]["exit"] != 0 or r["rebuilt"]["circuit"] is not r["expected_circuit"] or r["rebuilt"]["error"] or
           (r["original"]["exit"]==0 and r["rebuilt"]["smt"] != r["original"]["smt"]) or (r["original"]["exit"]==0 and
               r["rebuilt"]["debug"] != r["original"]["debug"]) for r in results):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
