#!/usr/bin/env python3
"""Exact per-output-bit selection between two leaf standard-cell netlists."""
import argparse
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass
from decimal import Decimal
import csv
from functools import partial
import json
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
from time import monotonic

ROOT = Path(__file__).resolve().parents[2]
SOLVER = ROOT / "build/output_cut/mincut"
YOSYS = ROOT / "tools/local/bin/yosys"
LIBERTY = ROOT / "benchmarks/rtl/MutexShare-Case-Set/lib/gscl45nm.lib"
SCALE = 1_000_000

CELL_AREA = re.compile(
    r'^\s*cell\s*\(\s*(\w+)\s*\)\s*{\s*(?:\w+\s*:\s*[^;\n]+;\s*)*?'
    r'area\s*:\s*([0-9.]+)\s*;', re.M)


def library_units(liberty):
    areas = {}
    for cell, value in CELL_AREA.findall(liberty.read_text()):
        units = Decimal(value) * SCALE
        if units != int(units):
            raise ValueError(f"{cell} area has more than six decimal places")
        areas[cell] = int(units)
    return areas


@dataclass
class Netlist:
    inputs: frozenset
    outputs: dict
    costs: list
    deps: list

    def live(self, drivers):
        todo = [cell for cell in drivers if cell is not None]
        live = set(todo)
        for cell in todo:
            for pred in self.deps[cell]:
                if pred not in live:
                    todo.append(pred)
                    live.add(pred)
        return sum(self.costs[cell] for cell in live), len(live)


def parse(path, liberty, units):
    with TemporaryDirectory() as directory:
        output = Path(directory) / "netlist.json"
        script = (
            f"read_liberty -lib {json.dumps(str(liberty))}; "
            f"read_verilog {json.dumps(str(path))}; "
            f"hierarchy -check -top tc; write_json {json.dumps(str(output))}"
        )
        subprocess.run([str(YOSYS), "-QTq", "-p", script], check=True)
        tc = json.loads(output.read_text())["modules"]["tc"]

    def ports(direction):
        result = {}
        for name, port in tc["ports"].items():
            if port["direction"] == direction:
                bits = port["bits"]
                if port.get("upto"):
                    bits = bits[::-1]
                offset = port.get("offset", 0)
                result.update(((name, offset + i), bit) for i, bit in enumerate(bits))
        return result

    input_ports = ports("input")
    output_ports = ports("output")
    if set(tc["ports"]) != {name for name, _ in (*input_ports, *output_ports)}:
        raise ValueError(f"{path}: expected input and output ports")
    pi = set(input_ports.values())
    if len(pi) != len(input_ports) or any(not isinstance(bit, int) for bit in pi):
        raise ValueError(f"{path}: input bits must be independently driven")

    cells = list(tc["cells"].values())
    costs = []
    driver = {}
    for i, cell in enumerate(cells):
        costs.append(units[cell["type"]])
        for port, direction in cell["port_directions"].items():
            if direction != "output":
                continue
            for bit in cell["connections"][port]:
                if bit in pi or bit in driver or not isinstance(bit, int):
                    raise ValueError(f"{path}: conflicting driver for bit {bit}")
                driver[bit] = i

    def predecessor(bit):
        if bit in pi or bit in ("0", "1"):
            return None
        if bit not in driver:
            raise ValueError(f"{path}: undriven or undefined bit {bit}")
        return driver[bit]

    deps = []
    for cell in cells:
        deps.append(sorted({
            pred for port, direction in cell["port_directions"].items()
            if direction == "input"
            for bit in cell["connections"][port]
            for pred in (predecessor(bit),) if pred is not None
        }))
    return Netlist(frozenset(input_ports), {pin: predecessor(bit) for pin, bit in output_ports.items()},
                   costs, deps)


def compare(a, b):
    if a.inputs != b.inputs or a.outputs.keys() != b.outputs.keys():
        raise ValueError("netlist interfaces differ")
    pins = sorted(a.outputs)
    base_a, base_b = 2, 2 + len(a.costs)
    base_p = base_b + len(b.costs)
    all_a, all_b = sum(a.costs), sum(b.costs)
    whole = min(all_a, all_b)
    a_cone, _ = a.live(a.outputs.values())
    b_cone, _ = b.live(b.outputs.values())
    inf = whole + 1
    arcs = []
    for i, cost in enumerate(a.costs):
        arcs.append((base_a + i, 1, cost))
        arcs.extend((base_a + i, base_a + pred, inf) for pred in a.deps[i])
    for i, cost in enumerate(b.costs):
        arcs.append((0, base_b + i, cost))
        arcs.extend((base_b + pred, base_b + i, inf) for pred in b.deps[i])
    for i, pin in enumerate(pins, base_p):
        if a.outputs[pin] is not None:
            arcs.append((i, base_a + a.outputs[pin], inf))
        if b.outputs[pin] is not None:
            arcs.append((base_b + b.outputs[pin], i, inf))

    graph = "".join(f"{x} {y} {cost}\n" for x, y, cost in arcs)
    started = monotonic()
    raw = subprocess.run([str(SOLVER)], input=f"{base_p + len(pins)} {len(arcs)}\n" + graph,
                         check=True, stdout=subprocess.PIPE, text=True).stdout
    flow, sides = raw.splitlines()
    cut = int(flow)
    sides = sides[base_p:]
    a_pins = [pin for pin, side in zip(pins, sides) if side == "A"]
    b_pins = [pin for pin, side in zip(pins, sides) if side != "A"]
    a_used, a_cells = a.live(a.outputs[pin] for pin in a_pins)
    b_used, b_cells = b.live(b.outputs[pin] for pin in b_pins)
    if cut != a_used + b_used or cut > min(a_cone, b_cone):
        raise ValueError(f"minimum cut {cut} disagrees with selected physical cones {a_used}+{b_used}")

    return dict(
        a_area=all_a / SCALE, b_area=all_b / SCALE,
        whole_area=whole / SCALE, whole_choice="A" if all_a < all_b else "B" if all_b < all_a else "tie",
        a_cone_area=a_cone / SCALE, b_cone_area=b_cone / SCALE, cut_area=cut / SCALE,
        gain_whole=(all_a - whole) / SCALE, gain_cut=(all_a - cut) / SCALE,
        gain_cut_over_whole=(whole - cut) / SCALE, gain_cut_over_one_cone=(min(a_cone, b_cone) - cut) / SCALE,
        output_bits=len(pins), a_bits=len(a_pins), b_bits=len(b_pins),
        a_forced_bits=sides.count("A"), b_forced_bits=sides.count("B"), free_bits=sides.count("."),
        mixed_bits=bool(a_pins and b_pins), mixed_cells=bool(a_cells and b_cells),
        a_selected_cells=a_cells, b_selected_cells=b_cells,
        a_selected_area=a_used / SCALE, b_selected_area=b_used / SCALE,
        graph_nodes=base_p + len(pins), graph_arcs=len(arcs), cut_s=monotonic() - started,
    )


