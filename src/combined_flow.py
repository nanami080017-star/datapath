"""Run the sixth optimization frontend with fresh DC or ABC mapping."""

from collections import Counter
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import csv
from functools import partial
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from time import monotonic, sleep

from run import ABC, DATASET, LIBERTY, PRODUCT_STUDIES, ROOT, THREADS, YOSYS

SOURCE = ROOT / "src"
NATIVE = ROOT / "build/native_share/native_share.so"
NATIVE_SOURCES = NATIVE.with_suffix(".so.sources.sha256")
SIXTH_BUILD = ROOT / "build/sixth_plugins"
MUX_NETWORK = SIXTH_BUILD / "mux_network_trial.so"
MUX_ROUTES = SIXTH_BUILD / "mux_route_share.so"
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
# Match synth coarse after proc, with word rewriting at the process-free boundary.
COARSE_TO_ALUMACC = (
    "opt_expr", "check", "opt_clean", "opt -nodffe -nosdff", "fsm", "opt", "wreduce",
    "peepopt", "opt_clean", "alumacc",
)
COARSE_AFTER_ALUMACC = ("share", "opt", "memory -nomap", "opt_clean")
COARSE_AFTER_PROC = COARSE_TO_ALUMACC + COARSE_AFTER_ALUMACC
# Resume synth's fine stage around the word-to-bit lowering passes.
FINE_PREFIX = ("opt -fast -full", "memory_map", "opt -full")
BOOTH_STAGES = ("booth_dadda -narrow",)
BIT_LOWERING = ("techmap", "opt -fast")
BIT_EXPORT = (
    "hierarchy -check", "stat", "check -assert",
    "write_verilog -noattr raw_premap.v", f'read_liberty -lib "{LIBERTY}"',
)
BIT_STAGES = BIT_LOWERING + BIT_EXPORT
PROTECT_ADDERS = "adder_protect -manifest protected_instances.txt"
WRITE_PREMAP = "write_verilog -noattr premap.v"
PROTECT_STAGES = (PROTECT_ADDERS, WRITE_PREMAP)
MATRIX_PRODUCT_PLUGIN = ROOT / "build/matrix_decomp/matrix_decomp.so"
MATRIX_SOURCES = MATRIX_PRODUCT_PLUGIN.with_suffix(".so.sources.sha256")
ARITHMETIC_PLUGIN = ROOT / "build/product_arithmetic/product_arithmetic.so"
ROWS_PLUGIN = ROOT / "build/product_rows/product_rows.so"
ORIENT_PLUGIN = ROOT / "build/product_orient/product_orient.so"
MODULE_BINDING = ROOT / "build/module_binding/module_binding.so"


def product_steps(product_study, mux_relation=None, mux_trials=(), module_binding=False, architecture=()):
    binding, kernel = PRODUCT_STUDIES.get(product_study, (None, None))

    def run_plugin(plugin, command):
        return (f'plugin -i "{plugin}"', command)

    def architecture_pass(name):
        if name not in architecture:
            return ()
        return run_plugin(ROOT / "build" / name / f"{name}.so", name)

    def trial(name):
        if name not in mux_trials:
            return ()
        command = f"mux_{name}_trial"
        return run_plugin(ROOT / "build" / command / f"{command}.so", command)

    word = ()
    if binding:
        command = "matrix_bind_products -binding-only" if binding == "binding" else "matrix_bind_products"
        bind = () if binding == "prepare" else run_plugin(MATRIX_PRODUCT_PLUGIN, command)
        word = ("opt_expr", "opt_clean", "opt_merge", *bind, "opt_expr -keepdc")
    arithmetic = ()
    if kernel:
        if kernel == "booth4-orient":
            arithmetic = run_plugin(ORIENT_PLUGIN, "product_orient16")
        command = "product_arithmetic -array" if kernel == "array16" else "product_arithmetic"
        arithmetic += run_plugin(ARITHMETIC_PLUGIN, command)
        if kernel == "booth4-rows":
            arithmetic += run_plugin(ROWS_PLUGIN, "product_sum_rows")
    routes = ()
    if mux_relation:
        command = "mux_relation -separate" if mux_relation == "separate" else "mux_relation"
        routes = run_plugin(ROOT / "build/mux_relation/mux_relation.so", command)
    if product_study == "multi-channel-array16":
        routes += run_plugin(ROOT / "build/multi_channel/multi_channel.so", "multi_channel")
    word_rewrite = "sixth_word_rewrite"
    if kernel:
        word_rewrite += " -array16" if kernel == "array16" else " -booth4"
    return (
        "synth -top tc -noabc -run begin:coarse", "proc -noopt",
        *(run_plugin(MODULE_BINDING, "module_binding") if module_binding else ()), word_rewrite, "opt_expr -keepdc", *word,
        *COARSE_TO_ALUMACC, *architecture_pass("conditional_rows"), *COARSE_AFTER_ALUMACC,
        *FINE_PREFIX, "mux_network_trial", "mux_route_share", *routes,
        *trial("source"), "sixth_word_rewrite -ripple", *arithmetic, *BOOTH_STAGES,
        *architecture_pass("heap_regions"), *BIT_LOWERING, *trial("joint"), *BIT_EXPORT, PROTECT_ADDERS, *trial("factor"), WRITE_PREMAP,
    )


