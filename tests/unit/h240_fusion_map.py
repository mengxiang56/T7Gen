"""Check T7Gen's optional device ownership file before and after expansion."""
from pathlib import Path
import json
import subprocess
import sys
from tempfile import TemporaryDirectory


def check(binary):
    fixture = Path(__file__).resolve().parents[1] / "fixtures/h240_nand2"
    config = json.loads((fixture / "nand2.json").read_text())
    config["paths"]["h240FusionMap"] = "ownership.json"
    config["para"]["H240_SECONDS"] = 10
    group = ["MN_A1", "MP_A1"]
    other = ["MN_A2", "MP_A2"]
    with TemporaryDirectory() as temp:
        work = Path(temp)
        (work / "nand2.cdl").write_bytes((fixture / "nand2.cdl").read_bytes())
        (work / "config.json").write_text(json.dumps(config))

        def run(groups, error="", cell="T7GEN_NAND2"):
            ownership = {"cell": cell, "instances": [{"devices": x} for x in groups]}
            (work / "ownership.json").write_text(json.dumps(ownership))
            result = subprocess.run([binary, "config.json", "0"], cwd=work,
                                    text=True, capture_output=True, timeout=30)
            if error:
                assert result.returncode and error in result.stderr, result
            else:
                assert result.returncode == 0 and (work / "T7GEN_NAND2.gds2").is_file(), result

        run([group, other], "selected cell", "different")
        run([group, []], "invalid fusion instance")
        run([group, group], "duplicate fusion device")
        run([group, ["absent"]], "unknown or duplicate")
        run([other], "unassigned fusion device")
        run([other, group])
        original = (work / "nand2.cdl").read_text()
        (work / "nand2.cdl").write_text(original.replace("nfin=2", "nfin=4", 1))
        run([group, other], "unassigned fusion device: MN_A1_1")
    print("PASS fusion ownership, duplicate, omitted, foreign and expanded fingers")


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
