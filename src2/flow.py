"""Run the standalone open-array-columns frontend and DC map-only backend."""
import argparse
from collections import Counter
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import csv
from datetime import datetime, timedelta, timezone
import json
import os
import re
import subprocess
from time import monotonic, sleep

from .frontend import DATASET, LIBERTY, PLUGINS, PROJECT, SOURCE, front_script

YOSYS = PROJECT / "tools" / "local" / "bin" / "yosys"
DATABASE = PROJECT / "build" / "dc" / "gscl45nm.db"
DC = "/hpc2ssd/Edatools/synopsys/design_compiler/Y-2026.03-SP2/bin/dc_shell"
MAP_SCRIPT = SOURCE / "dc" / "map.tcl"
THREADS = 4

DC_AREA = re.compile(r"^Combinational area:\s+([0-9.eE+-]+)\s*$", re.M)
DC_COMPILE = re.compile(r"^DC_MAPPING_SECONDS ([0-9.]+)$", re.M)
DC_VERSION = re.compile(r"^\s*(Version [^\n]+)", re.M)


def shell_environment(command, *args, env=None):
    raw = subprocess.check_output(["bash", "-ec", command + " && env -0", "bash", *args], env=env)
    return dict(entry.split("=", 1) for entry in os.fsdecode(raw).rstrip("\0").split("\0"))


def write_json(path, contents):
    path.write_text(json.dumps(contents, indent=2) + "\n")


def launch(label, command, folder, env):
    command = ["/usr/bin/time", "-f", "%e,%M", "-o", f"{label}.time", *map(str, command)]
    with (folder / f"{label}.log").open("wb") as stream:
        started = monotonic()
        process = subprocess.Popen(command, cwd=folder, env=env, stdout=stream, stderr=subprocess.STDOUT)
    return process, command, started


def finish(label, folder, process, command, started):
    status = process.wait()
    finished = monotonic()
    wall, rss = (folder / f"{label}.time").read_text().splitlines()[-1].split(",")
    return {
        "command": command, "exit": status, "wall_s": float(wall), "peak_kib": int(rss),
        "started_monotonic_s": started, "finished_monotonic_s": finished,
    }


def map_dc(case_dir, env):
    dc_dir = case_dir / "dc"
    dc_dir.mkdir()
    (case_dir / DATABASE.name).symlink_to(DATABASE)
    (dc_dir / "premap.v").symlink_to("../premap.v")

    attempts = []
    while True:
        label = f"dc_attempt_{len(attempts) + 1:04d}"
        attempt = finish(label, dc_dir, *launch(label, ["/bin/bash", DC, "-f", MAP_SCRIPT], dc_dir, env))
        attempts.append(attempt)
        log = dc_dir / f"{label}.log"
        text = log.read_text(errors="replace")
        map_only = "\nDC_MAP_ONLY=true\n" in text
        if not (attempt["exit"] and "licenses are in use. (SEC-50)" in text and not map_only):
            break
        print(f"{case_dir.name} 等待 DC 许可证 (SEC-50)", flush=True)
        sleep(12)

    write_json(dc_dir / "execution.json", {"attempts": attempts})
    if attempt["exit"] or not map_only or "\nDC_BACKEND_COMPLETE\n" not in text:
        raise RuntimeError(f"{case_dir.name}: DC map-only failed, see {log}")
    mapped = dc_dir / "dc_mapped.v"
    if not mapped.stat().st_size:
        raise RuntimeError(f"{case_dir.name}: DC produced an empty netlist, see {log}")
    (case_dir / "netlist.v").symlink_to("dc/dc_mapped.v")
    return {
        **attempt,
        "first_started_monotonic_s": attempts[0]["started_monotonic_s"],
        "backend_rss_kib": max(item["peak_kib"] for item in attempts),
        "license_retries": len(attempts) - 1,
        "CombArea": DC_AREA.search((dc_dir / "dc_area.rpt").read_text())[1],
        "dc_compile_s": float(DC_COMPILE.search(text)[1]),
        "dc_version": DC_VERSION.search(text)[1].strip(),
        "dc_log": str(log),
    }


