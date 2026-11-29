#!/usr/bin/env python3
"""Run unconstrained synthesis and report CombArea for MutexShare cases."""
import argparse
import csv
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timedelta, timezone
import hashlib
import json
import os
from pathlib import Path
from queue import Queue
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
DATASET = ROOT / "benchmarks/rtl/MutexShare-Case-Set"
LIBERTY = DATASET / "lib/gscl45nm.lib"
YOSYS = ROOT / "tools/local/bin/yosys"
ABC = ROOT / "tools/abc/abc"
THREADS = 4
ABC_SCRIPT = ("strash; &get -n; &fraig -x; &put; scorr; dc2; dretime; "
              "strash; &get -n; &dch -f; &put; amap")

VERIFY_ABC_SCRIPT = ("read_blif miter.blif; strash; collapse -r; strash; sat; "
                     "write_cex -n bdd.cex")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", type=int, nargs="+", required=True,
                        help="MutexShare case numbers (1-5000)")
    parser.add_argument("--name", help="Output directory name under run/")
    parser.add_argument("--flow", choices=("optimized", "baseline"),
                        help="Sixth-profile optimization (default) or the stock Yosys and ABC baseline")
    parser.add_argument("--mapper", choices=("dc", "abc"),
                        help="Backend for the sixth-profile frontend (default: dc). The stock baseline uses abc.")
    parser.add_argument("--verify-run", metavar="NAME",
                        help="SAT-check selected final netlists in an existing run")
    parser.add_argument("--verify-timeout", type=int, metavar="SECONDS",
                        help="Wall-clock limit in seconds per verified case (default: 30; 0 disables it)")
    parser.add_argument("--jobs", type=int, default=10,
                        help="Concurrent cases (synthesis: 1-10, verification: 1-40, default: 10)")
    args = parser.parse_args()
    verifying = args.verify_run is not None
    max_jobs = 40 if verifying else 10
    if not 1 <= args.jobs <= max_jobs:
        parser.error(f"--jobs must be between 1 and {max_jobs}")
    if verifying:
        if any(value is not None for value in (args.name, args.flow, args.mapper)):
            parser.error("--verify-run takes an existing run name and verification options")
        if args.verify_timeout is not None and args.verify_timeout < 0:
            parser.error("--verify-timeout must be non-negative")
    elif args.verify_timeout is not None:
        parser.error("--verify-timeout requires --verify-run")
    if args.flow == "baseline" and args.mapper == "dc":
        parser.error("the stock baseline uses ABC; use --flow optimized for DC")
    if any(n < 1 or n > 5000 for n in args.case):
        parser.error("--case must be between 1 and 5000")
    now = datetime.now(timezone(timedelta(hours=8)))
    stamp = now.strftime("%Y%m%d_%H%M%S_%f")
    name = args.verify_run if args.verify_run is not None else args.name
    if name is None:
        name = stamp
    if not name or Path(name).name != name or name in (".", ".."):
        parser.error("--name and --verify-run take a single directory name under run/")
    cases = list(dict.fromkeys(args.case))
    workers = min(args.jobs, len(cases))
    threads = 1 if verifying else THREADS
    groups = physical_cpu_groups(workers, threads)
    output = ROOT / "run" / name
    if args.verify_run is None:
        output.mkdir(parents=True)

    raw_env = subprocess.check_output(
        ["bash", "-c", 'source "$1" >/dev/null && env -0',
         "bash", str(ROOT / "tools/env.sh")])
    env = dict(item.split("=", 1) for item in raw_env.decode().rstrip("\0").split("\0"))
    env["YOSYS_MAX_THREADS"] = str(threads)
    if not verifying and args.flow != "baseline":
        from src.combined_flow import run_combined

        return run_combined(cases, output, env, groups, args.jobs, now, args.mapper or "dc")
    slots = Queue()
    for cpus in groups:
        slots.put(cpus)
    if verifying:
        timeout = 30 if args.verify_timeout is None else args.verify_timeout
        return verify_run(cases, output, env, slots, groups, timeout, stamp)
    inputs = [LIBERTY] + [
        DATASET / "case" / f"case_{n:04d}" / "tc.v" for n in cases]
    repos = ["tools/yosys", "tools/abc", "benchmarks/rtl/MutexShare-Case-Set"]
    manifest = {
        "flow": "upstream Yosys synth -noabc and ABC amap default area-oriented mapping",
        "mapper": "abc",
        "abc_script": ABC_SCRIPT,
        "created": now.isoformat(),
        "arguments": sys.argv[1:],
        "resources": {"max_concurrent_cases": args.jobs,
                      "YOSYS_MAX_THREADS": THREADS, "physical_cpu_groups": groups},
        "runner_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        "versions": {
            "yosys": subprocess.check_output(
                [str(YOSYS), "-V"], env=env, cwd=output, text=True).strip(),
            "abc": subprocess.check_output(
                [str(ABC), "-c", "version"], env=env, cwd=output, text=True).strip(),
        },
        "commits": {repo: subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT / repo, text=True).strip()
            for repo in repos},
        "binary_sha256": {str(p.relative_to(ROOT)):
            hashlib.sha256(p.read_bytes()).hexdigest() for p in (YOSYS, ABC)},
        "inputs_sha256": {str(p.relative_to(ROOT)):
            hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs},
    }
    (output / "run.json").write_text(json.dumps(manifest, indent=2) + "\n")
    with (output / "results.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=["case", "CombArea", "elapsed_s"])
        writer.writeheader()
        with ThreadPoolExecutor(max_workers=workers) as executor:
            futures = [executor.submit(run_baseline_case, number, output, env, slots)
                       for number in cases]
            for future in as_completed(futures):
                result = future.result()
                writer.writerow(result)
                stream.flush()
                print(f"{result['case']}: CombArea={result['CombArea']:.6f}, "
                      f"elapsed={result['elapsed_s']:.3f}s", flush=True)
    print(f"Results: {output}", flush=True)


def physical_cpu_groups(workers, threads):
    allowed = os.sched_getaffinity(0)
    topology = subprocess.check_output(
        ["lscpu", "-p=CPU,CORE,SOCKET,ONLINE"], text=True)
    physical = {}
    for cpu, core, socket, online in csv.reader(
            line for line in topology.splitlines() if not line.startswith("#")):
        if online == "Y" and int(cpu) in allowed:
            physical.setdefault((socket, core), int(cpu))
    cpus = list(physical.values())
    if len(cpus) < workers * threads:
        raise ValueError(f"{workers} concurrent cases require "
                         f"{workers * threads} physical cores; {len(cpus)} available")
    return [cpus[i:i + threads] for i in range(0, workers * threads, threads)]


def verify_run(cases, run, env, slots, groups, timeout, stamp):
    manifest = json.loads((run / "run.json").read_text())
    inputs = manifest["inputs_sha256"]
    liberty_sha = hashlib.sha256(LIBERTY.read_bytes()).hexdigest()
    if liberty_sha != inputs[str(LIBERTY.relative_to(ROOT))]:
        raise ValueError(f"Liberty differs from run {run.name}")

    output = run / "verification" / stamp
    output.mkdir(parents=True)
    (output / "run.json").write_text(json.dumps({
        "synthesis_run": str(run),
        "arguments": sys.argv[1:],
        "yosys_sha256": hashlib.sha256(YOSYS.read_bytes()).hexdigest(),
        "runner_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        "liberty_sha256": liberty_sha,
        "abc_sha256": hashlib.sha256(ABC.read_bytes()).hexdigest(),
        "bdd_sat_script": VERIFY_ABC_SCRIPT,
        "case_timeout_s": timeout,
        "physical_cpu_groups": groups,
        "YOSYS_MAX_THREADS": int(env["YOSYS_MAX_THREADS"]),
    }, indent=2) + "\n")

    table = output / "results.csv"
    counts = []
    with table.open("w", newline="") as stream, ThreadPoolExecutor(max_workers=len(groups)) as executor:
        jobs = [executor.submit(verify_case, number, run, output, env, slots, inputs, timeout)
                for number in cases]
        completed = as_completed(jobs)
        first = next(completed).result()
        writer = csv.DictWriter(stream, fieldnames=list(first))
        writer.writeheader()
        writer.writerow(first)
        stream.flush()
        counts.append(first["equivalence"])
        for job in completed:
            result = job.result()
            writer.writerow(result)
            stream.flush()
            counts.append(result["equivalence"])
    print(f"SAT results: {table}", flush=True)
    return int(any(status != "equivalent" for status in counts))


def time_remaining(deadline):
    return max(0, deadline - time.monotonic()) if deadline is not None else None


def verify_case(number, run, output, env, slots, inputs, timeout):
    case = f"case_{number:04d}"
    rtl = DATASET / "case" / case / "tc.v"
    rtl_sha = hashlib.sha256(rtl.read_bytes()).hexdigest()
    if rtl_sha != inputs[str(rtl.relative_to(ROOT))]:
        raise ValueError(f"{case}: RTL differs from run {run.name}")
    netlist = run / case / "netlist.v"
    netlist_sha = hashlib.sha256(netlist.read_bytes()).hexdigest()
    folder = output / case
    folder.mkdir()
    # Lower each design before creating the miter to keep its X-aware $eqx cells.
    miter = f"""read_verilog "{rtl}"
hierarchy -check -top tc
proc
flatten
techmap
opt -fast -keepdc
rename tc gold
design -stash rtl

read_liberty "{LIBERTY}"
read_verilog "{netlist}"
hierarchy -check -top tc
tee -q -o area.json stat -json -liberty "{LIBERTY}"
flatten
techmap
opt -fast -keepdc
rename tc gate
design -copy-from rtl gold

miter -equiv -flatten -make_outputs gold gate miter
hierarchy -top miter
"""
    cpus = slots.get()
    affinity = ["taskset", "--cpu-list", ",".join(map(str, cpus))]
    start = time.monotonic()
    deadline = start + timeout if timeout else None
    proof_method = "bdd_sat"
    try:
        if verify_bdd(miter, folder, affinity, env, deadline):
            equivalence = "equivalent"
        else:
            proof_method = "yosys_sat"
            equivalence, proof_method = verify_yosys_sat(miter, folder, affinity, env, deadline)
    except subprocess.TimeoutExpired:
        equivalence = "timeout"
    finally:
        slots.put(cpus)
    elapsed = time.monotonic() - start
    comb_area = None
    if equivalence == "equivalent":
        area = json.loads((folder / "area.json").read_text())["design"]
        comb_area = area["area"] - area["sequential_area"]
    print(f"{case}: SAT={equivalence}, elapsed={elapsed:.3f}s", flush=True)
    return {"case": case, "equivalence": equivalence, "proof_method": proof_method,
            "verified_CombArea": comb_area,
            "verification_s": elapsed, "netlist_sha256": netlist_sha, "rtl_sha256": rtl_sha}


def verify_bdd(miter, folder, affinity, env, deadline):
    script = folder / "bdd.ys"
    # Encode internal X values before exporting the single comparison output.
    # Only xprop's defined-input assumptions are removed: ABC inputs are Boolean.
    script.write_text(miter + """delete -output w:gold_* w:gate_*
opt_clean
select -assert-none t:$assume
xprop -formal -assume-def-inputs
chformal -assume -remove
techmap
aigmap
opt_clean -purge
check -assert
select -assert-none t:* t:$_AND_ %d t:$_NOT_ %d
write_blif -noalias -undef - $undef miter.blif
""")
    log = folder / "bdd.log"
    blif = folder / "miter.blif"
    try:
        with log.open("w") as stream:
            subprocess.run(affinity + [str(YOSYS), "-s", script.name], cwd=folder,
                           env=env, stdout=stream, stderr=subprocess.STDOUT, check=True,
                           timeout=time_remaining(deadline))
        lines = blif.read_text().splitlines(keepends=True)
        if ".outputs trigger\n" not in lines or any("$undef" in line for line in lines):
            raise RuntimeError(f"Expected a Boolean trigger in {blif}")
        for index, line in enumerate(lines):
            if line.startswith(".inputs "):
                # Put selector bits first, then interleave operand bits by column.
                lines[index] = ".inputs " + " ".join(sorted(line.split()[1:], key=bdd_input_order)) + "\n"
                break
        blif.write_text("".join(lines))
        with log.open("a") as stream:
            remaining = time_remaining(deadline)
            abc_budget = remaining / 2 if remaining is not None else None
            try:
                subprocess.run(affinity + [str(ABC), "-c", VERIFY_ABC_SCRIPT], cwd=folder,
                               env=env, stdout=stream, stderr=subprocess.STDOUT,
                               timeout=abc_budget)
            except subprocess.TimeoutExpired:
                stream.write(f"ABC verification reached its {abc_budget:.3f}s budget.\n")
                (folder / "bdd.cex").unlink(missing_ok=True)
                return False
    finally:
        blif.unlink(missing_ok=True)
    return "\nUNSATISFIABLE " in log.read_text()


def bdd_input_order(name):
    port, bracket, index = name.rpartition("[")
    return (not name.startswith("in_sel_"), int(index[:-1]) if bracket else 0, port or name)


def verify_yosys_sat(miter, folder, affinity, env, deadline):
    script = folder / "verify.ys"
    witness = folder / "bdd.cex"
    constraints = ""
    if witness.is_file():
        assignments = (entry.split("=") for entry in witness.read_text().split())
        constraints = "".join(f" -set {name} {value}" for name, value in assignments)
        witness.unlink()
    script.write_text(miter + (
        "sat -set-def-inputs -prove trigger 0 -show-inputs -show-outputs "
        f"-dump_json counterexample.json{constraints}\n"
    ))
    log = folder / "verify.log"
    with log.open("w") as stream:
        subprocess.run(affinity + [str(YOSYS), "-s", script.name], cwd=folder, env=env,
                       stdout=stream, stderr=subprocess.STDOUT, check=True,
                       timeout=time_remaining(deadline))
    text = log.read_text()
    if "SAT proof finished - model found: FAIL!" in text:
        return "counterexample", "bdd_sat_replay" if constraints else "yosys_sat"
    if "Interrupted SAT solver: TIMEOUT!" in text:
        return "timeout", "yosys_sat"
    if "SAT proof finished - no model found: SUCCESS!" in text:
        if constraints:
            raise RuntimeError(f"ABC counterexample did not reproduce. See {log}")
        return "equivalent", "yosys_sat"
    raise RuntimeError(f"No SAT result in {log}")


def abc_mapping_script():
    return (f'abc -exe "{ABC}" -liberty "{LIBERTY}" -script "+{ABC_SCRIPT}"\n'
            'clean\nwrite_verilog netlist.v\n'
            f'tee -o area.json stat -json -liberty "{LIBERTY}"\n')


def run_baseline_case(number, output, env, slots):
    case = f"case_{number:04d}"
    folder = output / case
    folder.mkdir()
    rtl = DATASET / "case" / case / "tc.v"
    script = folder / "flow.ys"
    script.write_text(f'read_verilog "{rtl}"\nsynth -top tc -noabc\n' + abc_mapping_script())
    cpus = slots.get()
    try:
        command = ["taskset", "--cpu-list", ",".join(map(str, cpus)), str(YOSYS), "-s", str(script)]
        start = time.monotonic()
        with (folder / "yosys.log").open("w") as log:
            subprocess.run(command, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
        end = time.monotonic()
        (folder / "execution.json").write_text(json.dumps({
            "command": command, "commands": [command], "physical_cpus": cpus, "YOSYS_MAX_THREADS": THREADS,
            "started_monotonic_s": start, "finished_monotonic_s": end,
        }, indent=2) + "\n")
        area = json.loads((folder / "area.json").read_text())["design"]
        return {"case": case,
                "CombArea": area["area"] - area["sequential_area"],
                "elapsed_s": end - start}
    finally:
        slots.put(cpus)


if __name__ == "__main__":
    sys.exit(main())
