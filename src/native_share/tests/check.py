"""Exercise opt_share through opt -full and prove all outputs of each fixture."""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[3]
FIXTURES = Path(__file__).with_name("mechanisms.v").resolve()
FEEDBACK = ROOT / "src/current/tests/output_network.v"
TESTS = (
    ("multiply_control", FIXTURES, "$add", 2, 1, 8),
    ("small_sum", FIXTURES, "$add", 2, 1, 5),
    ("identity_arm", FIXTURES, "$add", 1, 1, 5),
    ("asymmetric_lift", FIXTURES, "$mux", 1, 1, 4),
    ("cross_signed", FIXTURES, "$mul", 2, 1, 13),
    ("joint_lift_only", FIXTURES, "$mul", 3, 2, 12),
    ("third_branch", FIXTURES, "$mul", 3, 1, 10),
    ("observed_product", FIXTURES, "$mul", 3, 2, 20),
    ("parallel_select", FIXTURES, "$mul", 3, 1, 10),
    ("network_word_feedback", FEEDBACK, "$mul", 5, None, 40),
)

def cell_count(path, cell):
    counts = json.loads(path.read_text())["design"]["num_cells_by_type"]
    return counts.get(cell, 0) + (counts.get("$alu", 0) if cell == "$add" else 0)

def run_test(test, plugin, output):
    top, source, cell, before, after, bits = test
    folder = output / top
    folder.mkdir()
    setup = {
        "parallel_select": "select -assert-count 1 t:$pmux",
        "asymmetric_lift": "alumacc\nselect -assert-count 1 t:$macc_v2",
        "multiply_control": "alumacc t:$mul\nselect -assert-count 2 t:$macc_v2",
    }.get(top, "")
    (folder / "check.ys").write_text(f"""read_verilog "{source}"
hierarchy -check -top {top}
proc
opt_expr
opt_clean
wreduce
opt_clean
check -assert
{setup}
design -save before
maccmap -unmap
tee -q -o before.json stat -json
design -load before
opt -full
check -assert
design -save after
maccmap -unmap
tee -q -o after.json stat -json
design -load after
techmap
opt -fast -keepdc
rename {top} gate
design -stash transformed
design -load before
techmap
opt -fast -keepdc
rename {top} gold
design -copy-from transformed gate
miter -equiv -flatten -make_outputs gold gate miter
hierarchy -top miter
sat -verify -set-def-inputs -prove trigger 0
""")
    cmd = ["/usr/bin/time", "-o", "time.txt", "-f", "%e,%M",
           str(ROOT / "tools/local/bin/yosys"), "-Q"]
    if plugin:
        cmd.extend(["-m", str(plugin)])
    cmd.extend(["-s", "check.ys"])
    with (folder / "yosys.log").open("w") as log:
        result = subprocess.run(cmd, cwd=folder, stdout=log, stderr=subprocess.STDOUT)
    wall, rss = (folder / "time.txt").read_text().splitlines()[-1].split(",")
    old, new = (
        cell_count(folder / name, cell) if (folder / name).exists() else None
        for name in ("before.json", "after.json")
    )
    if result.returncode:
        status = "check_failed"
    elif old != before or (new >= before if after is None else new != after):
        status = "operator_count"
    elif top == "identity_arm" and not re.search(
            r"^NATIVE_SHARE accept kind=lift\b", (folder / "yosys.log").read_text(), re.M):
        status = "no_lift"
    else:
        status = "pass"
    target = after if after is not None else f"<{before}"
    print(f"{top}: {status}, {cell} {old}->{new} (expected {before}->{target}), "
          f"proved {bits if not result.returncode else 0} output bits, {wall} s, {rss} KiB")
    return top, status, cell, old, new, bits if not result.returncode else 0, wall, rss

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--stock", action="store_true")
    parser.add_argument("--only", choices=[t[0] for t in TESTS], nargs="+")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    plugin = None if args.stock else ROOT / "build/native_share/native_share.so"
    selected = [test for test in TESTS if not args.only or test[0] in args.only]
    with (output / "results.csv").open("w", newline="") as stream:
        table = csv.writer(stream)
        table.writerow(("fixture", "status", "cell", "before", "after",
                        "proved_output_bits", "wall_s", "peak_rss_kib"))
        rows = [run_test(test, plugin, output) for test in selected]
        table.writerows(rows)
    return int(any(row[1] != "pass" for row in rows))

if __name__ == "__main__":
    raise SystemExit(main())
