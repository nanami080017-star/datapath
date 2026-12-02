"""Check matrix RTL rewrites with structural assertions and SAT."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[2]
YOSYS = ROOT / "tools/local/bin/yosys"
PLUGIN = ROOT / "build/matrix_decomp/matrix_decomp.so"
ARITHMETIC = TESTS / "arithmetic.v"
BINDING = TESTS / "binding.v"
LIFTING = TESTS / "lifting.v"
AFFINE = TESTS / "affine.v"
BINDING_HIGH_UNDEF = TESTS / "binding_high_undef.il"

# Module, surviving products, surviving adds, and the intended factor decisions.
ARITHMETIC_CASES = (
    ("conditional_factor", 1, 1, {"adopted": 1, "conditional": 1, "shared": 1}),
    ("signed_factor", 1, 1, {"adopted": 1}),
    ("unsigned_exact_factor", 1, 0, {"adopted": 1}),
    ("truncated_no_factor", 2, 1, {"adopted": 0, "skipped_precision": 1}),
    ("truncated_modulo_factor", 1, 0, {"adopted": 1}),
    ("external_use_factor", 2, 1, {"adopted": 0, "skipped_external_use": 1}),
    ("negative_gain_no_factor", 2, 1, {"adopted": 0, "skipped_cost": 1}),
    ("reverse_sub_factor", 1, 1, {"adopted": 1, "conditional": 1, "shared": 1}),
    ("binding_dependency", 2, 1, {"adopted": 0}),
    ("partial_external_use_factor", 2, 1, {"adopted": 1, "shared": 1}),
    ("conditional_fresh_factor", 1, 1, {"adopted": 1, "conditional": 1, "shared": 0}),
    ("unsigned_view_no_factor", 2, 1, {"adopted": 0, "skipped_precision": 1}),
    ("mixed_sign_factor", 1, 1, {"adopted": 1}),
    ("mixed_sign_no_factor", 2, 1, {"adopted": 0}),
    ("two_factored_rows", 2, 1, {"adopted": 2, "shared": 1}),
    ("joint_three_routes", 1, 0, {"adopted": 1, "joint_accepted": 1}),
    ("joint_independent_side", 2, 1, {"adopted": 0, "joint_skipped_cost": 1}),
    ("joint_overlapping_side", 2, 1, {"adopted": 0, "joint_skipped_no_binding": 1}),
)
STRICT_CASES = (
    ("undef_product_high", 2, 1, {"adopted": 0}),
    ("undef_reused_sum_high", 1, 2, {"adopted": 1, "shared": 0}),
    ("undef_reused_mux_high", 1, 2, {"adopted": 1, "shared": 0}),
)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def metrics(log, prefix, module):
    marker = f"{prefix} module={module} "
    (line,) = (line[len(marker):] for line in log.splitlines() if line.startswith(marker))
    return dict(field.split("=", 1) for field in line.split())


def run_case(out, source, name, products, adds, *, subs=None, strict=False):
    script = out / f"{source.stem}_{name}.ys"
    graph = script.with_suffix(".json")
    snapshot = (f'write_json "{graph}"',) if source in (BINDING, LIFTING) else ()
    opt_expr = "opt_expr -keepdc" if strict else "opt_expr"
    reader, preparation = ("read_rtlil", ()) if source.suffix == ".il" else (
        "read_verilog", ("proc", opt_expr, "opt_clean", "opt_merge"),
    )
    counts = [
        f"select -assert-count {count} {name}/t:${kind}"
        for kind, count in (("mul", products), ("add", adds), ("sub", subs))
        if count is not None
    ]
    miter_options = "-equiv -make_outputs -flatten" if strict else "-equiv -ignore_gold_x -flatten"
    stages = (
        f'{reader} "{source}"', f"hierarchy -top {name}", *preparation,
        f"copy {name} gold", f"matrix_decomp {name}", f"check -assert {name}", f"scc -expect 0 {name}",
        *counts, *snapshot, f"rename {name} gate",
        f"miter {miter_options} gold gate equiv", "hierarchy -top equiv",
        "sat -enable_undef -set-def-inputs -verify -prove trigger 0 -show-inputs -show-outputs equiv",
    )
    script.write_text("\n".join(stages) + "\n")
    log = script.with_suffix(".log")
    with log.open("w") as stream:
        command = [YOSYS, "-QT", "-m", PLUGIN, "-s", script]
        result = subprocess.run(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{name}: see {log}")
    text = log.read_text()
    assert "SAT proof finished - no model found: SUCCESS!" in text, log
    return text


def check_disjoint_route(out):
    name = "disjoint_route"
    log = run_case(out, BINDING, name, 0, 1)
    data = metrics(log, "MATRIX_DECOMP", name)
    assert int(data["bindings_add"]) == 1
    graph = json.loads((out / f"{BINDING.stem}_{name}.json").read_text())["modules"][name]
    ports = {key: conn["bits"] for key, conn in graph["ports"].items()}
    cells = graph["cells"].values()
    (adder,) = (cell["connections"] for cell in cells if cell["type"] == "$add")
    adder_ports = [adder["A"], adder["B"]]
    adder_ports.remove(ports["a"])
    (routed,) = adder_ports
    (route,) = (cell["connections"] for cell in cells
                if cell["type"] == "$mux" and set(cell["connections"]["Y"]) == set(routed))
    # The packed MUX may store bits in a different order from the adder port.
    connection_order = [route["Y"].index(bit) for bit in routed]
    assert route["S"] == ports["s"]
    assert [route["A"][i] for i in connection_order] == ports["c"]
    assert [route["B"][i] for i in connection_order] == ports["b"]


def check_undefined_control(out):
    name = "undefined_control"
    log = run_case(out, BINDING, name, 2, 0)
    data = metrics(log, "MATRIX_DECOMP", name)
    assert int(data["bindings_mul"]) == 0 and int(data["skipped_overlap"]) == 1


def output_driver(cells, signal, expected_type, context):
    (cell,) = (cell for cell in cells if cell["connections"].get("Y") == signal)
    assert cell["type"] == expected_type, (context, cell["type"], expected_type)
    return cell["connections"]


def check_lifting(out):
    cases = (
        ("lift_multi_consumers", 3, ("y0", "y1", "y2"), 3),
        ("lift_preserve_bypass", 3, ("y1",), 2),
        ("lift_preserve_singleton", 2, ("y",), 1),
        ("lift_undefined_control", 2, (), 0),
    )
    for name, products, outputs, selectors in cases:
        log = run_case(out, LIFTING, name, products, 0, strict=True)
        graph = json.loads((out / f"{LIFTING.stem}_{name}.json").read_text())["modules"][name]
        ports = {key: conn["bits"] for key, conn in graph["ports"].items()}
        cells = graph["cells"].values()
        for port in outputs:
            output_driver(cells, ports[port], "$mul", f"{name}/{port}")
        if "product" in ports:
            original = output_driver(cells, ports["product"], "$mul", f"{name}/product")
            assert sorted((original["A"], original["B"])) == sorted((ports["a"], ports["b"])), name
        if name == "lift_preserve_bypass":
            bypass = output_driver(cells, ports["y0"], "$mux", f"{name}/y0")
            assert bypass["S"] == ports["bypass"] and bypass["B"] == ports["raw"], name
            output_driver(cells, bypass["A"], "$mul", f"{name}/bypass false branch")
        if name == "lift_undefined_control":
            output_driver(cells, ports["y"], "$mux", f"{name}/y")
        data = metrics(log, "MATRIX_LIFT", name)
        assert int(data["selectors"]) == selectors and bool(int(data["adopted"])) == bool(selectors), name
        print(f"{name}: PASS")
    return len(cases)


def check_affine(out):
    cases = ("affine_typed", "affine_fanout", "affine_mixed_roots")
    for name in cases:
        log = run_case(out, AFFINE, name, 0, None, strict=True)
        if name == "affine_mixed_roots":
            widths = {int(dict(field.split("=", 1) for field in line.split()[1:])["width"])
                      for line in log.splitlines() if line.startswith("MATRIX_AFFINE_ROW ")}
            assert widths == {4, 6}, widths
        if name == "affine_typed":
            rows = (line for line in log.splitlines() if line.startswith("MATRIX_AFFINE_ROW "))
            assert any(int(dict(field.split("=", 1) for field in line.split()[1:])["source_cells"]) > 1
                       for line in rows), name
        print(f"{name}: PASS")
    return len(cases)


def check_product_joint(out):
    name = "product_joint_fanout"
    log = run_case(out, ARITHMETIC, name, None, 0, strict=True)
    joint = metrics(log, "MATRIX_PRODUCT_JOINT", name)
    assert (joint["cuts"], joint["moved_products"], joint["multipliers"]) == ("2", "3", "5"), name
    print(f"{name}: PASS")


def check_product_pair_joint(out):
    name = "product_pair_joint_fanout"
    log = run_case(out, ARITHMETIC, name, 3, 0, strict=True)
    joint = metrics(log, "MATRIX_PRODUCT_PAIR_JOINT", name)
    assert (joint["cuts"], joint["moved_products"], joint["multipliers"]) == ("2", "3", "2"), name
    print(f"{name}: PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Directory for scripts, logs, and test provenance")
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True)
    paths = (YOSYS, PLUGIN, ARITHMETIC, BINDING, LIFTING, BINDING_HIGH_UNDEF, Path(__file__).resolve())
    (out / "sha256.json").write_text(json.dumps(
        {str(path.relative_to(ROOT)): sha(path) for path in paths}, indent=2) + "\n")
    for cases, strict in ((ARITHMETIC_CASES, False), (STRICT_CASES, True)):
        for name, products, adds, expected in cases:
            log = run_case(out, ARITHMETIC, name, products, adds, strict=strict)
            actual = metrics(log, "MATRIX_FACTOR", name)
            assert all(int(actual[key]) == value for key, value in expected.items()), name
            if name == "binding_dependency":
                assert int(metrics(log, "MATRIX_DECOMP", name)["skipped_dependency"]) > 0
            print(f"{name}: PASS")
    check_disjoint_route(out)
    print("disjoint_route: PASS")
    check_undefined_control(out)
    print("undefined_control: PASS")
    run_case(out, BINDING_HIGH_UNDEF, "tc", 1, 1, subs=1, strict=True)
    print("binding_high_undef: PASS")
    lifting_cases = check_lifting(out)
    affine_cases = check_affine(out)
    check_product_joint(out)
    check_product_pair_joint(out)
    total = len(ARITHMETIC_CASES) + len(STRICT_CASES) + 5 + lifting_cases + affine_cases
    print(f"{total}/{total} structural and SAT checks passed. Logs: {out}")


if __name__ == "__main__":
    main()
