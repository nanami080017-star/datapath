"""Run the two-factor and three-addend candidates together and capture word RTLIL."""
import argparse
from collections import Counter
import re

from common import CASES, CPU_GROUPS, PLUGIN, PREFIX, SETTINGS, THREADS, YOSYS
from common import bind_case, frozen_dir, load, sha, timed, verify_inputs, write

PRE_OFFER = "2.19.5"
PRE_TECHMAP = "2.20"
CHECKPOINTS = (("pre_offer", PRE_OFFER), ("word", PRE_TECHMAP))
EXPERIMENTAL_KINDS = ("product_extract", "sum_value", "sum_csa", "binding_sum_value", "binding_sum_csa")


def pass_records(text):
    records = []
    current = {"quotes": [], "accepts": [], "applies": [], "module": []}
    for line in text.splitlines():
        if not line.startswith("NATIVE_SHARE "):
            continue
        event, _, data = line[len("NATIVE_SHARE "):].partition(" ")
        if event in ("quote", "accept"):
            current[event + "s"].append(dict(token.split("=", 1) for token in data.split()))
        elif event == "apply":
            current["applies"].append(data)
        elif event.startswith("module="):
            current["module"].append(dict(token.split("=", 1) for token in f"{event} {data}".split()))
        elif event.startswith("runtime_s="):
            current["runtime_s"] = float(event.split("=", 1)[1])
            records.append(current)
            current = {"quotes": [], "accepts": [], "applies": [], "module": []}
    for record in records:
        assert len(record["accepts"]) == sum(int(module["commits"]) for module in record["module"])
    return records


def wide_cells(model):
    found = []
    for module_name, module in model["modules"].items():
        for name, cell in module.get("cells", {}).items():
            if cell["type"] not in ("$mul", "$macc_v2"):
                continue
            parameters = cell["parameters"]

            def matches(**required):
                return all(
                    raw == format(value, "b").zfill(len(raw))
                    for key, value in required.items()
                    for raw in [parameters[key]]
                )

            if cell["type"] == "$macc_v2":
                if not matches(NPRODUCTS=1, NADDENDS=0, PRODUCT_NEGATED=0, A_WIDTHS=32, B_WIDTHS=32):
                    continue
            elif not matches(A_WIDTH=32, B_WIDTH=32):
                continue
            if not matches(A_SIGNED=1, B_SIGNED=1, Y_WIDTH=64):
                continue
            conn = cell["connections"]
            if (len(conn["A"]), len(conn["B"]), len(conn["Y"])) == (32, 32, 64):
                found.append({"module": module_name, "cell": name, "type": cell["type"]})
    return found


def captured_execution(name, command, out):
    # The original four-core pool was verified at launch. Its per-case affinity
    # is absent from capture logs, which carry the Yosys command and measurements.
    log = (out / f"{name}.log").read_text(errors="replace")
    elapsed, rss = (out / f"{name}.time").read_text().strip().split(",")
    assert "End of script." in log, out / f"{name}.log"
    return {
        "yosys_command_without_wrapper": list(map(str, command)),
        "exit": 0, "wall_s": float(elapsed), "peak_kib": int(rss), "recovered_capture": True,
    }


def frontend(case, cpus, env, frozen, manifest, complete_capture=False):
    out = CASES / case / "word"
    out.mkdir(parents=True, exist_ok=True)
    report = out / "frontend.json"
    original_flow, source_hash = bind_case(case, frozen)
    control = frozen_dir(case) / "premap.v"
    control_hash = sha(control)
    if report.exists():
        evidence = load(report)
        assert evidence["case"] == case and evidence["rtl_sha256"] == source_hash
        assert evidence["candidate_plugin_sha256"] == manifest["candidate_plugin_sha256"]
        assert evidence["frozen_native_premap_sha256"] == control_hash
        if evidence["status"] == "ready":
            assert sha(out / "premap.v") == evidence["premap_sha256"]
            assert sha(out / "word.json") == evidence["checkpoints"]["word.json"]
        return evidence
    flow = out / "flow.ys"
    script = PREFIX + original_flow.read_text()
    if complete_capture:
        assert flow.read_text() == script, flow
    else:
        flow.write_text(script)
    checkpoints = [arg for name, header in CHECKPOINTS for arg in ("-P", f"{header}:{name}.il")]
    command = [YOSYS, "-g", "-m", PLUGIN, *checkpoints, "-s", flow.name]
    execution = (captured_execution("yosys", command, out) if complete_capture else
                 timed("yosys", command, out, cpus, env))
    evidence = {
        "schema_version": 1, "case": case, "settings": SETTINGS,
        "threads": THREADS, "physical_cpus": None if complete_capture else cpus,
        "rtl_sha256": source_hash,
        "candidate_plugin_sha256": manifest["candidate_plugin_sha256"],
        "yosys_sha256": manifest["tool_sha256"]["yosys"],
        "frozen_archive_manifest_sha256": manifest["archive_manifest_sha256"],
        "frozen_flow_sha256": sha(original_flow), "flow_sha256": sha(flow),
        "frozen_native_premap_sha256": control_hash, "yosys": execution,
    }
    log = (out / "yosys.log").read_text(errors="replace")
    evidence["passes"] = record = pass_records(log)
    evidence["candidate_quotes"] = dict(Counter(x["kind"] for p in record for x in p["quotes"]))
    evidence["accepts"] = dict(Counter(x["kind"] for p in record for x in p["accepts"]))
    evidence["experimental_commits"] = sum(evidence["accepts"].get(k, 0) for k in EXPERIMENTAL_KINDS)
    evidence["native_pass_s"] = sum(p["runtime_s"] for p in record)
    if execution["exit"]:
        evidence["status"] = "synthesis_failed"
    else:
        assert f"{PRE_OFFER}. Executing OPT_MERGE pass" in log
        assert f"{PRE_TECHMAP}. Executing TECHMAP pass (map to technology primitives)" in log
        assert "Found and reported 0 problems." in log
        convert = "design -reset; ".join(f"read_rtlil {name}.il; write_json {name}.json; "
                                         for name, _ in CHECKPOINTS).strip("; ")
        command = [YOSYS, "-p", convert]
        evidence["convert"] = (captured_execution("convert", command, out) if complete_capture else
                               timed("convert", command, out, cpus, env))
        assert evidence["convert"]["exit"] == 0, out / "convert.log"
        evidence["status"] = "ready"
        evidence["premap_sha256"] = sha(out / "premap.v")
        evidence["changed_premap"] = control_hash != evidence["premap_sha256"]
        evidence["checkpoints"] = {f"{name}.{ext}": sha(out / f"{name}.{ext}")
                                   for name, _ in CHECKPOINTS for ext in ("il", "json")}
        evidence["checkpoint_headers"] = dict(CHECKPOINTS)
        evidence["signed_wide_probe"] = wide_cells(load(out / "word.json"))
    write(report, evidence)
    return evidence


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case")
    parser.add_argument("--slot", type=int, default=0, choices=range(len(CPU_GROUPS)))
    args = parser.parse_args()
    cpus = CPU_GROUPS[args.slot]
    frozen, manifest, env = verify_inputs([cpus])
    found = frontend(args.case, cpus, env, frozen, manifest)
    print(found["case"], found["status"], found.get("changed_premap"), found["accepts"],
          len(found.get("signed_wide_probe", ())), found["yosys"]["wall_s"], found["yosys"]["peak_kib"],
          flush=True)
