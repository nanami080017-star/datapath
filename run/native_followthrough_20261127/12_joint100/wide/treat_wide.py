"""Signed 32x32 -> 64 Booth-Dadda graft on the joint trial's word checkpoint."""
import argparse
from collections import Counter, defaultdict, deque
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess
import time

from protect_fa import protect, verify as verify_fax

HERE = Path(__file__).resolve().parent
FOLLOW = HERE.parents[1]
ROOT = HERE.parents[3]
DADDA = FOLLOW / "10_radix8_gap_3505" / "dadda"
LIBERTY = ROOT / "benchmarks/rtl/MutexShare-Case-Set/lib/gscl45nm.lib"
LIB_SHA = "69c0641df1dc737e5c8dbd3950f2daf3b52c6e7767aa081e35e9b0739bf62d6f"
FAX_PROOF = FOLLOW / "06_fa_preserve" / "library_sat.log"
FAX_PROOF_SHA = "f527a74965e7f1121599c288f6dc87d469e3d14bc68ae094d094b43281e1028d"
INTEGRITY_SHA = "65204e80b464a376031d2d61202b078b95c6091cfec43c797603eda388f5b232"
TECHMAP_SHA = "9cae09999a99182452bd7a2b384bdf7508e0e8a745df7044a95dd0174665d847"

TWO_STATE = {"0", "1"}
BOOTH_PRIMITIVES = {"$_AND_", "$_OR_", "$_XOR_", "$_NOT_"}
TOTAL = BOOTH_PRIMITIVES | set("""
    $not $pos $neg $and $or $xor $xnor $logic_not $logic_and $logic_or
    $reduce_and $reduce_or $reduce_xor $reduce_xnor $reduce_bool
    $lt $le $eq $ne $eqx $nex $ge $gt
    $shl $shr $sshl $sshr $add $sub $mul $macc $macc_v2 $alu $fa $lcu
    $mux $bwmux $bmux $slice $concat
""".split()) | {"FAX1"}
INT_PARAMETERS = {"A_SIGNED": 1, "B_SIGNED": 1, "Y_WIDTH": 64}
PRODUCT_PARAMETERS = {"NPRODUCTS": 1, "NADDENDS": 0, "PRODUCT_NEGATED": 0,
                      "A_WIDTHS": 32, "B_WIDTHS": 32}
MUL_PARAMETERS = {"A_WIDTH": 32, "B_WIDTH": 32}


