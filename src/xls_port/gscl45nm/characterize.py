"""Characterize XLS operations with the benchmark's Yosys + ABC mapping flow."""
from concurrent.futures import ThreadPoolExecutor
from csv import DictWriter
from functools import partial
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))
from run import ABC, ABC_SCRIPT, LIBERTY, YOSYS

RESULT = "RESULT_BIT_COUNT"
COUNT = "OPERAND_COUNT"
A = "OPERAND_BIT_COUNT operand_number: 0"
B = "OPERAND_BIT_COUNT operand_number: 1"
WIDTHS = (1, 2, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128)
CHECK_WIDTHS = (7, 20, 37)
WIRES = ("Param", "Literal", "Identity", "BitSlice", "Concat",
         "ZeroExt", "SignExt", "Reverse", "Tuple", "TupleIndex")
BINARY = {
    "Add": "+", "Sub": "-", "And": "&", "Or": "|", "Xor": "^",
    "Nand": "&", "Nor": "|", "Eq": "==", "Ne": "!=",
    "SLt": "<", "SLe": "<=", "SGt": ">", "SGe": ">=",
    "ULt": "<", "ULe": "<=", "UGt": ">", "UGe": ">=",
    "UMul": "*", "SMul": "*",
}
UNARY = {"Not": "~", "Neg": "-", "AndReduce": "&", "OrReduce": "|", "XorReduce": "^"}


def factor(source):
    return "factor { source: " + source + " }"


def combine(operator, lhs, rhs):
    return f"bin_op: {operator} lhs_expression {{ {lhs} }} rhs_expression {{ {rhs} }}"


def operations():
    for op in ("Add", "Sub", "Neg", "Not"):
        yield op, [factor(RESULT)], [(w, (w,) * (1 if op in UNARY else 2), w in CHECK_WIDTHS)
                                    for w in WIDTHS + CHECK_WIDTHS]
    for op in ("And", "Or", "Xor", "Nand", "Nor"):
        yield op, [factor(RESULT), factor(COUNT), combine("MULTIPLY", factor(RESULT), factor(COUNT))], [
            (w, (w,) * n, w in CHECK_WIDTHS) for w in WIDTHS + CHECK_WIDTHS for n in (2, 3, 4, 8)]
    for op in ("Eq", "Ne", "SLt", "SLe", "SGt", "SGe", "ULt", "ULe", "UGt", "UGe",
               "AndReduce", "OrReduce", "XorReduce"):
        yield op, [factor(A)], [(1, (w,) * (1 if op in UNARY else 2), w in CHECK_WIDTHS)
                                for w in WIDTHS + CHECK_WIDTHS if w > 1 or op not in UNARY]
    for op in ("UMul", "SMul"):
        points = {(y, (a, b), False) for a in (1, 2, 4, 8, 16, 24, 32)
                  for b in (1, 2, 4, 8, 16, 24, 32, 64) if a <= b
                  for y in (b, a + b) if (a, b, y) != (1, 1, 1) or op == "UMul"}
        points |= {(13, (5, 11), True), (24, (7, 13), True), (17, (17, 17), True)}
        a, b, y = factor(A), factor(B), factor(RESULT)
        narrow = combine("MIN", a, b)
        wide = combine("MAX", a, b)
        yield op, [narrow, wide, y, combine("MULTIPLY", narrow, combine("MIN", wide, y))], sorted(points)
    for op in ("Sel", "PrioritySel", "OneHotSel", "Gate"):
        points = []
        for w in WIDTHS + CHECK_WIDTHS:
            if op == "Sel":
                operands = [(bits,) + (w,) * (2 ** bits) for bits in (1, 2, 3, 4)]
            elif op == "Gate":
                operands = [(1, w)]
            else:
                operands = [(n,) + (w,) * (n + (op == "PrioritySel"))
                            for n in (1, 2, 3, 4, 8, 12, 16)]
            points.extend((w, widths, w in CHECK_WIDTHS) for widths in operands)
        terms = [factor(RESULT)]
        if op != "Gate":
            branch_count = combine("SUB", factor(COUNT), "constant: 1") if op == "Sel" else factor(A)
            terms += [branch_count, combine("MULTIPLY", factor(RESULT), branch_count)]
        yield op, terms, points