def complete_case(case_dir, job, started, dc_env):
    front = finish("front", case_dir, *job)
    if front["exit"]:
        raise RuntimeError(f"{case_dir.name}: Yosys exited with {front['exit']}, see {case_dir / 'front.log'}")
    manifest = case_dir / "protected_instances.txt"
    protected = Counter(line.split(maxsplit=1)[0] for line in manifest.read_text().splitlines())
    write_json(case_dir / "preparation.json", {"yosys": front, "protected": protected})
    mapped = map_dc(case_dir, dc_env)
    write_json(case_dir / "mapping.json", mapped)

    row = {
        "case": case_dir.name,
        "CombArea": mapped["CombArea"],
        "elapsed_s": round(monotonic() - started, 6),
        "tool_s": round(front["wall_s"] + mapped["wall_s"], 6),
        "front_s": front["wall_s"],
        "dc_s": mapped["wall_s"],
        "dc_compile_s": mapped["dc_compile_s"],
        "handoff_s": round(mapped["first_started_monotonic_s"] - front["finished_monotonic_s"], 6),
        "front_rss_kib": front["peak_kib"],
        "backend_rss_kib": mapped["backend_rss_kib"],
        "rss_kib": max(front["peak_kib"], mapped["backend_rss_kib"]),
        "fax": protected["FAX1"],
        "hax": protected["HAX1"],
        "license_retries": mapped["license_retries"],
        "mapping_origin": "fresh_dc",
    }
    write_json(case_dir / "result.json", row)
    return row


def run_cases(cases, output, jobs, front_env, dc_env):
    command = [YOSYS, "-g", "-QT", *(arg for plugin in PLUGINS for arg in ("-m", plugin)), "-s", "front.ys"]
    slots = min(jobs, len(cases))
    queue = iter(cases)
    with ThreadPoolExecutor(max_workers=slots) as workers:
        def start_case(case):
            started = monotonic()
            folder = output / case
            folder.mkdir()
            rtl = DATASET / "case" / case / "tc.v"
            (folder / "front.ys").write_text(front_script(rtl))
            job = launch("front", command, folder, front_env)
            return workers.submit(complete_case, folder, job, started, dc_env)

        # Keep each slot occupied from Yosys launch until DC has reported area.
        running = {start_case(next(queue)) for _ in range(slots)}
        while running:
            done, running = wait(running, return_when=FIRST_COMPLETED)
            for future in done:
                row = future.result()
                case = next(queue, None)
                if case is not None:
                    running.add(start_case(case))
                yield row


def run(numbers, name, jobs):
    cases = [f"case_{n:04d}" for n in dict.fromkeys(numbers)]
    output = PROJECT / "run" / name
    output.mkdir(parents=True)
    front_env = shell_environment('source "$1" >/dev/null', str(PROJECT / "tools" / "env.sh"))
    front_env["YOSYS_MAX_THREADS"] = str(THREADS)
    dc_env = shell_environment(
        "source /usr/local/Modules/init/bash && "
        "module use /hpc2ssd/Edatools/system/modules-5.2/modulefiles && "
        "module load tools/Misc/lic/eda", env=front_env,
    )
    write_json(output / "run.json", {
        "created": datetime.now(timezone.utc).isoformat(),
        "flow": "open-array-columns",
        "mapper": "dc",
        "cases": cases,
        "max_concurrent_cases": jobs,
        "YOSYS_MAX_THREADS": THREADS,
        "cpu_affinity": "inherited",
        "yosys_version": subprocess.check_output([YOSYS, "-V"], env=front_env, text=True).strip(),
        "yosys": str(YOSYS),
        "dc_shell": DC,
        "liberty": str(LIBERTY),
        "database": str(DATABASE),
        "mapping_script": str(MAP_SCRIPT),
        "frontend_plugins": list(map(str, PLUGINS)),
        "frontend": front_script("<case original RTL>").splitlines(),
    })
    with (output / "results.csv").open("w", newline="") as stream:
        for index, row in enumerate(run_cases(cases, output, jobs, front_env, dc_env)):
            if index == 0:
                writer = csv.DictWriter(stream, fieldnames=row)
                writer.writeheader()
            writer.writerow(row)
            stream.flush()
            print(f"{row['case']} area={row['CombArea']} elapsed={row['elapsed_s']}s", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", type=int, nargs="+", required=True)
    parser.add_argument("--name")
    parser.add_argument("--jobs", type=int, default=10)
    args = parser.parse_args()
    if any(not 1 <= number <= 5000 for number in args.case):
        parser.error("--case must be between 1 and 5000")
    if not 1 <= args.jobs <= 10:
        parser.error("--jobs must be between 1 and 10")
    name = args.name
    if name is None:
        name = datetime.now(timezone(timedelta(hours=8))).strftime("src2_%Y%m%d_%H%M%S_%f")
    if not name or "/" in name or name in (".", ".."):
        parser.error("--name must be a single directory name")
    run(args.case, name, args.jobs)


if __name__ == "__main__":
    main()