FORMS = ("s16", "u16", "s32", "u32", "s33")
NARROW_KERNELS = ("booth", "array", "radix4")
NARROW_COLUMNS = tuple(f"{kernel}_{form}" for kernel in NARROW_KERNELS for form in ("s16", "u16"))
PRODUCT_TIMING_COLUMNS = ("booth_pass_s", "array_pass_s", "radix4_pass_s")
REPLACED = re.compile(r"^(BOOTH_DADDA|PRODUCT_ARITHMETIC)_REPLACE tc \S+ (\S+)$", re.M)
BOOTH_METRIC = re.compile(
    r"^BOOTH_DADDA_SECONDS ([\d.]+) BOOTH_DADDA_PEAK_KIB (\d+) PRODUCTS \d+$", re.M)
PRODUCT_ARITHMETIC_MODE = re.compile(r"Executing PRODUCT_ARITHMETIC pass \((array|radix-4)\)\.")
PRODUCT_ARITHMETIC_METRIC = re.compile(r"^PRODUCT_ARITHMETIC_SECONDS ([\d.eE+-]+)(?: |$)", re.M)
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
WORD_CHOICES_METRIC = re.compile(
    r"^SIXTH_WORD_CHOICES module=\S+ regions=(?P<regions>\d+) replacements=(?P<replacements>\d+) "
    r"area=(?P<quoted_area>[\d.eE+-]+) products=(?P<products>\d+) wide=(?P<wide>\d+) "
    r"narrow=(?P<narrow>\d+) mux2f=(?P<mux2f>\d+) mux3f=(?P<mux3f>\d+) mux4f=(?P<mux4f>\d+) "
    r"tree16=(?P<tree16>\d+) tree8=(?P<tree8>\d+) trees_other=(?P<trees_other>\d+)$", re.M)
RIPPLE_METRIC = re.compile(r"^SIXTH_OUTPUT_RIPPLE commits=(\d+) runtime_s=([\d.eE+-]+)$", re.M)
ADDER_METRIC = re.compile(r"^ADDER_PROTECT FAX1=(\d+) HAX1=(\d+) removed=(\d+)$", re.M)
DC_AREA = re.compile(r"^Combinational area:\s+([0-9.eE+-]+)\s*$", re.M)
DC_COMPILE = re.compile(r"^DC_MAPPING_SECONDS ([0-9.]+)$", re.M)
DC_VERSION = re.compile(r"^\s*(Version [^\n]+)", re.M)
LICENSE_BUSY = "licenses are in use. (SEC-50)"
BACKEND_ENV_KEYS = ("LOADEDMODULES", "PATH", "LD_LIBRARY_PATH", "YOSYS_MAX_THREADS")
LINKED_PLUGINS = {
    MODULE_BINDING: (NATIVE,), MUX_NETWORK: (NATIVE,), MUX_ROUTES: (NATIVE,), ADDER_PROTECTION: (NATIVE,),
    ROOT / "build/mux_joint_trial/mux_joint_trial.so": (NATIVE,),
}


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


def cpu_binding(cpus):
    return ["taskset", "--cpu-list", ",".join(map(str, cpus))] if cpus is not None else []


