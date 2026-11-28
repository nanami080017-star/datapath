"""Run the measured combined frontend and DC map-only flow from the root CLI."""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
from time import monotonic, sleep

ROOT = Path(__file__).resolve().parents[1]
FOLLOW = ROOT / "run/native_followthrough_20261127"
JOINT = FOLLOW / "12_joint100"
ADDERS = FOLLOW / "13_adder_protection"
ARCHIVE_100 = FOLLOW / "20_combined100"
ARCHIVE_4900 = FOLLOW / "21_combined5000"
BOOTH_PLUGIN = FOLLOW / "19_booth_dadda_plugin/build/booth_dadda.so"
PROTECTED_TCL = ADDERS / "dc_map_protected.tcl"

# Reference the exact measured selectors and tool configuration on bm6.
sys.dont_write_bytecode = True
sys.path[:0] = [str(path) for path in (JOINT / "runner", JOINT / "wide", ADDERS)]
from common import (ARCHIVE, DATABASE, DATASET, DC, ENROLLMENT, LIBERTY, PLUGIN,
                    PLUGIN_SOURCES, PREFIX, SETTINGS, TCL, THREADS, YOSYS, atomic_text,
                    dc_environment, load, rtl, rows, sha, timed, write)
from dc import LICENSE_BUSY, verify_dc_artifacts
from frontend import EXPERIMENTAL_KINDS, pass_records
from premap import Graph, rewrite, select
from protect_fa import areas

TOOLS = {"yosys": YOSYS, "dc_shell": DC, "dc_map.tcl": TCL, "gscl45nm.db": DATABASE,
         "gscl45nm.lib": LIBERTY}
FLOW_DEPENDENCIES = (
    YOSYS.parent.parent / "share/yosys/techmap.v",
    JOINT / "runner/common.py", JOINT / "runner/dc.py", JOINT / "runner/frontend.py",
    JOINT / "wide/protect_fa.py", JOINT / "wide/treat_wide.py", ADDERS / "premap.py",
)
# The three passes between synth and Booth replay the prefix of synth's fine stage.
COMBINED_STAGES = (
    "synth -top tc -noabc -run begin:fine", "opt -fast -full", "memory_map", "opt -full",
    "booth_dadda", "techmap", "opt -fast", "hierarchy -check", "stat", "check -assert",
    "write_verilog -noattr raw_premap.v",
)
FORMS = ("s32", "u32", "s33")
REPLACED = re.compile(r"^BOOTH_DADDA_REPLACE tc (\S+) (\S+)$", re.M)
METRIC = re.compile(r"^BOOTH_DADDA_SECONDS ([\d.]+) BOOTH_DADDA_PEAK_KIB (\d+) PRODUCTS \d+$", re.M)
COLUMNS = (
    "case", "CombArea", "elapsed_s", "front_s", "dc_s", "dc_compile_s", "front_rss_kib", "rss_kib",
    "products", *FORMS, "fax", "hax", "native_word_commits", "booth_pass_s", "mapping_origin",
    "license_retries",
)


def front_script(case):
    return PREFIX + "\n".join((f'read_verilog "{rtl(case)}"', *COMBINED_STAGES)) + "\n"


