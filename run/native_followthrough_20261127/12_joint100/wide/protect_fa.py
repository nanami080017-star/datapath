"""Select and verify the archived five-primitive FAX1 replacement rule."""
from collections import Counter, defaultdict
from decimal import Decimal
from itertools import product
import json
import operator
import re

WORD = r"[A-Za-z_]\w*(?:\[\d+\])?"
PRIMITIVE = re.compile(fr"  assign ({WORD}) = ({WORD}) ([&|^]) ({WORD});\n")
FAX = re.compile(fr"  FAX1 (fa_\d+) \(\.A\(({WORD})\), \.B\(({WORD})\), \.C\(({WORD})\), "
                 fr"\.YS\(({WORD})\), \.YC\(({WORD})\)\);\n")
AREA_CELL = re.compile(r"^cell\s*\(\s*(\w+)\s*\)\s*\{(.*?)(?=^cell\s*\(|\Z)", re.M | re.S)
AREA = re.compile(r"^area\s*:\s*([0-9.]+);", re.M)
BITS = tuple(product((0, 1), repeat=3))
GATE_OP = {"$and": operator.and_, "$or": operator.or_, "$xor": operator.xor}
FAX_PINS = ("A", "B", "C", "YS", "YC")
FIELDS = ("A", "B", "C", "S", "M", "P", "U", "V")
FOOTPRINT = ("S", "M", "P", "U", "V")
AREA_KIND = {"S": "XOR2X1", "M": "OR2X1", "P": "XOR2X1", "U": "AND2X1", "V": "AND2X1"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def areas(liberty):
    return {name: Decimal(AREA.search(body)[1]) for name, body in AREA_CELL.findall(liberty.read_text())}


def public_nets(graph):
    return {name: wire for name, wire in graph.module["netnames"].items() if not wire["hide_name"]}


def signal_names(graph):
    result = {}
    for name, wire in public_nets(graph).items():
        bits = wire["bits"]
        start = wire.get("offset", 0)
        indices = range(start, start + len(bits))
        if wire.get("upto"):
            indices = reversed(indices)
        for index, bit in zip(indices, bits):
            result[f"{name}[{index}]"] = bit
        if len(bits) == 1 and not start:
            result[name] = bits[0]
    return result


def primitive_lines(lines):
    return {match[1]: (match[3], frozenset((match[2], match[4])))
            for line in lines if (match := PRIMITIVE.fullmatch(line))}


def patterns(gates):
    by_op = defaultdict(list)
    for signal, expression in gates.items():
        by_op[expression].append(signal)
    for s, (kind, args) in gates.items():
        if kind != "^" or len(args) != 2:
            continue
        for p in args:
            if p not in gates:
                continue
            p_kind, ab = gates[p]
            if p_kind != "^" or len(ab) != 2:
                continue
            c, = args - {p}
            a, b = sorted(ab)
            if c in ab:
                continue
            for u in by_op.get(("&", ab), ()):
                for v in by_op.get(("&", args), ()):
                    for m in by_op.get(("|", frozenset((u, v))), ()):
                        yield (a, b, c, s, m, p, u, v)


def removals(graph, nets):
    removed = ["S", "M"]
    for role in ("V", "U", "P"):
        bit = nets[role]
        deleted_drivers = {graph.drivers[nets[x]][0][0] for x in removed}
        if bit not in graph.outputs and graph.users[bit] <= deleted_drivers:
            removed.append(role)
    return removed


def area_gain(lookup, roles):
    return sum(lookup[AREA_KIND[role]] for role in roles) - lookup["FAX1"]


def fax_line(row):
    a, b, c, s, m = (row["signals"][role] for role in ("A", "B", "C", "S", "M"))
    return f"  FAX1 {row['instance']} (.A({a}), .B({b}), .C({c}), .YS({s}), .YC({m}));\n"


def protect(graph, liberty, out):
    source = (out / "raw_premap.v").read_text().splitlines(keepends=True)
    lookup = areas(liberty)
    names = signal_names(graph)
    known = graph.defined()
    live, _ = graph.cone(graph.outputs)
    candidates = list(patterns(primitive_lines(source)))
    qualified = []
    blocked = Counter()
    for signals in candidates:
        nets = dict(zip(FIELDS, (names[z] for z in signals)))
        footprint = {nets[role] for role in FOOTPRINT}
        if len(footprint) != len(FOOTPRINT) or len({nets[z] for z in ("A", "B", "C")}) != 3:
            blocked["aliased_pattern"] += 1
        elif not {nets[z] for z in ("A", "B", "C")} <= known:
            blocked["undefined_input"] += 1
        elif not {nets["S"], nets["M"]} <= live:
            blocked["dead_output"] += 1
        else:
            removed = removals(graph, nets)
            gain = area_gain(lookup, removed)
            if gain > 0:
                qualified.append((gain, signals, footprint, removed))
            else:
                blocked["nonpositive_area"] += 1

    rows = []
    seen = set()
    omitted = set()
    # Resolve overlapping eligible patterns by descending local area gain.
    for gain, signals, footprint, removed in sorted(qualified, key=lambda entry: (-entry[0], entry[1])):
        if seen & footprint:
            blocked["overlap"] += 1
            continue
        seen.update(footprint)
        expressions = dict(zip(FIELDS, signals))
        omitted.update(expressions[role] for role in removed)
        rows.append({"instance": f"fa_{len(rows):05}", "signals": expressions,
                     "removed": removed, "standalone_gain": str(gain)})

    require(source[-1] == "endmodule\n", "Unexpected final module boundary")
    kept = [line for line in source[:-1]
            if not ((match := PRIMITIVE.fullmatch(line)) and match[1] in omitted)]
    (out / "premap.v").write_text("".join(kept + [fax_line(row) for row in rows] + source[-1:]))
    (out / "fax_instances.txt").write_text("".join(row["instance"] + "\n" for row in rows))
    (out / "replacements.json").write_text(json.dumps(rows, indent=2) + "\n")
    return {"exact_patterns": len(candidates), "eligible_patterns": len(qualified),
            "excluded_patterns": dict(blocked), "fax_count": len(rows)}


def interface_binding(old, new):
    old_nets, new_nets = public_nets(old), public_nets(new)
    require(old_nets.keys() == new_nets.keys(), "Premap signal aliases changed")
    binding = {}
    inverse = {}
    for name, old_wire in old_nets.items():
        new_wire = new_nets[name]
        require(len(old_wire["bits"]) == len(new_wire["bits"]) and all(
            old_wire.get(key, 0) == new_wire.get(key, 0) for key in ("signed", "offset", "upto")),
            f"Premap signal shape changed for {name}")
        for bit, mapped in zip(old_wire["bits"], new_wire["bits"]):
            require(
                type(bit) is type(mapped)
                and (isinstance(bit, int) or bit == mapped)
                and binding.setdefault(bit, mapped) == mapped
                and inverse.setdefault(mapped, bit) == bit,
                f"Premap signal alias changed for {name}",
            )
    old_ports = old.module["ports"]
    new_ports = new.module["ports"]
    require(old_ports.keys() == new_ports.keys(), "Premap ports changed")
    for name, port in old_ports.items():
        require(dict(port, bits=[binding[z] for z in port["bits"]]) == new_ports[name],
                f"Premap port binding changed for {name}")
    return binding


def require_gate(graph, output, kind, a, b):
    drivers = graph.drivers[output]
    require(len(drivers) == 1 and drivers[0][1] == "Y", f"No unique gate at {output}")
    cell = graph.cells[drivers[0][0]]
    pins = cell["connections"]
    require(cell["type"] == kind and pins["Y"] == [output]
            and sorted(pins["A"] + pins["B"], key=str) == sorted((a, b), key=str)
            and len(pins["A"]) == len(pins["B"]) == 1,
            f"Wrong gate operation or pin binding at {output}")
    return cell["type"], pins["A"][0], pins["B"][0]


def verify(old, new, liberty, out):
    rows = json.loads((out / "replacements.json").read_text())
    expect_names = [row["instance"] for row in rows]
    require((out / "fax_instances.txt").read_text().splitlines() == expect_names
            and not any(cell["type"] == "FAX1" for cell in old.cells.values())
            and {name for name, cell in new.cells.items() if cell["type"] == "FAX1"} == set(expect_names)
            and len(set(expect_names)) == len(expect_names), "Incorrect protected FAX1 list")
    lookup = areas(liberty)
    binding = interface_binding(old, new)
    names = signal_names(old)
    defined = old.defined()
    new_defined = new.defined()
    old_live, _ = old.cone(old.outputs)
    new_live, _ = new.cone(new.outputs)
    seen = set()
    removed_lines = set()
    removed_intermediates = set()
    used_inputs = set()
    formula_rows = 0
    total_gain = Decimal(0)
    for row in rows:
        expr = row["signals"]
        nets = {role: names[value] for role, value in expr.items()}
        a, b, c, s, m, p, u, v = (nets[role] for role in FIELDS)
        footprint = {s, m, p, u, v}
        require(len(footprint) == 5 and not (seen & footprint) and len({a, b, c}) == 3
                and {a, b, c} <= defined and {binding[z] for z in (a, b, c)} <= new_defined,
                f"Overlapping or undefined FAX1 cut at {row['instance']}")
        require({s, m} <= old_live and {binding[s], binding[m]} <= new_live,
                f"FAX1 output is outside the output cone at {row['instance']}")
        seen.update(footprint)
        used_inputs.update((a, b, c))
        actual = [
            (p, require_gate(old, p, "$xor", a, b)), (u, require_gate(old, u, "$and", a, b)),
            (v, require_gate(old, v, "$and", p, c)), (s, require_gate(old, s, "$xor", p, c)),
            (m, require_gate(old, m, "$or", u, v)),
        ]
        removed = removals(old, nets)
        gain = area_gain(lookup, removed)
        require(removed == row["removed"] and gain == Decimal(row["standalone_gain"]) > 0,
                f"Invalid primitive removal or Liberty gain at {row['instance']}")
        total_gain += gain
        removed_lines.update(expr[role] for role in removed)
        for role in removed[2:]:
            bit = nets[role]
            require(not new.drivers.get(binding[bit]), f"Deleted FA intermediate still has a driver: {expr[role]}")
            removed_intermediates.add(bit)
        pins = dict(zip(FAX_PINS, ([binding[z]] for z in (a, b, c, s, m))))
        fax = new.cells[row["instance"]]
        require(fax["connections"] == pins and fax["port_directions"] ==
                {"A": "input", "B": "input", "C": "input", "YS": "output", "YC": "output"},
                f"Wrong elaborated FAX1 pins at {row['instance']}")
        for x, y, z in BITS:
            values = {a: x, b: y, c: z}
            for output, (kind, left, right) in actual:
                values[output] = GATE_OP[kind](values[left], values[right])
            require((values[s], values[m]) == (x ^ y ^ z, (x + y + z) // 2),
                    f"FAX1 truth table mismatch at {row['instance']}")
            formula_rows += 1

    require(removed_intermediates.isdisjoint(used_inputs), "A FAX1 input uses a deleted intermediate")
    old_source = (out / "raw_premap.v").read_text().splitlines(keepends=True)
    new_source = (out / "premap.v").read_text().splitlines(keepends=True)
    kept_old = [line for line in old_source
                if not ((match := PRIMITIVE.fullmatch(line)) and match[1] in removed_lines)]
    kept_new = [line for line in new_source if not FAX.fullmatch(line)]
    require(kept_old == kept_new and [line for line in new_source if FAX.fullmatch(line)] ==
            [fax_line(row) for row in rows] and len(old_source) - len(kept_old) == len(removed_lines),
            "Unselected premap text changed")
    return {"fax_count": len(rows), "truth_rows": formula_rows, "removed_primitives": len(removed_lines),
            "raw_cells": len(old.cells), "protected_cells": len(new.cells),
            "standalone_gate_area_gain": str(total_gain), "two_state_primary_bits": len(new.inputs),
            "output_port_bits": sum(len(port["bits"]) for port in new.module["ports"].values()
                                    if port["direction"] == "output"),
            "live_fax_outputs": len(rows) * 2}
