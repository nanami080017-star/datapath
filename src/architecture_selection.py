"""Choose between two fresh frontends before running the case's DC mapping."""

from functools import partial
from pathlib import Path
from time import monotonic

from src.combined_flow import (
    ROOT, SOURCE, combined_metrics, finish_front, launch_front, prepare, rtl, run_flow, timed, write,
)
from src.module_binding.choose import choose, price


ALTERNATIVES = ("baseline", "candidate")
DIRECTORIES = {name: Path("alternatives") / name for name in ALTERNATIVES}
HANDOFF = (
    "premap.v", "protected_instances.txt", "raw_premap.v", "front.log", "front.ys", "front.time",
)
COLUMNS = (
    "architecture_selected", "architecture_baseline_price_u", "architecture_candidate_price_u",
    "architecture_preparation_s", "architecture_preparation_peak_kib",
)
CHOICE_FILE = "architecture_choice.json"
PRICE_PLUGIN = ROOT / "build/module_binding/whole_cost.so"


def quote(folder, cpus, env):
    def run(command, env):
        nonlocal timing
        timing = timed("price", command, folder, cpus, env)
        return timing["exit"], (folder / "price.log").read_text(errors="replace")

    timing = None
    scored = price(folder / "premap.v", env, run=run)
    return {**scored, "process": timing}


def prepare_selected(case, out, cpus, manifest, manifest_sha, candidate_front, *, baseline, plugins, env):
    baseline_dir = out / DIRECTORIES["baseline"]
    baseline_dir.mkdir()
    source = rtl(case)
    baseline_job = launch_front(source, baseline_dir, cpus, env, baseline, plugins)
    fronts = {"baseline": finish_front(case, baseline_dir, baseline_job), "candidate": candidate_front}

    records = {}
    preparations = {}
    for name in ALTERNATIVES:
        folder = out / DIRECTORIES[name]
        front = fronts[name]
        prepared = prepare(case, folder, cpus, manifest, manifest_sha, front)
        write(folder / "preparation.json", prepared)
        preparations[name] = prepared
        records[name] = {
            "directory": str(DIRECTORIES[name]),
            "frontend": front,
            "price": quote(folder, cpus, env),
            "products": prepared["products"],
            "product_kernels": prepared["product_kernels"],
            "protected": prepared["protected"],
        }

    started = monotonic()
    selected = choose([{"name": name, "total_u": records[name]["price"]["total_u"]}
                       for name in ALTERNATIVES])["name"]
    for artifact in HANDOFF:
        (out / artifact).symlink_to(DIRECTORIES[selected] / artifact)

    processes = [record["frontend"] for record in records.values()]
    processes.extend(record["price"]["process"] for record in records.values())
    finished = monotonic()
    resources = {
        "wall_s": round(finished - candidate_front["started_monotonic_s"], 6),
        "tool_s": round(sum(process["wall_s"] for process in processes), 6),
        "peak_kib": max(process["peak_kib"] for process in processes),
    }
    write(out / CHOICE_FILE, {
        "case": case, "rtl": str(source), "selected": selected, "candidates": records,
        "selection_s": round(finished - started, 6), "preparation": resources,
    })
    return {
        **preparations[selected], "preparation_resources": resources,
        "architecture_selection": {
            "record": CHOICE_FILE, "selected": selected,
            **{f"{name}_price_u": record["price"]["total_u"] for name, record in records.items()},
        },
    }


def selection_metrics(prepared):
    selected = prepared["architecture_selection"]
    resources = prepared["preparation_resources"]
    return {
        **combined_metrics(prepared),
        "architecture_selected": selected["selected"],
        "architecture_baseline_price_u": selected["baseline_price_u"],
        "architecture_candidate_price_u": selected["candidate_price_u"],
        "architecture_preparation_s": resources["wall_s"],
        "architecture_preparation_peak_kib": resources["peak_kib"],
    }


def run_architecture_selection(numbers, output, env, groups, jobs, now, *, manifest, columns,
                               script, baseline, plugins, dependencies, record_hashes):
    manifest["architecture_selection"] = {
        "record": CHOICE_FILE,
        "rtl_template": str(rtl("{case}")),
        "initial_frontend": "candidate",
        "alternatives": {name: str(directory) for name, directory in DIRECTORIES.items()},
        "baseline_frontend": baseline("<case original RTL>").splitlines(),
        "metric": "module_whole_cost.total_u",
        "price_plugin": str(PRICE_PLUGIN.relative_to(ROOT)),
        "tie_break": "baseline",
    }
    dependencies += (
        Path(__file__).resolve(), SOURCE / "module_binding/choose.py", SOURCE / "module_binding/whole_cost.cpp",
        PRICE_PLUGIN,
    )
    prepare_case = partial(prepare_selected, baseline=baseline, plugins=plugins, env=env)
    return run_flow(numbers, output, env, groups, jobs, now, mapper="dc", manifest=manifest,
                    extra_columns=(*columns, *COLUMNS), script=script, plugins=plugins,
                    dependencies=dependencies, prepare_case=prepare_case, metrics=selection_metrics,
                    record_hashes=record_hashes, frontend_subdir=DIRECTORIES["candidate"])
