"""Run the sixth optimization frontend with fresh DC or ABC mapping."""

from collections import Counter
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import csv
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from time import monotonic, sleep

from run import ABC, DATASET, LIBERTY, ROOT, THREADS, YOSYS

SOURCE = ROOT / "src"
NATIVE = ROOT / "build/native_share/native_share.so"
NATIVE_SOURCES = NATIVE.with_suffix(".so.sources.sha256")
SIXTH_BUILD = ROOT / "build/sixth_plugins"
MUX_NETWORK = SIXTH_BUILD / "mux_network_trial.so"
MUX_ROUTES = SIXTH_BUILD / "mux_route_share.so"
NARROW = SIXTH_BUILD / "narrow_booth.so"
BOOTH = SIXTH_BUILD / "booth_dadda.so"
ADDER_PROTECTION = SIXTH_BUILD / "adder_protection.so"
WORD_REWRITE = SIXTH_BUILD / "word_rewrite.so"
FRONT_PLUGINS = (NATIVE, BOOTH, MUX_NETWORK, MUX_ROUTES, ADDER_PROTECTION, WORD_REWRITE)
DC = Path("/hpc2ssd/Edatools/synopsys/design_compiler/Y-2026.03-SP2/bin/dc_shell")
DC_TCL = SOURCE / "dc/dc_map.tcl"
PROTECTED_TCL = SOURCE / "dc/dc_map_protected.tcl"
DATABASE = ROOT / "build/dc/gscl45nm.db"

SETTINGS = ("product_extract", "sum_extract", "sum_binding")
PREFIX = (f"scratchpad -set datapath.liberty {LIBERTY}",
          *(f"scratchpad -set native_share.{name} 1" for name in SETTINGS))
# Resume the prefix of synth's fine stage before the MUX and Booth passes.
FRONT_STAGES = (
    "sixth_word_rewrite",
    "synth -top tc -noabc -run begin:fine", "opt -fast -full", "memory_map", "opt -full",
    "mux_network_trial", "mux_route_share", f'plugin -i "{NARROW}"',
    "narrow_booth -prepare", "booth_dadda", "narrow_booth -finish",
    "techmap", "opt -fast", "hierarchy -check", "stat", "check -assert",
    "write_verilog -noattr raw_premap.v", f'read_liberty -lib "{LIBERTY}"',
    "adder_protect -manifest protected_instances.txt",
    "write_verilog -noattr premap.v",
)
FORMS = ("s32", "u32", "s33")
REPLACED = re.compile(r"^BOOTH_DADDA_REPLACE tc \S+ (\S+)$", re.M)
BOOTH_METRIC = re.compile(
    r"^BOOTH_DADDA_SECONDS ([\d.]+) BOOTH_DADDA_PEAK_KIB (\d+) PRODUCTS \d+$", re.M)
ACCEPT = re.compile(r"^NATIVE_SHARE accept kind=(\S+)", re.M)
EXPERIMENTAL_KINDS = ("product_extract", "sum_value", "sum_csa", "binding_sum_value", "binding_sum_csa")
MUX_NETWORK_METRIC = re.compile(
    r"^MUX_NETWORK_TRIAL proposals=(\d+) commits=(\d+) runtime_s=([\d.]+)$", re.M)
MUX_ROUTE_METRIC = re.compile(
    r"^MUX_ROUTE_SHARE seeds=\d+ proposals=(\d+) commits=(\d+) runtime_s=([\d.]+) peak_kib=(\d+)$", re.M)
MUX_COLUMNS = (
    "mux_network_proposals", "mux_network_commits", "mux_network_search_s",
    "mux_route_proposals", "mux_route_commits", "mux_route_search_s", "mux_route_peak_kib",
)
RTL_FEATURES = ("product_mux4", "tree16", "tree8", "ripple")
RTL_REWRITE_METRIC = re.compile(
    r"^SIXTH_RTL_REWRITE product_mux4=(\d+) tree16=(\d+) tree8=(\d+) ripple=(\d+)"
    r" runtime_s=([\d.eE+-]+)$", re.M)