def case_rows(row, sources, liberty, units):
    name = "case_%04d" % int(row["case"])
    started = monotonic()
    designs = [parse(folder / name / "netlist.v", liberty, units) for folder in sources]
    parse_s = monotonic() - started
    for design, key in zip(designs, ("baseline", "matrix", "dc")):
        area = sum(design.costs) / SCALE
        reported = float(row[key])
        if abs(area - reported) > max(0.001, 1e-6 * reported):
            raise ValueError(f"{name} {key}: Liberty area {area:.6f}, reported {reported:.6f}")
    return [
        {"case": name, "op": row["op"], "pair": pair, "parse_s_three_netlists": parse_s,
         **compare(designs[0], design)}
        for pair, design in zip(("matrix", "dc"), designs[1:])
    ]


def summarize(rows):
    result = {
        "cases": len(rows),
        "whole_case_choice": {side: sum(r["whole_choice"] == side for r in rows) for side in ("A", "B", "tie")},
        "cut_bit_choice": {
            "only_A": sum(r["b_bits"] == 0 for r in rows),
            "only_B": sum(r["a_bits"] == 0 for r in rows),
            "mixed": sum(r["mixed_bits"] for r in rows),
        },
        "cut_physically_mixed_cases": sum(r["mixed_cells"] for r in rows),
        "cut_beats_one_side_cases": sum(r["gain_cut_over_one_cone"] > 0 for r in rows),
        "cut_beats_array_cases": sum(r["gain_cut"] > 0 for r in rows),
        "whole_beats_array_cases": sum(r["gain_whole"] > 0 for r in rows),
        "cut_strictly_beats_whole_cases": sum(r["gain_cut_over_whole"] > 0 for r in rows),
    }
    for key in ("a_area", "b_area", "whole_area", "cut_area", "gain_whole", "gain_cut", "gain_cut_over_whole",
                "gain_cut_over_one_cone", "output_bits", "a_bits", "b_bits", "a_forced_bits", "b_forced_bits", "free_bits"):
        result[key] = round(sum(r[key] for r in rows), 6)
    for target in ("whole", "cut"):
        result[target + "_saving_total_pct"] = 100 * result["gain_" + target] / result["a_area"]
        result[target + "_saving_mean_pct"] = 100 * sum(r["gain_" + target] / r["a_area"] for r in rows) / len(rows)
    result["cut_over_whole_saving_total_pct"] = 100 * result["gain_cut_over_whole"] / result["whole_area"]
    result["top_cut_increments"] = [
        [r["case"], r["gain_cut_over_whole"]]
        for r in sorted(rows, key=lambda r: -r["gain_cut_over_whole"])[:5]
        if r["gain_cut_over_whole"] > 0
    ]
    return result


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--liberty", type=Path, default=LIBERTY)
    methods = cli.add_subparsers(dest="command", required=True)
    pair = methods.add_parser("pair")
    pair.add_argument("a", type=Path)
    pair.add_argument("b", type=Path)
    study = methods.add_parser("study")
    study.add_argument("cohort", type=Path)
    study.add_argument("array", type=Path)
    study.add_argument("matrix", type=Path)
    study.add_argument("dc", type=Path)
    study.add_argument("--jobs", type=int, default=6)
    args = cli.parse_args()
    liberty = args.liberty.resolve()
    units = library_units(liberty)
    if args.command == "pair":
        a, b = (parse(path.resolve(), liberty, units) for path in (args.a, args.b))
        print(json.dumps(compare(a, b), indent=2))
        return
    with args.cohort.open() as file:
        cohort = sorted(csv.DictReader(file), key=lambda row: int(row["case"]))
    sources = [folder.resolve() for folder in (args.array, args.matrix, args.dc)]
    started = monotonic()
    with ProcessPoolExecutor(max_workers=args.jobs) as pool:
        result = list(pool.map(partial(case_rows, sources=sources, liberty=liberty, units=units), cohort))
    rows = [row for pair in result for row in pair]
    with args.cohort.with_name("output_cut_cases.csv").open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    summary = {
        pair: summarize([r for r in rows if r["pair"] == pair]) for pair in ("matrix", "dc")
    }
    summary["resources"] = {
        "worker_processes": args.jobs, "study_wall_s": monotonic() - started,
        "mean_cut_s_per_pair": sum(r["cut_s"] for r in rows) / len(rows),
    }
    args.cohort.with_name("output_cut_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
