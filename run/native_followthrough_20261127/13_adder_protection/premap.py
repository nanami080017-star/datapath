"""Replace disjoint scalar adder cuts and certify their exact boundary bindings."""
from collections import Counter, defaultdict
from itertools import product
from pathlib import Path
import sys

WIDE = Path(__file__).resolve().parent.parent / "12_joint100/wide"
sys.path.insert(0, str(WIDE))
from protect_fa import (FIELDS, FOOTPRINT, GATE_OP, area_gain, interface_binding, patterns,
                        primitive_lines, removals, require_gate, signal_names, PRIMITIVE)
from treat_wide import Graph, TOTAL

TOTAL.add("HAX1")
INPUTS = {"FAX1": ("A", "B", "C"), "HAX1": ("A", "B")}
OUTPUTS = {"YS": "S", "YC": "M"}
OPS = {"^": "$xor", "&": "$and", "|": "$or"}
FA = [("P", "^", "A", "B"), ("U", "&", "A", "B"), ("V", "&", "P", "C"),
      ("S", "^", "P", "C"), ("M", "|", "U", "V")]
HA = [("S", "^", "A", "B"), ("M", "&", "A", "B")]


def adder_cells(graph):
    return {name: cell["type"] for name, cell in graph.cells.items() if cell["type"] in INPUTS}


def half_patterns(gates, names):
    by_pair = defaultdict(list)
    for output, (op, args) in gates.items():
        if op == "&":
            by_pair[frozenset(names[arg] for arg in args)].append(output)
    for sum_net, (op, args) in gates.items():
        if op == "^" and len(args) == 2:
            for carry_net in by_pair.get(frozenset(names[arg] for arg in args), ()):
                a, b = sorted(args)
                yield a, b, sum_net, carry_net


def select(graph, source, lookup):
    names = signal_names(graph)
    gates = {}
    for out, (op, args) in primitive_lines(source).items():
        if not {out, *args} <= names.keys() or len(args) != 2:
            continue
        bit = names[out]
        drivers = graph.drivers.get(bit, ())
        if (bit not in graph.inputs and len(drivers) == 1 and drivers[0][1] == "Y"
                and graph.cells[drivers[0][0]]["type"] == OPS[op]):
            gates[out] = op, args
    known = graph.defined()
    live, _ = graph.cone(graph.outputs)
    seen = set()
    selected = []
    counts = Counter()
    forms = [
        ("FAX1", patterns(gates), FIELDS, FOOTPRINT, FA, "protect_fa"),
        ("HAX1", half_patterns(gates, names), ("A", "B", "S", "M"), ("S", "M"), HA, "protect_ha"),
    ]
    for kind, candidates, fields, footprint, layout, prefix in forms:
        ranked = []
        for signals in candidates:
            nets = dict(zip(fields, (names[signal] for signal in signals)))
            occupied = {nets[role] for role in footprint}
            args = {nets[role] for role in INPUTS[kind]}
            if (len(occupied) != len(footprint) or len(args) != len(INPUTS[kind])
                    or not args <= known or not {nets["S"], nets["M"]} <= live):
                continue
            for output, op, a, b in layout:
                require_gate(graph, nets[output], OPS[op], nets[a], nets[b])
            removed = removals(graph, nets) if kind == "FAX1" else footprint
            gain = (area_gain(lookup, removed) if kind == "FAX1" else
                    lookup["XOR2X1"] + lookup["AND2X1"] - lookup["HAX1"])
            if gain > 0:
                ranked.append((gain, signals, occupied, removed))
        # The FA rule keeps its original area order and tie-break. A HA may use residual gates.
        for gain, signals, occupied, removed in sorted(ranked, key=lambda row: (-row[0], row[1])):
            if occupied & seen:
                continue
            seen.update(occupied)
            instance = f"{prefix}_{counts[kind]:05}"
            assert instance not in graph.cells, instance
            counts[kind] += 1
            selected.append({"type": kind, "instance": instance, "signals": dict(zip(fields, signals)),
                             "removed": list(removed), "standalone_gain": str(gain)})
    return selected


def bound_pins(row):
    signals = row["signals"]
    return {**{pin: signals[pin] for pin in INPUTS[row["type"]]},
            **{pin: signals[role] for pin, role in OUTPUTS.items()}}


def rewrite(source, selected):
    removed = {row["signals"][role] for row in selected for role in row["removed"]}
    assert source[-1] == "endmodule\n"
    kept = [line for line in source[:-1]
            if not ((match := PRIMITIVE.fullmatch(line)) and match[1] in removed)]
    assert len(source) - 1 - len(kept) == len(removed)
    additions = []
    for row in selected:
        pins = ", ".join(f".{pin}({wire})" for pin, wire in bound_pins(row).items())
        additions.append(f"  {row['type']} {row['instance']} ({pins});\n")
    return "".join(kept + additions + source[-1:])


def verify(old, new, selected):
    binding = interface_binding(old, new)
    expected = adder_cells(old)
    names = signal_names(old)
    defined = new.defined()
    live, _ = new.cone(new.outputs)
    rows = Counter()
    used_inputs = set()
    removed_intermediates = set()
    removal_count = 0
    for row in selected:
        name, kind = row["instance"], row["type"]
        expected[name] = kind
        cells = old.drivers
        nets = {role: names[signal] for role, signal in row["signals"].items()}
        layout = FA if kind == "FAX1" else HA
        gates = [(nets[out], require_gate(old, nets[out], OPS[op], nets[a], nets[b]))
                 for out, op, a, b in layout]
        args = [nets[pin] for pin in INPUTS[kind]]
        used_inputs.update(args)
        for values in product((0, 1), repeat=len(args)):
            observed = dict(zip(args, values))
            for output, (op, a, b) in gates:
                observed[output] = GATE_OP[op](observed[a], observed[b])
            total = sum(values)
            assert (observed[nets["S"]], observed[nets["M"]]) == (total % 2, total // 2), name
            rows[kind] += 1
        removal_count += len(row["removed"])
        for role in set(row["removed"]) - {"S", "M"}:
            bit = nets[role]
            assert bit in cells and not new.drivers.get(binding[bit]), (name, role)
            removed_intermediates.add(bit)
        assert new.cells[name]["connections"] == {
            pin: [binding[names[net]]] for pin, net in bound_pins(row).items()
        }, name

    assert removed_intermediates.isdisjoint(used_inputs)
    assert adder_cells(new) == expected and len(new.cells) == len(old.cells) - removal_count + len(selected)
    for name, kind in expected.items():
        connected = new.cells[name]["connections"]
        if name in old.cells:
            assert connected == {
                pin: [binding[bit] for bit in bits] for pin, bits in old.cells[name]["connections"].items()
            }, name
        for pin in INPUTS[kind]:
            assert len(connected[pin]) == 1 and connected[pin][0] in defined, (name, pin)
        for pin in OUTPUTS:
            bit, = connected[pin]
            assert bit in live and new.drivers[bit] == [(name, pin)], (name, pin)
    return {"protected": dict(Counter(expected.values())), "truth_rows": dict(rows),
            "removed_primitives": removal_count, "live_outputs": 2 * len(expected)}