def launch_timed(name, arguments, folder, cpus, env):
    command = [
        *cpu_binding(cpus), "/usr/bin/time",
        "-f", "%e,%M", "-o", f"{name}.time", *map(str, arguments),
    ]
    with (folder / f"{name}.log").open("wb") as log:
        started = monotonic()
        process = subprocess.Popen(command, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
    return process, command, started


def finish_timed(name, folder, process, command, started):
    code = process.wait()
    finished = monotonic()
    wall, rss = (folder / f"{name}.time").read_text().splitlines()[-1].split(",")
    return {
        "command": command, "exit": code, "wall_s": float(wall), "peak_kib": int(rss),
        "started_monotonic_s": started, "finished_monotonic_s": finished,
    }


def timed(name, arguments, folder, cpus, env):
    return finish_timed(name, folder, *launch_timed(name, arguments, folder, cpus, env))


def launch_front(source, out, cpus, env, script, plugins):
    atomic_text(out / "front.ys", script(source))
    args = [YOSYS, "-g", "-QT", *(arg for p in plugins for arg in ("-m", p)), "-s", "front.ys"]
    return launch_timed("front", args, out, cpus, env)


def finish_front(case, out, job):
    front = finish_timed("front", out, *job)
    if front["exit"]:
        raise RuntimeError(f"{case}: Yosys exited with {front['exit']}, see {out / 'front.log'}")
    return front


def render_front(source, *, stages):
    return "\n".join((*PREFIX, f'read_verilog "{source}"', *stages)) + "\n"


def front_script(source, product_study=None, mux_relation=None, mux_trials=(), module_binding=False, architecture=()):
    return render_front(source, stages=product_steps(product_study, mux_relation, mux_trials, module_binding, architecture))


def prepare_premap(case, out, cpus, manifest, manifest_sha, front, log):
    ((booth_s, booth_rss),) = BOOTH_METRIC.findall(log)
    ((fax, hax, removed),) = ADDER_METRIC.findall(log)
    protected = {kind: int(count) for kind, count in (("FAX1", fax), ("HAX1", hax)) if int(count)}
    artifacts = ("raw_premap.v", "premap.v", "protected_instances.txt")
    provenance = {}
    if manifest_sha:
        rtl_sha256 = manifest["inputs_sha256"][str(rtl(case).relative_to(ROOT))]
        provenance = {
            "artifacts": {name: sha(out / name) for name in artifacts},
            "identity": {"rtl_sha256": rtl_sha256, "frontend_rtl_sha256": rtl_sha256,
                         "experiment_inputs_sha256": manifest_sha, "tool_sha256": manifest["tool_sha256"]},
        }
    passes = {"BOOTH_DADDA": "booth"}
    product_times = dict.fromkeys(PRODUCT_TIMING_COLUMNS, 0.0)
    product_times["booth_pass_s"] = float(booth_s)
    if modes := PRODUCT_ARITHMETIC_MODE.findall(log):
        (mode,) = modes
        (seconds,) = PRODUCT_ARITHMETIC_METRIC.findall(log)
        kernel = mode.replace("-", "")
        passes["PRODUCT_ARITHMETIC"] = kernel
        product_times[f"{kernel}_pass_s"] = float(seconds)
    kernels = {kernel: Counter() for kernel in passes.values()}
    for tool, form in REPLACED.findall(log):
        kernels[passes[tool]][form] += 1
    products = Counter()
    for shapes in kernels.values():
        products.update(shapes)
    return {
        "case": case, "status": "prepared", **provenance,
        "protected": protected, "removed_primitives": int(removed),
        "products": dict(products),
        "product_kernels": kernels,
        "physical_cpus": cpus,
        "front_s": front["wall_s"],
        "timing": {"yosys_front": front, **product_times, "booth_pass_peak_kib": int(booth_rss)},
    }


def prepare(case, out, cpus, manifest, manifest_sha, front):
    log = (out / "front.log").read_text()
    (network,) = MUX_NETWORK_METRIC.findall(log)
    (route,) = MUX_ROUTE_METRIC.findall(log)
    mux_metrics = dict(zip(MUX_COLUMNS, (
        int(network[0]), int(network[1]), float(network[2]),
        int(route[0]), int(route[1]), float(route[2]), int(route[3]),
    )))
    ((*counts, product_seconds),) = RTL_REWRITE_METRIC.findall(log)
    (word_choices,) = WORD_CHOICES_METRIC.finditer(log)
    ((ripple_commits, ripple_seconds),) = RIPPLE_METRIC.findall(log)
    changes = dict(zip(RTL_FEATURES, map(int, counts)))
    changes["ripple"] += int(ripple_commits)
    rtl_rewrite = {
        "path": str(rtl(case).relative_to(ROOT)),
        "changes": {name: {"status": "rewritten" if count else "unchanged", "rewritten": count}
                    for name, count in changes.items()},
        "wall_s": float(product_seconds) + float(ripple_seconds),
        "product_s": float(product_seconds), "ripple_s": float(ripple_seconds),
        "choices": {name: float(value) if name == "quoted_area" else int(value)
                    for name, value in word_choices.groupdict().items()},
    }
    prepared = prepare_premap(case, out, cpus, manifest, manifest_sha, front, log)
    prepared.update(native_accepts=dict(Counter(ACCEPT.findall(log))),
                    rtl_rewrite=rtl_rewrite, mux_trials=mux_metrics)
    return prepared


def dc_environment(yosys_env):
    raw = subprocess.check_output([
        "bash", "-ec", "source /usr/local/Modules/init/bash && "
        "module use /hpc2ssd/Edatools/system/modules-5.2/modulefiles && "
        "module load tools/Misc/lic/eda && env -0",
    ], env=yosys_env)
    env = dict(entry.split("=", 1) for entry in os.fsdecode(raw).rstrip("\0").split("\0"))
    env["YOSYS_MAX_THREADS"] = str(THREADS)
    return env


def map_dc(out, cpus, env, prepared, manifest):
    dc = out / "dc"
    dc.mkdir()
    protected = out / "protected_instances.txt"
    protect = bool(prepared["protected"])
    script = PROTECTED_TCL if protect else DC_TCL
    (out / DATABASE.name).symlink_to(DATABASE)
    (dc / "premap.v").symlink_to("../premap.v")
    if protect:
        (dc / protected.name).symlink_to(Path("..") / protected.name)
    provenance = {}
    if "identity" in prepared:
        provenance["identity"] = {
            **{name: prepared["artifacts"][name] for name in ("premap.v", protected.name)},
            "tool_sha256": manifest["tool_sha256"],
            "tcl_sha256": manifest["tool_sha256"][script.name],
        }

    attempts = []
    while True:
        label = f"dc_attempt_{len(attempts) + 1:04d}"
        runtime = timed(label, ["/bin/bash", DC, "-f", script], dc, cpus, env)
        attempts.append(runtime)
        log = dc / f"{label}.log"
        text = log.read_text(errors="replace")
        if not (runtime["exit"] and LICENSE_BUSY in text and "\nDC_MAP_ONLY=true\n" not in text):
            break
        print(f"{out.name} 等待 DC 许可证 (SEC-50)", flush=True)
        sleep(12)
    write(dc / "execution.json", {"attempt": len(attempts), "runtime": runtime,
                                  "attempts": attempts, **provenance})
    if runtime["exit"]:
        raise RuntimeError(f"DC exited with {runtime['exit']}, see {log}")
    if "\nDC_MAP_ONLY=true\n" not in text or "\nDC_BACKEND_COMPLETE\n" not in text:
        raise RuntimeError(f"DC map-only did not complete, see {log}")
    mapped = dc / "dc_mapped.v"
    report = dc / "dc_area.rpt"
    if not mapped.stat().st_size:
        raise RuntimeError(f"DC produced an empty netlist, see {log}")
    (out / "netlist.v").symlink_to("dc/dc_mapped.v")
    if provenance:
        provenance.update(dc_area_report_sha256=sha(report), mapped_sha256=sha(mapped))
    return {
        "status": "mapped", "license_retries": len(attempts) - 1, **runtime,
        "first_attempt_started_monotonic_s": attempts[0]["started_monotonic_s"],
        "backend_rss_kib": max(attempt["peak_kib"] for attempt in attempts),
        "CombArea": DC_AREA.search(report.read_text())[1], "dc_compile_s": float(DC_COMPILE.search(text)[1]),
        "dc_version": DC_VERSION.search(text)[1].strip(), "dc_log": str(log),
        "dc_area_report": str(report), "mapped": str(mapped), **provenance,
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
        "first_attempt_started_monotonic_s": runtime["started_monotonic_s"],
        "backend_rss_kib": runtime["peak_kib"],
        "abc_log": str(out / "abc.log"), "abc_area_report": str(report),
        "abc_area_report_sha256": sha(report), "mapped": str(mapped), "mapped_sha256": sha(mapped),
        "identity": {"premap.v": prepared["artifacts"]["premap.v"], "tool_sha256": manifest["tool_sha256"]},
    }


def write_mapping(out, prepared, mapping, mapper, frontend_metrics, case_started):
    timing, products, protected, kernels = (
        prepared[key] for key in ("timing", "products", "protected", "product_kernels")
    )
    front, backend = timing["yosys_front"], mapping
    preparation = prepared.get("preparation_resources", {
        "tool_s": front["wall_s"], "peak_kib": front["peak_kib"],
    })
    started = backend["first_attempt_started_monotonic_s"]
    origin = f"fresh_{mapper}"
    provenance = {"preparation_sha256": sha(out / "preparation.json")} if "identity" in prepared else {}
    write(out / "mapping.json", {**mapping, "measurement_origin": origin,
                                 "case_started_monotonic_s": case_started, **provenance})
    row = {
        "case": out.name, "CombArea": backend["CombArea"],
        "elapsed_s": round(monotonic() - case_started, 6),
        "tool_s": round(preparation["tool_s"] + backend["wall_s"], 6),
        "front_s": front["wall_s"], f"{mapper}_s": backend["wall_s"],
        "handoff_s": round(started - front["finished_monotonic_s"], 6),
        "backend_span_s": round(backend["finished_monotonic_s"] - started, 6),
        "front_rss_kib": front["peak_kib"], "backend_rss_kib": backend["backend_rss_kib"],
        "rss_kib": max(preparation["peak_kib"], backend["backend_rss_kib"]),
        "products": sum(products.values()), **{form: products.get(form, 0) for form in FORMS},
        **{f"{kernel}_{form}": kernels.get(kernel, {}).get(form, 0)
           for kernel in NARROW_KERNELS for form in ("s16", "u16")},
        "fax": protected.get("FAX1", 0), "hax": protected.get("HAX1", 0),
        **{key: timing[key] for key in PRODUCT_TIMING_COLUMNS},
        "mapping_origin": origin, **frontend_metrics,
    }
    if mapper == "dc":
        row.update(dc_compile_s=backend["dc_compile_s"], license_retries=backend["license_retries"])
    write(out / "result.json", row)
    return row


def combined_metrics(prepared):
    accepts = prepared["native_accepts"]
    return {
        "native_word_commits": sum(accepts.values()),
        "native_experimental_commits": sum(accepts.get(kind, 0) for kind in EXPERIMENTAL_KINDS),
        **prepared["mux_trials"], "rtl_rewrite_s": prepared["rtl_rewrite"]["wall_s"],
    }


def source_commit(repo):
    return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()


def backend_profile(mapper, env, output, record_hashes=True):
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

    return {
        "mapper": mapper, "yosys_version": yosys_version, **backend,
        "source_commits": {str(repo.relative_to(ROOT)): source_commit(repo) for repo in repositories},
        **({"tool_sha256": {name: sha(path) for name, path in tools.items()}} if record_hashes else {}),
        "tool_paths": {name: str(path) for name, path in tools.items()},
    }


def run_cases(cases, output, env, groups, manifest, manifest_sha, script, plugins, prepare_case, metrics,
              backend_env, frontend_subdir):
    mapper = manifest["mapper"]
    backend = {"dc": map_dc, "abc": map_abc}[mapper]

    def complete_case(out, frontend_out, cpus, job, case_started):
        front = finish_front(out.name, frontend_out, job)
        prepared = prepare_case(out.name, out, cpus, manifest, manifest_sha, front)
        write(out / "preparation.json", prepared)
        mapping = backend(out, cpus, backend_env, prepared, manifest)
        return write_mapping(out, prepared, mapping, mapper, metrics(prepared), case_started)

    with (output / "launch.csv").open("w", newline="") as stream, ThreadPoolExecutor(max_workers=len(groups)) as pool:
        writer = csv.writer(stream)
        writer.writerow(("case", "pid", "started_monotonic_s"))

        def launch(case, cpus):
            case_started = monotonic()
            out = output / case
            out.mkdir()
            frontend_out = out / frontend_subdir
            if frontend_out != out:
                frontend_out.mkdir(parents=True)
            job = launch_front(rtl(case), frontend_out, cpus, env, script, plugins)
            writer.writerow((case, job[0].pid, job[2]))
            stream.flush()
            return pool.submit(complete_case, out, frontend_out, cpus, job, case_started)

        queue = iter(cases)
        # This thread starts frontends in case order. A slot stays with its case through mapping.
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


def run_flow(numbers, output, env, groups, jobs, now, *, mapper, manifest, extra_columns,
             script, plugins, dependencies, prepare_case, metrics, record_hashes, frontend_subdir=""):
    cases = sorted(f"case_{number:04d}" for number in numbers)
    backend_env = dc_environment(env) if mapper == "dc" else env
    frontend = script("<case original RTL>").splitlines()
    late_plugins = tuple(Path(line.split('"')[1]) for line in frontend if line.startswith('plugin -i "'))
    direct_plugins = (*plugins, *late_plugins)
    linked_plugins = {str(path.relative_to(ROOT)): LINKED_PLUGINS[path] for path in direct_plugins
                      if path in LINKED_PLUGINS}
    library_paths = {"yosys_liberty": str(LIBERTY)}
    if mapper == "dc":
        library_paths["dc_target"] = str(DATABASE)
    manifest.update(
        **backend_profile(mapper, env, output, record_hashes),
        created=now.isoformat(), arguments=sys.argv[1:], frontend=frontend,
        frontend_plugins={
            "preloaded": [str(path.relative_to(ROOT)) for path in plugins],
            "late_loaded": [str(path.relative_to(ROOT)) for path in late_plugins],
            "linked": {name: [str(path.relative_to(ROOT)) for path in linked]
                       for name, linked in linked_plugins.items()},
        },
        libraries=library_paths,
        resources={
            "max_concurrent_cases": jobs, "YOSYS_MAX_THREADS": THREADS,
            "physical_cpu_groups": [] if groups[0] is None else groups,
            "cpu_affinity": "inherited" if groups[0] is None else "pinned",
        },
        environment={
            stage: {key: stage_env[key] for key in BACKEND_ENV_KEYS if key in stage_env}
            for stage, stage_env in (("yosys", env), (mapper, backend_env))
        },
        elapsed_s="Case wall time through mapping metadata, including frontend, handoff and backend retries",
        metrics={
            "tool_s": ("GNU time of both frontends, both quotes and the successful backend process"
                       if frontend_subdir else
                       "GNU time frontend plus successful backend process wall times (historical elapsed_s)"),
            "handoff_s": "Observed frontend exit to first backend process launch",
            "backend_span_s": "First backend launch to successful backend exit, including retries and their waits",
            "rss_kib": "Maximum GNU time peak RSS across preparation and all backend attempts",
            "backend_rss_kib": "Maximum GNU time peak RSS across backend attempts",
            "products": "Total products replaced across the reported multiplier kernel types",
        },
    )
    if record_hashes:
        active_plugins = dict.fromkeys(
            (*direct_plugins, *(path for linked in linked_plugins.values() for path in linked))
        )
        dependencies = (
            Path(__file__).resolve(), ROOT / "tools/env.sh",
            YOSYS.parent.parent / "share/yosys/techmap.v", *dependencies,
        )
        if NATIVE in active_plugins:
            dependencies += (NATIVE_SOURCES,)
        for sources in (NATIVE_SOURCES, MATRIX_SOURCES):
            if sources in dependencies:
                subprocess.run(("make", "--no-print-directory", "-C", str(SOURCE / sources.parent.name),
                                str(sources)), check=True, env=env)
        inputs = {str(rtl(case).relative_to(ROOT)): sha(rtl(case)) for case in cases}
        manifest.update(
            runner_sha256=sha(ROOT / "run.py"),
            inputs_sha256={str(LIBERTY.relative_to(ROOT)): manifest["tool_sha256"][LIBERTY.name], **inputs},
            plugins_sha256={str(path.relative_to(ROOT)): sha(path) for path in active_plugins},
            flow_dependencies_sha256={str(path.relative_to(ROOT)): sha(path) for path in dependencies},
        )
    manifest_path = output / "run.json"
    write(manifest_path, manifest)
    manifest_sha = sha(manifest_path) if record_hashes else ""

    mapper_columns = ("dc_s", "dc_compile_s", "license_retries") if mapper == "dc" else ("abc_s",)
    columns = (
        "case", "CombArea", "elapsed_s", "tool_s", "front_s", *mapper_columns, "handoff_s", "backend_span_s",
        "front_rss_kib", "backend_rss_kib", "rss_kib",
        "products", *FORMS, *NARROW_COLUMNS, "fax", "hax", *PRODUCT_TIMING_COLUMNS, "mapping_origin", *extra_columns,
    )
    with (output / "results.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        stream.flush()
        for row in run_cases(cases, output, env, groups, manifest, manifest_sha,
                             script, plugins, prepare_case, metrics, backend_env, frontend_subdir):
            writer.writerow(row)
            stream.flush()
            detail = f", DC compile={row['dc_compile_s']:.3f}s" if mapper == "dc" else ""
            print(f"{row['case']}: CombArea={row['CombArea']}, elapsed={row['elapsed_s']:.6f}s"
                  f"{detail} ({row['mapping_origin']})", flush=True)
    print(f"Results: {output}", flush=True)


def run_combined(numbers, output, env, groups, jobs, now, mapper, product_study=None, mux_relation=None, *,
                 mux_trials=(), module_binding=False, architecture=(), architecture_select=False, record_hashes=True):
    manifest = {
        "flow": "optimized", "profile": "sixth", "settings": list(SETTINGS),
        "native_experimental_kinds": list(EXPERIMENTAL_KINDS),
    }
    if product_study:
        manifest["product_study"] = product_study
    if architecture:
        manifest["architecture"] = list(architecture)
    if module_binding:
        manifest["module_binding"] = True
    if mux_trials:
        manifest["mux_trials"] = list(mux_trials)
    dependencies = tuple(SOURCE / "mux_boolean_trials" / f"{name}.cpp" for name in mux_trials)
    if record_hashes:
        for name in architecture:
            dependencies += tuple(path for path in sorted((SOURCE / name).iterdir())
                                  if path.suffix in (".cpp", ".h") or path.name == "Makefile")
        if module_binding:
            dependencies += tuple(sorted((SOURCE / "module_binding").glob("*.cpp")))
            dependencies += tuple(sorted((SOURCE / "module_binding").glob("*.h")))
        dependencies += (
            *sorted(
                path for path in (SOURCE / "sixth_plugins").rglob("*")
                if path.is_file() and "tests" not in path.parts
                and (path.suffix in (".cpp", ".h", ".mk", ".v") or path.name == "Makefile")
            ),
            *(SOURCE / "current" / name for name in (
                "output_network.cpp", "macc_matching.cpp", "selector_lifting.cpp", "selector_lifting.h", "rewrite.cpp",
            )),
        )
    script = partial(render_front, stages=product_steps(product_study, mux_relation, mux_trials, module_binding, architecture))
    columns = ("native_word_commits", "native_experimental_commits", *MUX_COLUMNS, "rtl_rewrite_s")
    if architecture_select:
        from src.architecture_selection import run_architecture_selection

        baseline = partial(render_front, stages=product_steps(product_study, mux_relation, mux_trials, module_binding))
        return run_architecture_selection(numbers, output, env, groups, jobs, now, manifest=manifest,
                                          columns=columns, script=script, baseline=baseline, plugins=FRONT_PLUGINS,
                                          dependencies=dependencies, record_hashes=record_hashes)
    return run_flow(numbers, output, env, groups, jobs, now, mapper=mapper, manifest=manifest,
                    extra_columns=columns, script=script, plugins=FRONT_PLUGINS, dependencies=dependencies,
                    prepare_case=prepare, metrics=combined_metrics, record_hashes=record_hashes)