def prepare(case, out, cpus, env, manifest, manifest_sha):
    atomic_text(out / "front.ys", front_script(case))
    front = timed("front", [YOSYS, "-g", "-QT", "-m", PLUGIN, "-m", BOOTH_PLUGIN,
                            "-s", "front.ys"], out, cpus, env)
    if front["exit"]:
        raise RuntimeError(f"{case}: Yosys exited with {front['exit']}, see {out / 'front.log'}")
    log = (out / "front.log").read_text()
    ((booth_s, booth_rss),) = METRIC.findall(log)
    products = Counter(form for _, form in REPLACED.findall(log))
    accepts = Counter(row["kind"] for part in pass_records(log) for row in part["accepts"])

    started = monotonic()
    raw, target = out / "raw_premap.v", out / "premap.v"
    graph_flow = (f'read_liberty -lib "{LIBERTY}"\nread_verilog "{raw}"\n'
                  "hierarchy -check -top tc\ncheck -assert\nwrite_json input.json\n")
    atomic_text(out / "input.ys", graph_flow)
    read_input = timed("input", [YOSYS, "-QT", "-s", "input.ys"], out, cpus, env)
    if read_input["exit"]:
        raise RuntimeError(f"{case}: Yosys exited with {read_input['exit']}, see {out / 'input.log'}")
    graph = Graph(load(out / "input.json")["modules"]["tc"])
    source = raw.read_text().splitlines(keepends=True)
    selected = select(graph, source, areas(LIBERTY))
    if selected:
        atomic_text(target, rewrite(source, selected))
    else:
        target.symlink_to(raw.name)
    protection = out / "protected_instances.txt"
    atomic_text(protection, "".join(sorted(f"{row['type']} {row['instance']}\n" for row in selected)))
    adder_prep_s = monotonic() - started
    prepared = {
        "case": case, "status": "prepared",
        "artifacts": {path.name: sha(path) for path in (raw, target, protection)},
        "protected": dict(Counter(row["type"] for row in selected)),
        "removed_primitives": sum(len(row["removed"]) for row in selected),
        "products": dict(products), "native_accepts": dict(accepts),
        "physical_cpus": cpus,
        "identity": {"rtl_sha256": manifest["inputs_sha256"][str(rtl(case).relative_to(ROOT))],
                     "experiment_inputs_sha256": manifest_sha, "tool_sha256": manifest["tool_sha256"]},
        "front_s": round(front["wall_s"] + adder_prep_s, 6),
        "timing": {"yosys_front": front, "adder_input_parse": read_input, "adder_prep_s": adder_prep_s,
                   "booth_pass_s": float(booth_s), "booth_pass_peak_kib": int(booth_rss)},
    }
    write(out / "preparation.json", prepared)
    (out / "input.json").unlink()
    return prepared


def read_dc_result(dc):
    execution = dc / "execution.json"
    saved = load(execution)
    runtime = saved["runtime"]
    log = dc / f"dc_attempt_{saved['attempt']:04d}.log"
    if runtime["exit"]:
        raise RuntimeError(f"DC exited with {runtime['exit']}, see {log}")
    return {"status": "mapped", "license_retries": saved["attempt"] - 1, **runtime,
            **verify_dc_artifacts(dc, log, None)}


def map_dc(case, out, cpus, protect):
    dc = out / "dc"
    dc.mkdir()
    (out / DATABASE.name).symlink_to(DATABASE)
    (dc / "premap.v").symlink_to(out / "premap.v")
    if protect:
        (dc / "protected_instances.txt").symlink_to(out / "protected_instances.txt")
    run_tcl = PROTECTED_TCL if protect else TCL
    (out / "dc_map.tcl").symlink_to(run_tcl)

    env = dc_environment()
    attempt = 0
    while True:
        attempt += 1
        label = f"dc_attempt_{attempt:04d}"
        runtime = timed(label, ["/bin/bash", DC, "-f", run_tcl], dc, cpus, env)
        if not runtime["exit"]:
            break
        log = (dc / f"{label}.log").read_text(errors="replace")
        if LICENSE_BUSY not in log or "\nDC_MAP_ONLY=true\n" in log:
            break
        print(f"{case} 等待 DC 许可证 (SEC-50)", flush=True)
        sleep(12)
    write(dc / "execution.json", {"attempt": attempt, "runtime": runtime})
    return read_dc_result(dc)


def write_case(out, prepared, mapping, origin):
    timing, products, protected = (prepared[key] for key in ("timing", "products", "protected"))
    front, dc = prepared["front_s"], mapping["wall_s"]
    front_rss = max(entry["peak_kib"] for entry in (timing["yosys_front"], timing["adder_input_parse"],
                                                   timing.get("protected_parse")) if entry is not None)
    row = {
        "case": out.name, "CombArea": mapping["CombArea"], "elapsed_s": round(front + dc, 6),
        "front_s": front, "dc_s": dc, "dc_compile_s": mapping["dc_compile_s"],
        "front_rss_kib": front_rss, "rss_kib": mapping["peak_kib"],
        "products": sum(products.values()), **{form: products.get(form, 0) for form in FORMS},
        "fax": protected.get("FAX1", 0), "hax": protected.get("HAX1", 0),
        "native_word_commits": sum(prepared["native_accepts"].get(kind, 0) for kind in EXPERIMENTAL_KINDS),
        "booth_pass_s": timing["booth_pass_s"], "mapping_origin": origin,
        "license_retries": mapping["license_retries"],
    }
    (out / "netlist.v").symlink_to("dc/dc_mapped.v")
    write(out / "mapping.json", {**mapping, "measurement_origin": origin,
                                  "preparation_sha256": sha(out / "preparation.json")})
    write(out / "result.json", row)
    return row


