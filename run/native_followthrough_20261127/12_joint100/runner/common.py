"""Inputs and durable evidence for the isolated joint-candidate DC experiment."""
import csv
from hashlib import sha256
from pathlib import Path
import json
import os
import subprocess
import sys

RUNNER = Path(__file__).resolve().parent
COHORT = RUNNER.parent
FOLLOWUP = COHORT.parent
ROOT = FOLLOWUP.parents[1]
ARCHIVE = ROOT / "run/dc_map_native_then_stock_5000_20261127_114720"
ENROLLMENT = COHORT / "enrollment/cases.csv"
CASES = COHORT / "cases"
PLUGIN = ROOT / "build/native_share/native_share.so"
VALIDATED_PLUGIN = FOLLOWUP / "05_sum_extract/joint/native_share.so"
PLUGIN_SOURCES = PLUGIN.with_name("native_share.so.sources.sha256")
DC = Path("/hpc2ssd/Edatools/synopsys/design_compiler/Y-2026.03-SP2/bin/dc_shell")
TCL = ARCHIVE / "dc_map.tcl"
DATABASE = ARCHIVE / "gscl45nm.db"
SETTINGS = ("product_extract", "sum_extract", "sum_binding")
PREFIX = "".join(f"scratchpad -set native_share.{name} 1\n" for name in SETTINGS)
CPU_GROUPS = tuple(tuple(range(start, start + 4)) for start in range(56, 96, 4))
sys.path.insert(0, str(ROOT))
from run import ABC, DATASET, LIBERTY, THREADS, YOSYS  # noqa: E402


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


def rows(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def rtl(case):
    return DATASET / "case" / case / "tc.v"


def frozen_dir(case):
    return ARCHIVE / "native" / case


def bind_case(case, frozen):
    original_rtl = rtl(case)
    source_hash = sha(original_rtl)
    assert source_hash == frozen["rtl_sha256"][case], original_rtl
    original_flow = frozen_dir(case) / "flow.ys"
    assert original_flow.read_text() == (
        f'read_verilog "{original_rtl}"\nsynth -top tc -noabc\n'
        "write_verilog -noattr premap.v\n"
    ), original_flow
    return original_flow, source_hash


def cpu_list(cpus):
    return ",".join(map(str, cpus))


def environment(command):
    raw = subprocess.check_output(command)
    return dict(entry.split("=", 1) for entry in os.fsdecode(raw).rstrip("\0").split("\0"))


def yosys_environment():
    env = environment(["bash", "-ec", 'source "$1" >/dev/null && env -0',
                       "bash", str(ROOT / "tools/env.sh")])
    env["YOSYS_MAX_THREADS"] = str(THREADS)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return env


def dc_environment():
    env = environment(["bash", "-ec", "source /usr/local/Modules/init/bash && "
                       "module use /hpc2ssd/Edatools/system/modules-5.2/modulefiles && "
                       "module load tools/Misc/lic/eda && env -0"])
    env["YOSYS_MAX_THREADS"] = str(THREADS)
    return env


def verify_inputs(cpus):
    frozen = load(ARCHIVE / "run.json")
    tools = {"yosys": YOSYS, "dc_shell": DC, "dc_map.tcl": TCL, "gscl45nm.db": DATABASE,
             "gscl45nm.lib": LIBERTY, "frozen_native_share": ARCHIVE / "native_share.so"}
    hashes = {name: sha(path) for name, path in tools.items()}
    assert all(value == frozen["sha256"][key.replace("frozen_", "")] for key, value in hashes.items()), hashes
    candidate = sha(PLUGIN)
    validated = (VALIDATED_PLUGIN.parent / "plugin.sha256").read_text().split()[0]
    assert candidate == sha(VALIDATED_PLUGIN) == validated
    assert sha(PLUGIN_SOURCES) == sha(VALIDATED_PLUGIN.with_name(PLUGIN_SOURCES.name))
    supported = set(physical_cpus())
    historical = {cpu for group in frozen["physical_cpu_groups"] for cpu in group}
    topology = physical_cpus()
    flat = [cpu for group in cpus for cpu in group]
    assert THREADS == 4 and 0 < len(cpus) <= 10 and all(len(group) == THREADS for group in cpus)
    assert all(cpu in supported for cpu in flat)
    used_cores = {topology[cpu] for cpu in flat}
    assert len(used_cores) == len(flat)
    assert used_cores.isdisjoint({topology[cpu] for cpu in historical})
    env = yosys_environment()
    version = subprocess.check_output([str(YOSYS), "-V"], env=env, text=True).strip()
    assert version == frozen["yosys_version"]
    revisions = {
        str(repo.relative_to(ROOT)): subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True
        ).strip()
        for repo in (ROOT / "tools/yosys", DATASET)
    }
    assert revisions == frozen["commits"]
    record = {
        "archive_manifest": str(ARCHIVE / "run.json"),
        "archive_manifest_sha256": sha(ARCHIVE / "run.json"),
        "tool_sha256": {**hashes, "abc_for_proof": sha(ABC)},
        "candidate_plugin": str(PLUGIN), "candidate_plugin_sha256": candidate,
        "validated_plugin": str(VALIDATED_PLUGIN),
        "candidate_plugin_build_manifest": str(PLUGIN_SOURCES),
        "candidate_plugin_build_manifest_sha256": sha(PLUGIN_SOURCES),
        "yosys_version": version, "source_commits": revisions,
        "settings": list(SETTINGS), "physical_cpus": list(map(list, cpus)), "threads_per_case": THREADS,
        "frontend": frozen["frontend"], "mapping": frozen["backend"],
    }
    return frozen, record, env


def physical_cpus():
    text = subprocess.check_output(["lscpu", "-p=CPU,CORE,SOCKET,ONLINE"], text=True)
    allowed = os.sched_getaffinity(0)
    return {int(cpu): (socket, core)
            for cpu, core, socket, online in csv.reader(
                line for line in text.splitlines() if not line.startswith("#"))
            if online == "Y" and int(cpu) in allowed}


def timed(name, command, folder, cpus, env):
    command = ["taskset", "--cpu-list", cpu_list(cpus), "/usr/bin/time",
               "-f", "%e,%M", "-o", f"{name}.time", *map(str, command)]
    with (folder / f"{name}.log").open("wb") as log:
        result = subprocess.run(command, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
    wall, rss = (folder / f"{name}.time").read_text().splitlines()[-1].split(",")
    return {"command": command, "exit": result.returncode, "wall_s": float(wall), "peak_kib": int(rss)}