def verilog(op, width, widths):
    ports = [f"p{i}" for i in range(len(widths))]
    signed = "signed " if op == "SMul" or op in ("SLt", "SLe", "SGt", "SGe") else ""
    inputs = ", ".join(f"input {signed}[{w - 1}:0] {p}" for w, p in zip(widths, ports))
    if op in UNARY:
        expression = UNARY[op] + ports[0]
    elif op in BINARY:
        expression = "(" + f" {BINARY[op]} ".join(ports) + ")"
        if op in ("Nand", "Nor"):
            expression = "~" + expression
    elif op == "Gate":
        expression = "p0 ? p1 : 0"
    elif op == "OneHotSel":
        expression = " | ".join(f"({{{width}{{p0[{i}]}}}} & {p})"
                               for i, p in enumerate(ports[1:]))
    else:
        # Mirror the Verilog meaning of rtlil_bridge.py writeback.
        if op == "Sel" and widths[0] == 1:
            expression = "p0 ? p2 : p1"
        elif op == "Sel":
            expression = "p1"
            for i, p in enumerate(ports[2:], 1):
                expression = f"(p0 == {widths[0]}'d{i}) ? {p} : ({expression})"
        else:
            expression = ports[-1]
            for i, p in reversed(list(enumerate(ports[1:-1]))):
                expression = f"p0[{i}] ? {p} : ({expression})"
    return f"module tc({inputs}, output [{width - 1}:0] y); assign y = {expression}; endmodule\n"


def measure(directory, env, point):
    index, op, width, widths, held_out = point
    with tempfile.TemporaryDirectory(prefix=f"gscl45nm-{index}-") as tmp:
        work = Path(tmp)
        (work / "tc.v").write_text(verilog(op, width, widths))
        (work / "flow.ys").write_text(
            "read_verilog tc.v\nsynth -top tc -noabc\n"
            f'abc -nocleanup -exe "{ABC}" -liberty "{LIBERTY}" -script "+{ABC_SCRIPT}"\n'
            f'clean\ntee -o area.json stat -json -liberty "{LIBERTY}"\n')
        result = subprocess.run([str(YOSYS), "-s", "flow.ys"], cwd=work,
                                env=dict(env, TMPDIR=tmp), stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True)
        log = directory / f"{index:04d}_{op}.log"
        if result.returncode:
            log.write_text(result.stdout)
            result.check_returncode()
        design = json.loads((work / "area.json").read_text())["design"]
        area = (design["area"] - design["sequential_area"]) if design["num_cells"] else 0.0
        if area:
            mapped, = work.glob("_tmp_yosys-abc-*/output.blif")
            timing = subprocess.check_output(
                [str(ABC), "-c", f"read_lib {LIBERTY}; read_blif {mapped}; stime"],
                cwd=work, env=env, stderr=subprocess.STDOUT, text=True)
            log.write_text(timing)
            delay = float(re.search(r"Delay\s*=\s*([0-9.]+) ps", timing)[1])
            timed_area = float(re.search(r"Area\s*=\s*([0-9.]+)", timing)[1])
            if abs(timed_area - area) > 0.006:
                raise ValueError(f"Area mismatch for {op} {widths} -> {width}: {area} vs {timed_area}")
        else:
            delay = 0.0
        return op, width, widths, held_out, area, delay


def model_text(metric, op_defs, rows):
    kind = "area_regression" if metric == "AREA" else "regression"
    lines = [f"metric: {metric}_METRIC"]
    lines.extend(f'op_models {{ op: "k{op}" estimator {{ fixed: 0 }} }}' for op in WIRES)
    for op, expressions, _ in op_defs:
        fields = " ".join(f"expressions {{ {expr} }}" for expr in expressions)
        lines.append(f'op_models {{ op: "k{op}" estimator {{ {kind} {{ {fields} }} }} }}')
    for op, width, widths, held_out, area, delay in rows:
        if held_out or not area:
            continue
        operands = " ".join(f"operands {{ bit_count: {w} }}" for w in widths)
        lines.append(f'data_points {{ operation {{ op: "k{op}" bit_count: {width} {operands} }} '
                     f'delay: {round(delay)} total_area: {area} sequential_area: 0 }}')
    return "\n".join(lines) + "\n"


def main(output):
    out = Path(output).resolve()
    logs = out / "probes"
    logs.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, YOSYS_MAX_THREADS="4")
    op_defs = list(operations())
    points = [(i, op, *shape) for i, (op, shape) in enumerate(
        (op, shape) for op, _, shapes in op_defs for shape in shapes)]
    with ThreadPoolExecutor(max_workers=10) as executor:
        rows = list(executor.map(partial(measure, logs, env), points))
    with (out / "samples.csv").open("w") as stream:
        names = ("op", "result_bits", "operand_bits", "held_out", "CombArea", "delay_ps")
        writer = DictWriter(stream, fieldnames=names)
        writer.writeheader()
        for op, width, widths, held_out, area, delay in rows:
            writer.writerow(dict(zip(names, (op, width, ":".join(map(str, widths)), held_out, area, delay))))
    for metric in ("DELAY", "AREA"):
        (out / f"{metric.lower()}.textproto").write_text(model_text(metric, op_defs, rows))
    inputs = (LIBERTY, YOSYS, ABC, Path(__file__).resolve())
    (out / "provenance.json").write_text(json.dumps({
        "source_sha256": {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs},
        "abc_script": ABC_SCRIPT, "timing": "ABC stime defaults on mapped BLIF",
        "case_sdc": None, "probes": len(points),
    }, indent=2) + "\n")
    print(f"Measured {len(points)} shapes.")


if __name__ == "__main__":
    main(sys.argv[1])