def measured_cases(profile, rtl_sha):
    recent_path, early_path = [archive / "inputs.json" for archive in (ARCHIVE_4900, ARCHIVE_100)]
    recent, early = load(recent_path), load(early_path)
    keys = ("dc_release", "settings", "candidate_plugin_sha256", "candidate_plugin_build_manifest_sha256",
            "booth_plugin_sha256", "protected_tcl_sha256")
    for recorded, deps_key in ((recent, "flow_dependencies_sha256"), (early, "proof_and_flow_dependencies")):
        if (any(recorded[key] != profile[key] for key in keys)
                or any(recorded["tool_sha256"][key] != digest for key, digest in profile["tool_sha256"].items())
                or any(recorded[deps_key][path] != digest for path, digest in profile["flow_dependencies_sha256"].items())):
            return {}, {}, None
    base = Path(recent["archive_manifest"])
    manifest_shas = {path.parent: sha(path) for path in (recent_path, early_path)}
    if manifest_shas[ARCHIVE_100] != recent["previous_inputs_sha256"]:
        raise ValueError(f"Archived profile changed: {early_path}")
    if sha(base) != recent["archive_manifest_sha256"]:
        raise ValueError(f"Archived input inventory changed: {base}")
    if sha(ENROLLMENT) != recent["enrollment_sha256"][str(ENROLLMENT)]:
        raise ValueError(f"Archived enrollment changed: {ENROLLMENT}")
    original = load(base)["rtl_sha256"]
    early_cases = {row["case"] for row in rows(ENROLLMENT)}
    matches = {}
    for case, digest in rtl_sha.items():
        if digest != original[case]:
            continue
        archive = ARCHIVE_100 if case in early_cases else ARCHIVE_4900
        stages = (archive / "cases" / case / "front.ys").read_text().splitlines()
        if archive == ARCHIVE_100:
            checkpoints = {"write_rtlil word.il", "write_rtlil trial.il"}
            stages = [stage for stage in stages if stage not in checkpoints]
        if stages == front_script(case).splitlines():
            matches[case] = archive
    evidence = {str(archive / "inputs.json"): digest for archive, digest in manifest_shas.items()}
    return matches, evidence, recent["yosys_version"]


def use_archived_case(case, out, archive, manifest_sha, case_sha):
    prior = archive / "cases" / case
    prepared = load(prior / "preparation.json")
    identity = prepared["identity"]
    if archive == ARCHIVE_100:
        frontend = JOINT / "cases" / case / "word/frontend.json"
        if sha(frontend) != prepared["inputs_and_proofs_sha256"][str(frontend)]:
            raise ValueError(f"Archived case inputs changed: {frontend}")
        rtl_sha = load(frontend)["rtl_sha256"]
        # Case 4606's stage20 receipt binds an earlier DC result with the exact same premap.
        dc = Path(load(prior / "mapping.json")["mapped"]).parent
    else:
        rtl_sha = identity["rtl_sha256"]
        dc = prior / "dc"
    if (prepared["case"], identity["experiment_inputs_sha256"], rtl_sha) != (case, manifest_sha, case_sha):
        raise ValueError(f"Archived case identity changed: {prior / 'preparation.json'}")
    mapping = read_dc_result(dc)
    dc_identity = load(dc / "execution.json")["identity"]
    if (dc_identity["tool_sha256"] != identity["tool_sha256"]
            or any(dc_identity[name] != prepared["artifacts"][name] for name in ("premap.v", "protected_instances.txt"))):
        raise ValueError(f"Archived DC inputs differ from {prior / 'preparation.json'}")
    (out / "dc").symlink_to(dc, target_is_directory=True)
    for name in ("front.ys", "front.log", "front.time", "premap.v", "protected_instances.txt", "preparation.json"):
        (out / name).symlink_to(prior / name)
    return write_case(out, prepared, mapping, "archived_dc_report")


