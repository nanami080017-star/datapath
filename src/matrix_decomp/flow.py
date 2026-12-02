"""Run the word-matrix frontend and map it with the common DC backend."""

from functools import partial
from pathlib import Path
import re

from src.combined_flow import (
    ADDER_PROTECTION, BIT_STAGES, BOOTH, BOOTH_STAGES, COARSE_AFTER_PROC, FINE_PREFIX, PROTECT_STAGES,
    MATRIX_PRODUCT_PLUGIN as MATRIX, MATRIX_SOURCES, prepare_premap, run_flow, sha,
)
from run import LIBERTY

WORD_PREPARATION = ("hierarchy -check -top tc", "proc", "opt_expr", "opt_clean", "opt_merge")
WORD_SNAPSHOT = (
    "write_rtlil word.il", "tee -q -o word_stat.json stat -json",
)
# The matrix pass creates no processes. Retain the constant fold that finished coarse's proc.
WORD_LOWERING = ("opt_expr -keepdc", *COARSE_AFTER_PROC, *FINE_PREFIX)
FRONT_SUFFIX = (
    *WORD_SNAPSHOT, *WORD_LOWERING, *BOOTH_STAGES,
    "tee -q -o pre_techmap.json stat -json",
    *BIT_STAGES, f'plugin -i "{ADDER_PROTECTION}"', *PROTECT_STAGES,
)
MATRIX_FIELDS = (
    "factors", "candidates_add", "candidates_sub", "candidates_mul",
    "bindings_add", "bindings_sub", "bindings_mul", "removed_ops",
    "mux_bits_before", "mux_bits_after", "route_mux_bits",
    "skipped_overlap", "skipped_dependency", "skipped_cost", "runtime_s", "peak_kib",
)
OLD_REWRITE = re.compile(r"\bExecuting (?:NATIVE_SHARE|MUX_NETWORK_TRIAL|MUX_ROUTE_SHARE|SIXTH_(?:RTL|WORD)_REWRITE)\b"
                         r"|^(?:NATIVE_SHARE|MUX_NETWORK_TRIAL|MUX_ROUTE_SHARE|SIXTH_RTL_REWRITE) ", re.M)
TOP_METRICS = re.compile(r"^MATRIX_DECOMP module=tc ([^\n]+)$", re.M)


def front_script(source, *, control, affine=None, tree=None, placement=None):
    command = ["matrix_decomp"]
    if placement:
        command.extend(("-placement", placement))
    if affine:
        command.extend(("-affine", affine))
    if tree:
        command.extend(("-product-tree", tree))
    matrix = () if control else (f'plugin -i "{MATRIX}"', " ".join(command))
    return "\n".join((
        f"scratchpad -set datapath.liberty {LIBERTY}", f'read_verilog "{source}"',
        *WORD_PREPARATION, *matrix, *FRONT_SUFFIX,
    )) + "\n"


def prepare(case, out, cpus, manifest, manifest_sha, front):
    log = (out / "front.log").read_text()
    if OLD_REWRITE.search(log):
        raise RuntimeError(f"{case}: unexpected legacy word pass, see {out / 'front.log'}")
    metrics = TOP_METRICS.findall(log)
    control = manifest["matrix_control"]
    if len(metrics) != int(not control):
        raise RuntimeError(f"{case}: unexpected matrix metrics, see {out / 'front.log'}")

    prepared = prepare_premap(case, out, cpus, manifest, manifest_sha, front, log)
    if manifest_sha:
        prepared["artifacts"].update(
            (name, sha(out / name)) for name in ("word.il", "word_stat.json", "pre_techmap.json")
        )
    if not control:
        values = dict(field.split("=", 1) for field in metrics[0].split())
        prepared["matrix"] = {key: (float(values[key]) if key == "runtime_s" else int(values[key]))
                              for key in MATRIX_FIELDS}
        for key in ("affine_groups", "placements"):
            if key in values:
                prepared["matrix"][key] = int(values[key])
    return prepared


def matrix_metrics(prepared):
    return {f"matrix_{key}": value for key, value in prepared.get("matrix", {}).items()}


def run_matrix(numbers, output, env, groups, jobs, now, control, *,
               affine=None, tree=None, placement=None, record_hashes=True):
    script = partial(front_script, control=control, affine=affine, tree=tree, placement=placement)
    dependencies = (Path(__file__).resolve(),)
    if not control:
        dependencies += (MATRIX_SOURCES,)
    manifest = {"flow": "matrix", "matrix_control": control}
    columns = (*(f"matrix_{key}" for key in MATRIX_FIELDS), "matrix_affine_groups", "matrix_placements")
    return run_flow(numbers, output, env, groups, jobs, now, mapper="dc", manifest=manifest,
                    extra_columns=columns, script=script, plugins=(BOOTH,), dependencies=dependencies,
                    prepare_case=prepare, metrics=matrix_metrics, record_hashes=record_hashes)
