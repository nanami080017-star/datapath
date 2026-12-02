"""Run the default arithmetic frontend and its comparisons with the pinned mapping tools."""
import csv
from datetime import datetime, timezone
from functools import partial
from itertools import chain
import os
import subprocess
import sys

from .array_frontend import (MATRIX_GUARDS, OPEN_ARRAY_COLUMNS, PROJECT, SNAPSHOT,
                             built_plugin, open_array_stages)
from .block_trials.frozen_trial import BLOCK_TRIALS, trial_frontend, trial_preparer


def run(profile, name, jobs, numbers):
    # This worker has its own interpreter. The snapshot's combined_flow imports
    # tool, dataset and database locations from its sibling run.py.
    sys.path[:0] = [str(SNAPSHOT / "src"), str(SNAPSHOT)]
    import combined_flow as engine

    if profile == OPEN_ARRAY_COLUMNS:
        stages = open_array_stages(engine)
        plugins, prepare = engine.FRONT_PLUGINS, engine.prepare
        main_plugin = built_plugin(MATRIX_GUARDS)
        flow_name = OPEN_ARRAY_COLUMNS
    else:
        stages, plugins, main_plugin = trial_frontend(profile, engine)
        prepare = trial_preparer(profile, engine)
        prefix = "" if profile in BLOCK_TRIALS else "auto_"
        flow_name = "frozen array16 plus " + prefix + profile
    script = partial(engine.render_front, stages=stages)
    output = PROJECT / "run" / name
    output.mkdir(parents=True)
    raw_env = subprocess.check_output(["bash", "-ec", 'source "$1" >/dev/null && env -0',
                                       "bash", str(SNAPSHOT / "tools/env.sh")])
    env = dict(item.split("=", 1) for item in os.fsdecode(raw_env).rstrip("\0").split("\0"))
    env["YOSYS_MAX_THREADS"] = str(engine.THREADS)
    cases = [f"case_{n:04d}" for n in numbers]
    groups = [None] * min(jobs, len(cases))
    manifest = {
        **engine.backend_profile("dc", env, output, record_hashes=False),
        "created": datetime.now(timezone.utc).isoformat(), "flow": flow_name,
        "baseline": str(SNAPSHOT), "plugin": str(main_plugin) if main_plugin else None,
        "cases": cases, "frontend_plugins": [str(p) for p in plugins],
        "frontend": script("<case original RTL>").splitlines(),
        "resources": {"max_concurrent_cases": jobs, "YOSYS_MAX_THREADS": engine.THREADS,
                      "cpu_affinity": "inherited"},
        "elapsed_s": "Case wall time through mapping metadata, including frontend, handoff and retries",
    }
    engine.write(output / "run.json", manifest)
    rows = engine.run_cases(cases, output, env, groups, manifest, "", script, plugins,
                            prepare, engine.combined_metrics, engine.dc_environment(env))
    with (output / "results.csv").open("w", newline="") as stream:
        first = next(rows)
        writer = csv.DictWriter(stream, fieldnames=first.keys())
        writer.writeheader()
        for row in chain((first,), rows):
            writer.writerow(row)
            stream.flush()
            print(f"{row['case']} area={row['CombArea']} elapsed={row['elapsed_s']}s", flush=True)


if __name__ == "__main__":
    profile, name, concurrency, *numbers = sys.argv[1:]
    run(profile, name, int(concurrency), map(int, numbers))