def current_profile():
    return {
        "settings": list(SETTINGS),
        "dc_release": DC.parents[1].name,
        "tool_sha256": {name: sha(path) for name, path in TOOLS.items()},
        "candidate_plugin": str(PLUGIN), "candidate_plugin_sha256": sha(PLUGIN),
        "candidate_plugin_build_manifest": str(PLUGIN_SOURCES),
        "candidate_plugin_build_manifest_sha256": sha(PLUGIN_SOURCES),
        "booth_plugin": str(BOOTH_PLUGIN), "booth_plugin_sha256": sha(BOOTH_PLUGIN),
        "protected_tcl": str(PROTECTED_TCL), "protected_tcl_sha256": sha(PROTECTED_TCL),
        "flow_dependencies_sha256": {str(path): sha(path) for path in FLOW_DEPENDENCIES},
    }


def run_combined(numbers, output, env, slots, groups, jobs, now):
    cases = [f"case_{number:04d}" for number in numbers]
    rtl_sha = {case: sha(rtl(case)) for case in cases}
    profile = current_profile()
    archived, archive_manifests, yosys_version = measured_cases(profile, rtl_sha)
    if yosys_version is None:
        yosys_version = subprocess.check_output([str(YOSYS), "-V"], env=env, text=True).strip()
    manifest = {
        "flow": "optimized", "yosys_version": yosys_version,
        "frontend": [*PREFIX.splitlines(), *COMBINED_STAGES],
        "mapping": "DC set_map_only true, compile, report_area; no SDC",
        "created": now.isoformat(), "arguments": sys.argv[1:],
        "resources": {"max_concurrent_cases": jobs, "YOSYS_MAX_THREADS": THREADS,
                      "physical_cpu_groups": groups},
        "runner_sha256": sha(ROOT / "run.py"), "combined_flow_sha256": sha(Path(__file__)),
        "source_commits": {str(repo.relative_to(ROOT)): subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
            for repo in (ROOT / "tools/yosys", DATASET)},
        "inputs_sha256": {str(LIBERTY.relative_to(ROOT)): profile["tool_sha256"]["gscl45nm.lib"],
                          **{str(rtl(case).relative_to(ROOT)): digest for case, digest in rtl_sha.items()}},
        "archive_manifests_sha256": archive_manifests,
        **profile,
    }
    write(output / "run.json", manifest)

    def run(case):
        out = output / case
        out.mkdir()
        if case in archived:
            archive = archived[case]
            return use_archived_case(case, out, archive, archive_manifests[str(archive / "inputs.json")],
                                     rtl_sha[case])
        cpus = slots.get()
        try:
            command = ["taskset", "--cpu-list", ",".join(map(str, cpus)),
                       sys.executable, "-B", "-m", "src.combined_flow", str(out)]
            with (out / "worker.log").open("w") as log:
                process = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
            if process.returncode:
                raise RuntimeError(f"{case}: worker exited with {process.returncode}, see {out / 'worker.log'}")
            return load(out / "result.json")
        finally:
            slots.put(cpus)

    with (output / "results.csv").open("w", newline="") as stream, \
            ThreadPoolExecutor(max_workers=len(groups)) as pool:
        writer = csv.DictWriter(stream, fieldnames=COLUMNS)
        writer.writeheader()
        for future in as_completed(pool.submit(run, case) for case in rtl_sha):
            row = future.result()
            writer.writerow(row)
            stream.flush()
            print(f"{row['case']}: CombArea={row['CombArea']}, elapsed={row['elapsed_s']:.6f}s, "
                  f"DC compile={row['dc_compile_s']:.3f}s ({row['mapping_origin']})", flush=True)
    print(f"Results: {output}", flush=True)


if __name__ == "__main__":
    out = Path(sys.argv[1])
    manifest_path = out.parent / "run.json"
    cpus = sorted(os.sched_getaffinity(0))
    preparation = prepare(out.name, out, cpus, os.environ, load(manifest_path), sha(manifest_path))
    mapped = map_dc(out.name, out, cpus, bool(preparation["protected"]))
    write_case(out, preparation, mapped, "fresh_dc")