ADDER_METRIC = re.compile(r"^ADDER_PROTECT FAX1=(\d+) HAX1=(\d+) removed=(\d+)$", re.M)
DC_AREA = re.compile(r"^Combinational area:\s+([0-9.eE+-]+)\s*$", re.M)
DC_COMPILE = re.compile(r"^DC_MAPPING_SECONDS ([0-9.]+)$", re.M)
DC_VERSION = re.compile(r"^\s*(Version [^\n]+)", re.M)
LICENSE_BUSY = "licenses are in use. (SEC-50)"


def sha(path):
    digest = sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load(path):
    return json.loads(path.read_text())


def atomic_text(path, text):
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(text)
    temporary.replace(path)


def write(path, obj):
    atomic_text(path, json.dumps(obj, indent=2) + "\n")


def rtl(case):
    return DATASET / "case" / case / "tc.v"


def launch_timed(name, arguments, folder, cpus, env):
    command = [
        "taskset", "--cpu-list", ",".join(map(str, cpus)), "/usr/bin/time",
        "-f", "%e,%M", "-o", f"{name}.time", *map(str, arguments),
    ]
    with (folder / f"{name}.log").open("wb") as log:
        process = subprocess.Popen(command, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
    return process, command


def finish_timed(name, folder, process, command):
    code = process.wait()
    wall, rss = (folder / f"{name}.time").read_text().splitlines()[-1].split(",")
    return {"command": command, "exit": code, "wall_s": float(wall), "peak_kib": int(rss)}


def timed(name, arguments, folder, cpus, env):
    return finish_timed(name, folder, *launch_timed(name, arguments, folder, cpus, env))


def front_script(source):
    return "\n".join((*PREFIX, f'read_verilog "{source}"', *FRONT_STAGES)) + "\n"


def prepare(case, out, cpus, manifest, manifest_sha, front):
    log = (out / "front.log").read_text()
    ((booth_s, booth_rss),) = BOOTH_METRIC.findall(log)
    (network,) = MUX_NETWORK_METRIC.findall(log)
    (route,) = MUX_ROUTE_METRIC.findall(log)
    mux_metrics = dict(zip(MUX_COLUMNS, (
        int(network[0]), int(network[1]), float(network[2]),
        int(route[0]), int(route[1]), float(route[2]), int(route[3]),
    )))
    products = Counter(REPLACED.findall(log))
    accepts = Counter(ACCEPT.findall(log))

    ((fax, hax, removed),) = ADDER_METRIC.findall(log)
    protected = {kind: int(count) for kind, count in (("FAX1", fax), ("HAX1", hax)) if int(count)}
    artifacts = ("raw_premap.v", "premap.v", "protected_instances.txt")

    ((*rewrite_counts, rewrite_seconds),) = RTL_REWRITE_METRIC.findall(log)
    source = str(rtl(case).relative_to(ROOT))
    rtl_rewrite = {
        "path": source,
        "changes": {name: {"status": "rewritten" if count != "0" else "unchanged", "rewritten": int(count)}
                    for name, count in zip(RTL_FEATURES, rewrite_counts)},
        "wall_s": float(rewrite_seconds),
    }
    rtl_sha256 = manifest["inputs_sha256"][source]
    prepared = {
        "case": case, "status": "prepared",
        "artifacts": {name: sha(out / name) for name in artifacts},
        "protected": protected,
        "removed_primitives": int(removed),
        "products": dict(products), "native_accepts": dict(accepts),
        "physical_cpus": cpus, "rtl_rewrite": rtl_rewrite,
        "identity": {"rtl_sha256": rtl_sha256, "frontend_rtl_sha256": rtl_sha256,
                     "experiment_inputs_sha256": manifest_sha, "tool_sha256": manifest["tool_sha256"]},
        "front_s": front["wall_s"],
        "timing": {"yosys_front": front,
                   "booth_pass_s": float(booth_s), "booth_pass_peak_kib": int(booth_rss)},
        "mux_trials": mux_metrics,
    }
    write(out / "preparation.json", prepared)
    return prepared


def dc_environment():
    raw = subprocess.check_output([
        "bash", "-ec", "source /usr/local/Modules/init/bash && "
        "module use /hpc2ssd/Edatools/system/modules-5.2/modulefiles && "
        "module load tools/Misc/lic/eda && env -0",
    ])
    env = dict(entry.split("=", 1) for entry in os.fsdecode(raw).rstrip("\0").split("\0"))
    env["YOSYS_MAX_THREADS"] = str(THREADS)
    return env


def map_dc(out, cpus, _env, prepared, manifest):
    dc = out / "dc"
    dc.mkdir()
    protected = out / "protected_instances.txt"
    protect = bool(prepared["protected"])
    script = PROTECTED_TCL if protect else DC_TCL
    (out / DATABASE.name).symlink_to(DATABASE)
    (out / "dc_map.tcl").symlink_to(script)
    (dc / "premap.v").symlink_to("../premap.v")
    if protect:
        (dc / protected.name).symlink_to(Path("..") / protected.name)
    identity = {
        **{name: prepared["artifacts"][name] for name in ("premap.v", protected.name)},
        "tool_sha256": manifest["tool_sha256"],
        "tcl_sha256": manifest["tool_sha256"][script.name],
    }

    env = dc_environment()
    attempt = 0
    while True:
        attempt += 1
        label = f"dc_attempt_{attempt:04d}"
        runtime = timed(label, ["/bin/bash", DC, "-f", script], dc, cpus, env)
        log = dc / f"{label}.log"
        text = log.read_text(errors="replace")
        if not (runtime["exit"] and LICENSE_BUSY in text and "\nDC_MAP_ONLY=true\n" not in text):
            break
        print(f"{out.name} 等待 DC 许可证 (SEC-50)", flush=True)
        sleep(12)
    write(dc / "execution.json", {"attempt": attempt, "runtime": runtime, "identity": identity})
    if runtime["exit"]:
        raise RuntimeError(f"DC exited with {runtime['exit']}, see {log}")
    if "\nDC_MAP_ONLY=true\n" not in text or "\nDC_BACKEND_COMPLETE\n" not in text:
        raise RuntimeError(f"DC map-only did not complete, see {log}")
    mapped = dc / "dc_mapped.v"
    report = dc / "dc_area.rpt"
    if not mapped.stat().st_size:
        raise RuntimeError(f"DC produced an empty netlist, see {log}")
    (out / "netlist.v").symlink_to("dc/dc_mapped.v")
    return {
        "status": "mapped", "license_retries": attempt - 1, **runtime,
        "CombArea": DC_AREA.search(report.read_text())[1], "dc_compile_s": float(DC_COMPILE.search(text)[1]),
        "dc_version": DC_VERSION.search(text)[1].strip(), "dc_log": str(log),
        "dc_area_report": str(report), "dc_area_report_sha256": sha(report),
        "mapped": str(mapped), "mapped_sha256": sha(mapped), "identity": identity,
    }


def abc_script():
    from run import abc_mapping_script

    # Reimporting Verilog expressions recreates word operators. Retain library cells as black boxes.
    return (f'read_liberty -lib "{LIBERTY}"\nread_verilog premap.v\n'
            "hierarchy -check -top tc\ntechmap\n" + abc_mapping_script())


def map_abc(out, cpus, env, prepared, manifest):
    atomic_text(out / "abc.ys", abc_script())
    runtime = timed("abc", [YOSYS, "-QT", "-s", "abc.ys"], out, cpus, env)
    if runtime["exit"]:
        raise RuntimeError(f"{out.name}: ABC mapping exited with {runtime['exit']}, see {out / 'abc.log'}")
    mapped = out / "netlist.v"
    report = out / "area.json"
    area = load(report)["design"]
    return {
        "status": "mapped", **runtime, "CombArea": area["area"] - area["sequential_area"],
        "abc_log": str(out / "abc.log"), "abc_area_report": str(report),
        "abc_area_report_sha256": sha(report), "mapped": str(mapped), "mapped_sha256": sha(mapped),
        "identity": {"premap.v": prepared["artifacts"]["premap.v"], "tool_sha256": manifest["tool_sha256"]},
    }


def write_case(out, prepared, mapping, mapper):
    timing, products, protected = (prepared[key] for key in ("timing", "products", "protected"))
    front, backend = prepared["front_s"], mapping["wall_s"]
    origin = f"fresh_{mapper}"
    row = {
        "case": out.name, "CombArea": mapping["CombArea"], "elapsed_s": round(front + backend, 6),
        "front_s": front, f"{mapper}_s": backend,
        "front_rss_kib": timing["yosys_front"]["peak_kib"],
        "rss_kib": mapping["peak_kib"], "products": sum(products.values()),
        **{form: products.get(form, 0) for form in FORMS},
        "fax": protected.get("FAX1", 0), "hax": protected.get("HAX1", 0),
        "native_word_commits": sum(prepared["native_accepts"].get(kind, 0) for kind in EXPERIMENTAL_KINDS),
        "booth_pass_s": timing["booth_pass_s"], "mapping_origin": origin, **prepared["mux_trials"],
        "rtl_rewrite_s": prepared["rtl_rewrite"]["wall_s"],
    }
    if mapper == "dc":
        row.update(dc_compile_s=mapping["dc_compile_s"], license_retries=mapping["license_retries"])
    write(out / "mapping.json", {**mapping, "measurement_origin": origin,
                                  "preparation_sha256": sha(out / "preparation.json")})
    write(out / "result.json", row)
    return row


def source_commit(repo):
    return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()


def profile(mapper, env, output):
    yosys_version = subprocess.check_output([str(YOSYS), "-V"], env=env, text=True).strip()
    tools = {"yosys": YOSYS, LIBERTY.name: LIBERTY}
    repositories = [ROOT, ROOT / "tools/yosys", DATASET]
    if mapper == "dc":
        tools.update(dc_shell=DC, **{path.name: path for path in (DC_TCL, PROTECTED_TCL, DATABASE)})
        backend = {"dc_release": DC.parents[1].name, "mapping": "DC set_map_only true, compile, report_area"}
    else:
        tools["abc"] = ABC
        repositories.append(ROOT / "tools/abc")
        backend = {
            "abc_version": subprocess.check_output(
                [str(ABC), "-c", "version"], env=env, cwd=output, text=True).strip(),
            "mapping": abc_script().splitlines(),
        }

    plugin_sources = sorted(
        path for path in (SOURCE / "sixth_plugins").rglob("*")
        if path.is_file() and "tests" not in path.parts
        and (path.suffix in (".cpp", ".h", ".mk", ".v") or path.name == "Makefile")
    )
    dependencies = [
        Path(__file__).resolve(), ROOT / "tools/env.sh",
        YOSYS.parent.parent / "share/yosys/techmap.v", NATIVE_SOURCES, *plugin_sources,
        *(SOURCE / "current" / name for name in (
            "output_network.cpp", "macc_matching.cpp", "selector_lifting.cpp", "selector_lifting.h", "rewrite.cpp",
        )),
    ]
    return {
        "flow": "optimized", "profile": "sixth", "mapper": mapper, "yosys_version": yosys_version,
        "frontend": [*PREFIX, 'read_verilog "<case original RTL>"', *FRONT_STAGES],
        "settings": list(SETTINGS), **backend,
        "source_commits": {str(repo.relative_to(ROOT)): source_commit(repo) for repo in repositories},
        "tool_sha256": {name: sha(path) for name, path in tools.items()},
        "tool_paths": {name: str(path) for name, path in tools.items()},
        "plugins_sha256": {str(path.relative_to(ROOT)): sha(path) for path in (*FRONT_PLUGINS, NARROW)},
        "flow_dependencies_sha256": {str(path.relative_to(ROOT)): sha(path) for path in dependencies},
        "elapsed_s": "Frontend and successful mapping process wall times",
    }


def complete_case(process, command, out, cpus, env, manifest_sha):
    front = finish_timed("front", out, process, command)
    if front["exit"]:
        raise RuntimeError(f"{out.name}: Yosys exited with {front['exit']}, see {out / 'front.log'}")
    worker = [
        "taskset", "--cpu-list", ",".join(map(str, cpus)), sys.executable, "-B", "-m",
        "src.combined_flow", str(out), manifest_sha, json.dumps(front),
    ]
    with (out / "worker.log").open("w") as log:
        result = subprocess.run(worker, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{out.name}: worker exited with {result.returncode}, see {out / 'worker.log'}")
    return load(out / "result.json")


def run_cases(cases, output, env, groups, manifest_sha):
    with (output / "launch.csv").open("w", newline="") as stream, ThreadPoolExecutor(max_workers=len(groups)) as pool:
        writer = csv.writer(stream)
        writer.writerow(("case", "pid", "started_monotonic_s"))

        def launch(case, cpus):
            out = output / case
            out.mkdir()
            atomic_text(out / "front.ys", front_script(rtl(case)))
            args = [YOSYS, "-g", "-QT", *(arg for p in FRONT_PLUGINS for arg in ("-m", p)), "-s", "front.ys"]
            process, command = launch_timed("front", args, out, cpus, env)
            writer.writerow((case, process.pid, monotonic()))
            stream.flush()
            return pool.submit(complete_case, process, command, out, cpus, env, manifest_sha)

        queue = iter(cases)
        # Only this thread starts frontend processes. A CPU group stays with its case through mapping.
        running = {launch(next(queue), cpus): cpus for cpus in groups}
        while running:
            done, _ = wait(running, return_when=FIRST_COMPLETED)
            for future in done:
                cpus = running.pop(future)
                row = future.result()
                case = next(queue, None)
                if case is not None:
                    running[launch(case, cpus)] = cpus
                yield row


def run_combined(numbers, output, env, groups, jobs, now, mapper):
    cases = sorted(f"case_{number:04d}" for number in numbers)
    manifest = profile(mapper, env, output)
    inputs = {str(rtl(case).relative_to(ROOT)): sha(rtl(case)) for case in cases}
    manifest.update(
        created=now.isoformat(), arguments=sys.argv[1:],
        resources={"max_concurrent_cases": jobs, "YOSYS_MAX_THREADS": THREADS, "physical_cpu_groups": groups},
        runner_sha256=sha(ROOT / "run.py"),
        inputs_sha256={str(LIBERTY.relative_to(ROOT)): manifest["tool_sha256"][LIBERTY.name], **inputs},
    )
    manifest_path = output / "run.json"
    write(manifest_path, manifest)
    manifest_sha = sha(manifest_path)

    mapper_columns = ("dc_s", "dc_compile_s") if mapper == "dc" else ("abc_s",)
    columns = (
        "case", "CombArea", "elapsed_s", "front_s", *mapper_columns, "front_rss_kib", "rss_kib",
        "products", *FORMS, "fax", "hax", "native_word_commits", "booth_pass_s", "mapping_origin",
        *(("license_retries",) if mapper == "dc" else ()), *MUX_COLUMNS, "rtl_rewrite_s",
    )
    with (output / "results.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        stream.flush()
        for row in run_cases(cases, output, env, groups, manifest_sha):
            writer.writerow(row)
            stream.flush()
            detail = f", DC compile={row['dc_compile_s']:.3f}s" if mapper == "dc" else ""
            print(f"{row['case']}: CombArea={row['CombArea']}, elapsed={row['elapsed_s']:.6f}s"
                  f"{detail} ({row['mapping_origin']})", flush=True)
    print(f"Results: {output}", flush=True)


if __name__ == "__main__":
    path, manifest_sha, front_json = sys.argv[1:]
    out = Path(path)
    manifest = load(out.parent / "run.json")
    cpus = sorted(os.sched_getaffinity(0))
    prepared = prepare(out.name, out, cpus, manifest, manifest_sha, json.loads(front_json))
    mapper = manifest["mapper"]
    backend = {"dc": map_dc, "abc": map_abc}[mapper]
    mapping = backend(out, cpus, os.environ, prepared, manifest)
    write_case(out, prepared, mapping, mapper)