def sha(path):
    with path.open("rb") as source:
        digest = hashlib.sha256()
        for block in iter(lambda: source.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def load(path):
    return json.loads(path.read_text())


def write(path, record):
    path.write_text(json.dumps(record, indent=2) + "\n")


def require(condition, message):
    if not condition:
        raise ValueError(message)


class Graph:
    def __init__(self, module):
        self.module = module
        self.cells = module["cells"]
        self.inputs = {bit for port in module["ports"].values() if port["direction"] == "input"
                       for bit in port["bits"]}
        self.outputs = {bit for port in module["ports"].values() if port["direction"] == "output"
                        for bit in port["bits"]}
        self.drivers = defaultdict(list)
        self.users = defaultdict(set)
        self.args = {}
        self.result = {}
        for name, cell in self.cells.items():
            self.args[name] = []
            self.result[name] = []
            for pin, direction in cell["port_directions"].items():
                bits = cell["connections"][pin]
                if direction == "input":
                    self.args[name].extend(bits)
                    for bit in bits:
                        self.users[bit].add(name)
                if direction == "output":
                    for bit in bits:
                        if isinstance(bit, int):
                            self.drivers[bit].append((name, pin))
                            self.result[name].append(bit)

    def defined(self):
        # Each admitted operator maps binary inputs to binary outputs.
        known = (self.inputs - self.drivers.keys()) | TWO_STATE
        pending = {}
        wake = defaultdict(list)
        ready = deque()
        for name, cell in self.cells.items():
            if cell["type"] not in TOTAL:
                continue
            inputs = self.args[name]
            if cell["type"] == "$mux":
                pins = cell["connections"]
                if pins["S"] in (["0"], ["1"]):
                    inputs = pins["A" if pins["S"] == ["0"] else "B"]
            missing = set(inputs) - known
            pending[name] = len(missing)
            for bit in missing:
                wake[bit].append(name)
            if not missing:
                ready.append(name)
        while ready:
            name = ready.popleft()
            for bit in self.result[name]:
                if len(self.drivers[bit]) != 1 or bit in self.inputs or bit in known:
                    continue
                known.add(bit)
                for waiting in wake[bit]:
                    pending[waiting] -= 1
                    if not pending[waiting]:
                        ready.append(waiting)
        return known

    def cone(self, roots):
        bits = set(roots)
        todo = list(bits)
        cells = set()
        while todo:
            for name, _ in self.drivers.get(todo.pop(), ()):
                if name in cells:
                    continue
                cells.add(name)
                for bit in self.args[name]:
                    if bit not in bits:
                        bits.add(bit)
                        todo.append(bit)
        return bits, cells


def is_value(parameters, name, expected):
    value = parameters.get(name, "")
    return re.fullmatch("[01]+", value) is not None and int(value, 2) == expected


def exact_signed_product(cell):
    kind = cell["type"]
    if kind not in ("$macc_v2", "$mul"):
        return False
    macc = kind == "$macc_v2"
    dimensions = {"A": 32, "B": 32, "Y": 64}
    if macc:
        dimensions["C"] = 0
    params = dict(INT_PARAMETERS, **(PRODUCT_PARAMETERS if macc else MUL_PARAMETERS))
    connections = cell["connections"]
    return ({pin: len(bits) for pin, bits in connections.items()} == dimensions
            and all(is_value(cell["parameters"], k, v) for k, v in params.items())
            and cell["port_directions"] == {pin: "output" if pin == "Y" else "input" for pin in dimensions})


def select_products(graph):
    structural = [(name, cell) for name, cell in graph.cells.items() if exact_signed_product(cell)]
    excluded = Counter()
    products = []
    if structural:
        known = graph.defined()
        live, _ = graph.cone(graph.outputs)
        for name, cell in sorted(structural):
            pins = cell["connections"]
            result = set(pins["Y"])
            if not set(pins["A"] + pins["B"]) <= known:
                excluded["unproven_binary_operands"] += 1
            elif (len(result) != 64 or result & graph.inputs
                  or any(graph.drivers.get(bit) != [(name, "Y")] for bit in result)):
                excluded["nonunique_result_driver"] += 1
            elif not result & live:
                excluded["result_outside_output_cone"] += 1
            else:
                products.append({"cell": name, "type": cell["type"],
                                 "parameters": cell["parameters"], "pins": pins})
    return products, len(structural), dict(excluded)


def frozen_kernel(yosys):
    integrity_path = DADDA / "artifact_integrity.json"
    require(sha(integrity_path) == INTEGRITY_SHA, "Frozen Dadda integrity receipt changed")
    integrity = load(integrity_path)
    equivalence_path = DADDA / "equivalence.json"
    require(integrity["proof"] == "PASS" and sha(equivalence_path) == integrity["equivalence_sha256"],
            "Dadda equivalence receipt changed")
    equivalence = load(equivalence_path)
    proof_names = ("row_proof", "compressor_proof", "schedule_proof")
    proofs = {name: load(DADDA / (name + ".json")) for name in proof_names}
    require(equivalence["proof"] == "PASS" and all(
        sha(DADDA / (name + ".json")) == equivalence[name + "_sha256"] and proofs[name]["proof"] == "PASS"
        for name in proof_names), "Dadda component proof changed")
    compressor = proofs["compressor_proof"]
    template_path = DADDA / "booth_bits.json"
    template_sha = sha(template_path)
    yosys_sha = sha(yosys)
    techmap = yosys.resolve().parent.parent / "share/yosys/techmap.v"
    require(template_sha == proofs["row_proof"]["bit_checkpoint_sha256"] == compressor["sha256"]["booth_bits.json"]
            and yosys_sha == compressor["sha256"]["yosys"] and sha(techmap) == TECHMAP_SHA,
            "The proven Booth template, Yosys, or its default techmap changed")
    require(proofs["schedule_proof"]["booth_word_sha256"] == compressor["sha256"]["booth_word.json"]
            and proofs["schedule_proof"]["booth_dadda_raw_sha256"] == compressor["sha256"]["booth_dadda_raw.json"],
            "Dadda schedule and compressor proofs refer to different netlists")
    require(sha(LIBERTY) == LIB_SHA and sha(FAX_PROOF) == FAX_PROOF_SHA
            and "SAT proof finished - no model found: SUCCESS!" in FAX_PROOF.read_text(),
            "Frozen FAX1 Liberty proof changed")
    receipt = {name + ".json": equivalence[name + "_sha256"] for name in proof_names}
    receipt.update({"artifact_integrity.json": INTEGRITY_SHA, "equivalence.json": integrity["equivalence_sha256"],
                    "booth_bits.json": template_sha, "yosys": yosys_sha, "techmap.v": TECHMAP_SHA,
                    "liberty": LIB_SHA, "library_sat.log": FAX_PROOF_SHA})
    return load(template_path)["modules"]["booth32"], receipt


def template_circuit(module):
    graph = Graph(module)
    ports = {name: port["bits"] for name, port in module["ports"].items()}
    require({key: len(bits) for key, bits in ports.items()} == {"x": 32, "b": 32, "p": 64}
            and len(set(ports["x"] + ports["b"] + ports["p"])) == 128,
            "Unexpected Booth bit interface")
    bits, live = graph.cone(ports["p"])
    actual = set(graph.result[name][0] for name in live)
    require(all(graph.cells[name]["type"] in BOOTH_PRIMITIVES
                and len(graph.result[name]) == 1 for name in live)
            and bits <= graph.defined() and set(ports["p"]) <= actual
            and len(actual) == len(live)
            and actual.isdisjoint(ports["x"] + ports["b"]),
            "Booth output cone is not a defined scalar primitive DAG")
    return ports, {name: graph.cells[name] for name in sorted(live)}, sorted(actual - set(ports["p"]))


def remap_cell(cell, binding):
    return dict(cell, connections={pin: [binding[bit] for bit in bits]
                                   for pin, bits in cell["connections"].items()})


def bind_product(ports, original, internal, internal_values):
    return {**{value: value for value in TWO_STATE},
            **dict(zip(ports["x"], original["A"])), **dict(zip(ports["b"], original["B"])),
            **dict(zip(ports["p"], original["Y"])), **dict(zip(internal, internal_values))}


def graft(word, products, template, out):
    before = word["modules"]["tc"]
    ports, gates, internal = template_circuit(template)
    old_bits = {bit for obj in (*before["ports"].values(), *before["netnames"].values())
                for bit in obj["bits"] if isinstance(bit, int)}
    old_bits.update(bit for cell in before["cells"].values()
                    for bits in cell["connections"].values() for bit in bits if isinstance(bit, int))
    cursor = max(old_bits) + 1
    cells = dict(before["cells"])
    netnames = dict(before["netnames"])
    for index, target in enumerate(products):
        bank = "$joint100$booth$%d$" % index
        del cells[target["cell"]]
        fresh = list(range(cursor, cursor + len(internal)))
        cursor += len(internal)
        binding = bind_product(ports, target["pins"], internal, fresh)
        require(bank not in netnames, f"Existing net collision at {bank}")
        netnames[bank] = {"hide_name": 1, "bits": fresh, "attributes": {}}
        for gate_index, cell in enumerate(gates.values()):
            name = bank + str(gate_index)
            require(name not in cells, f"Existing cell collision at {name}")
            cells[name] = remap_cell(cell, binding)
    trial_path = out / "trial.json"
    trial_path.write_text(json.dumps(dict(word, modules={"tc": dict(before, cells=cells, netnames=netnames)}),
                                    separators=(",", ":")) + "\n")
    checked = load(trial_path)
    after = checked["modules"]["tc"]
    require({key: val for key, val in before.items() if key not in {"netnames", "cells"}} ==
            {key: val for key, val in after.items() if key not in {"netnames", "cells"}},
            "The graft changed the shell module or its ports")
    require(all(after["netnames"].get(name) == alias for name, alias in before["netnames"].items()),
            "The graft changed a shell signal alias")
    removed = {target["cell"] for target in products}
    shell = {name: cell for name, cell in before["cells"].items() if name not in removed}
    require(all(after["cells"].get(name) == cell for name, cell in shell.items()),
            "The graft changed a shell cell")

    # Recover each copy from the serialized bit IDs and compare every primitive.
    observed = Graph(after)
    require(len(after["netnames"]) == len(before["netnames"]) + len(products)
            and len(after["cells"]) == len(shell) + len(products) * len(gates),
            "The graft emitted unrelated wires or cells")
    used = set(old_bits)
    defined = observed.defined()
    for index, target in enumerate(products):
        bank = "$joint100$booth$%d$" % index
        alias = after["netnames"][bank]
        fresh = alias["bits"]
        require(alias == {"hide_name": 1, "bits": fresh, "attributes": {}}
                and len(set(fresh)) == len(fresh) == len(internal) and used.isdisjoint(fresh),
                f"Booth internal wires alias the shell or another copy at {bank}")
        used.update(fresh)
        bindings = bind_product(ports, target["pins"], internal, fresh)
        for gate_index, old_gate in enumerate(gates.values()):
            name = bank + str(gate_index)
            new_gate = after["cells"][name]
            require(new_gate == remap_cell(old_gate, bindings)
                    and observed.drivers[new_gate["connections"]["Y"][0]] == [(name, "Y")],
                    f"Nonisomorphic Booth primitive or double drive at {name}")
        require(set(target["pins"]["Y"]) <= defined, f"Undefined Booth result at {bank}")

    return {"products": products, "exact_product_bits": 64 * len(products),
            "unchanged_shell_cells": len(shell), "unchanged_aliases": len(before["netnames"]),
            "two_state_primary_bits": len(observed.inputs), "output_port_bits": sum(
                len(port["bits"]) for port in before["ports"].values() if port["direction"] == "output"),
            "template_live_primitives": len(gates), "checked_clone_primitives": len(products) * len(gates),
            "identical_multiplicand_classes": len({tuple(target["pins"]["A"]) for target in products}),
            "word_cell_semantics": "Y = (signed32(A) * signed32(B)) modulo 2^64",
            "trial_sha256": sha(trial_path)}


def run_yosys(yosys, out, label, commands):
    script = out / (label + ".ys")
    timing = out / (label + ".time")
    script.write_text("\n".join(commands) + "\n")
    command = ["/usr/bin/time", "-f", "%e %M", "-o", timing.name, str(yosys), "-QT", "-s", script.name]
    with (out / (label + ".log")).open("wb") as log:
        subprocess.run(command, cwd=out, env=dict(os.environ, YOSYS_MAX_THREADS="4"),
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    wall, rss = timing.read_text().split()
    return {"script_sha256": sha(script), "wall_s": float(wall), "peak_rss_kib": int(rss)}


def treat(word_path, yosys, out):
    started = time.monotonic()
    out.mkdir(parents=True, exist_ok=True)
    report_path = out / "report.json"
    word_bytes = word_path.read_bytes()
    result = {"word_sha256": hashlib.sha256(word_bytes).hexdigest()}
    if report_path.exists():
        report = load(report_path)
        require(report["word_sha256"] == result["word_sha256"], "Wide report is for a different word checkpoint")
        if report["status"] == "applied":
            for name, key in (("premap.v", "premap_sha256"), ("fax_instances.txt", "fax_sha256"),
                              ("certificate.json", "proof_sha256")):
                require(sha(out / name) == report[key], f"Wide result changed: {name}")
        return report

    word = json.loads(word_bytes)
    graph = Graph(word["modules"]["tc"])
    products, exact_count, excluded = select_products(graph)
    result.update({"exact_signed_product_count": exact_count, "product_count": len(products),
                   "excluded_products": excluded, "fax_count": 0})
    if products:
        require(set(word["modules"]) == {"tc"}, "Wide trial requires a single tc module")
        template, receipts = frozen_kernel(yosys)
        graft_proof = graft(word, products, template, out)
        lowered = run_yosys(yosys, out, "lower", [
            "read_json trial.json", "techmap", "opt -fast", "hierarchy -check", "stat", "check -assert",
            "write_verilog -noattr raw_premap.v", "design -reset", "read_verilog raw_premap.v",
            "hierarchy -check -top tc", "check -assert", "write_json raw_premap.json",
        ])
        original = Graph(load(out / "raw_premap.json")["modules"]["tc"])
        selection = protect(original, LIBERTY, out)
        reread = run_yosys(yosys, out, "reread", [
            f'read_liberty -lib "{LIBERTY}"', "read_verilog premap.v", "hierarchy -check -top tc",
            "check -assert", "write_json checked_premap.json",
        ])
        final = Graph(load(out / "checked_premap.json")["modules"]["tc"])
        fax_proof = verify_fax(original, final, LIBERTY, out)
        result.update(status="applied", proof_status="PASS", fax_count=fax_proof["fax_count"],
                      premap_sha256=sha(out / "premap.v"), fax_sha256=sha(out / "fax_instances.txt"),
                      lower=lowered, reread=reread)
        certificate = {"proof": "PASS", "word_sha256": result["word_sha256"], "frozen_proofs": receipts,
                       "graft": graft_proof, "fax_selection": selection, "fax": fax_proof,
                       "raw_premap_sha256": sha(out / "raw_premap.v"),
                       "raw_premap_graph_sha256": sha(out / "raw_premap.json"),
                       "protected_premap_graph_sha256": sha(out / "checked_premap.json"),
                       "premap_sha256": result["premap_sha256"], "fax_sha256": result["fax_sha256"]}
        write(out / "certificate.json", certificate)
        result["proof_sha256"] = sha(out / "certificate.json")
    else:
        result.update(status="no_applicable", proof_status="not_applicable")
    result.update(wall_s=round(time.monotonic() - started, 3),
                  peak_rss_kib=max(resource.getrusage(which).ru_maxrss
                                   for which in (resource.RUSAGE_SELF, resource.RUSAGE_CHILDREN)))
    pending = out / "report.json.pending"
    write(pending, result)
    pending.replace(report_path)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--word", type=Path, required=True)
    parser.add_argument("--yosys", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    result = treat(args.word.resolve(), args.yosys.resolve(), args.out.resolve())
    print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
