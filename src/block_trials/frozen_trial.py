"""Stage variations for explicitly requested experiments on the frozen array frontend."""
from collections import Counter
from functools import partial
import re

from ..array_frontend import (BUILD, MATRIX_GUARDS, MIXED_DEPTH, OPEN_ARRAY_COLUMNS,
                              built_plugin, column_stages, plugin_pass)

BLOCK_TRIALS = ("encode", "region", "cover")
ARRAY_WORD = ("sixth_word_rewrite -array16",)
PAID_ROUTE = plugin_pass(BUILD / "auto_mandatory_route/mandatory_route.so", "mandatory_route -array16")
COLUMN_TRIALS = {
    # (early word steps, column reducer)
    "columns": (ARRAY_WORD, "auto_columns"),
    "columns-defined": (ARRAY_WORD, "auto_columns_defined"),
    "columns-signed": (ARRAY_WORD, "auto_columns_signed"),
    "columns-signed-defined": (ARRAY_WORD, "auto_columns_signed_defined"),
    "columns-choices": (ARRAY_WORD, "auto_columns_choices"),
    "columns-cut": (ARRAY_WORD, "auto_columns_cut"),
    "columns-late-binding": ((), "auto_columns"),
    "mandatory-route": (PAID_ROUTE, "auto_columns"),
    "mixed-depth": (MIXED_DEPTH, "auto_columns_signed_defined"),
    "matrix-guards": (MIXED_DEPTH, MATRIX_GUARDS),
    "stock-optshare": (MIXED_DEPTH, MATRIX_GUARDS),
    "early-native": (MIXED_DEPTH, MATRIX_GUARDS),
    "early-sat": (MIXED_DEPTH, MATRIX_GUARDS),
    "native-price": (MIXED_DEPTH, MATRIX_GUARDS),
    "recoded-columns": (MIXED_DEPTH, "auto_recoded_columns"),
    "signed-digits": (MIXED_DEPTH, "auto_signed_digits"),
    "signed-digits-defined": (MIXED_DEPTH, "auto_signed_digits"),
}
PARTITIONS = ("partition", "partition-carry", "partition-carry-all", "partition-before-booth", "route-word")
RESEARCH_TRIALS = (
    OPEN_ARRAY_COLUMNS, *COLUMN_TRIALS, *PARTITIONS, "handoff", "products", "sized",
    "macc-first", "carry", "carry-all", "multiply", "word",
)


def column_trial(name, engine):
    word, reducer = COLUMN_TRIALS[name]
    products = (*plugin_pass(engine.ARITHMETIC_PLUGIN, "product_arithmetic -array"), *engine.BOOTH_STAGES)
    stages = list(column_stages(engine, word=word, products=products, reducer=reducer))
    plugins = engine.FRONT_PLUGINS
    if name == "stock-optshare":
        # Save stock dispatch before loading the routing plugins linked to native_share.
        plugins = (BUILD / "auto_stock_optshare/stock_optshare.so",)
        stages[:0] = [*(f'plugin -i "{p}"' for p in engine.FRONT_PLUGINS), "restore_stock_optshare"]
    elif name == "native-price":
        driver = built_plugin("auto_native_protected_quote")
        stages.insert(0, f'plugin -i "{driver}"')
    elif name in ("early-sat", "early-native"):
        before = stages.index("alumacc")
        steps = (("share -aggressive tc/t:$add tc/t:$sub tc/t:$mul",) if name == "early-sat" else
                 plugin_pass(BUILD / "auto_early_word_share/early_word_share.so", "early_word_share"))
        stages[before:before] = steps
    elif name == "signed-digits-defined":
        index = stages.index(engine.PROTECT_ADDERS)
        stages[index:index+1] = plugin_pass(BUILD / "auto_adder_protect_defined/adder_protect_defined.so",
                                             "adder_protect_defined -manifest protected_instances.txt")
    return stages, plugins, built_plugin(reducer)


def trial_frontend(name, engine):
    if name in COLUMN_TRIALS:
        return column_trial(name, engine)

    stages = list(engine.product_steps("array16"))
    command = ("block_" if name in BLOCK_TRIALS else "auto_") + name
    plugin = built_plugin(command)
    index = stages.index("techmap")
    if name in ("handoff", "products", "sized"):
        command = "auto_sized" if name == "sized" else "auto_handoff"
        plugin = built_plugin(command)
        if name == "products":
            # Keep the two word-level product types out of recursive techmap.
            lowering = (
                "chtype -set held_mul tc/t:$mul",
                "chtype -set held_macc tc/t:$macc_v2 tc/r:NPRODUCTS>0 %i",
                "techmap", "chtype -set $mul tc/t:held_mul", "chtype -set $macc_v2 tc/t:held_macc",
            )
        else:
            kept = ("$alu", "$macc", "$macc_v2", "$add", "$sub", "$mul", "$neg")
            lowering = ("techmap tc/c:*" + "".join(f" tc/t:{kind} %d" for kind in kept),)
        stages[index:index+1] = [*lowering, *plugin_pass(plugin, command)]
    elif name in ("macc-first", "carry-all"):
        plugin = None if name == "macc-first" else built_plugin("auto_carry")
        carry = () if plugin is None else plugin_pass(plugin, "auto_carry")
        stages[index:index] = ["maccmap", *carry]
    elif name in PARTITIONS:
        extra = []
        if name == "route-word":
            plugin = built_plugin("auto_route_word")
            command = "auto_route_word"
            extra = [f'plugin -i "{built_plugin("auto_partition")}"']
        elif name in ("partition-carry", "partition-carry-all"):
            plugin = BUILD / command.replace("-", "_") / "auto_partition.so"
            command = "auto_partition -native-carry" + ("-all" if name.endswith("-all") else "")
            extra = [f'plugin -i "{built_plugin("auto_carry")}"']
        elif name == "partition-before-booth":
            # The partition handles the remaining Booth cells itself.
            stages.remove("booth_dadda -narrow")
            index = stages.index("techmap")
            plugin = BUILD / "auto_partition_before_booth/auto_partition.so"
            command = "auto_partition -before-booth"
        stages[index:index+1] = [*extra, *plugin_pass(plugin, command),
                                  *plugin_pass(built_plugin("auto_handoff"), "auto_handoff")]
    else:
        anchor = {"carry": "techmap", "multiply": "techmap", "word": "peepopt",
                  "encode": "sixth_word_rewrite -ripple"}.get(name, engine.WRITE_PREMAP)
        index = stages.index(anchor)
        if name == "cover":
            command += " -manifest protected_instances.txt"
        stages[index:index] = plugin_pass(plugin, command)
    return stages, engine.FRONT_PLUGINS, plugin


def prepare_without_early_word(engine, case, out, cpus, manifest, manifest_sha, front):
    log = (out / "front.log").read_text()
    data = engine.prepare_premap(case, out, cpus, manifest, manifest_sha, front, log)
    (network,) = engine.MUX_NETWORK_METRIC.findall(log)
    (route,) = engine.MUX_ROUTE_METRIC.findall(log)
    data["mux_trials"] = dict(zip(engine.MUX_COLUMNS, (
        int(network[0]), int(network[1]), float(network[2]),
        int(route[0]), int(route[1]), float(route[2]), int(route[3]),
    )))
    ((commits, seconds),) = engine.RIPPLE_METRIC.findall(log)
    data["rtl_rewrite"] = {"early_word_stage": "omitted", "ripple_commits": int(commits),
                           "ripple_s": float(seconds), "wall_s": float(seconds)}
    data["native_accepts"] = dict(Counter(engine.ACCEPT.findall(log)))
    return data


def prepare_cover(engine, case, out, cpus, manifest, manifest_sha, front):
    data = engine.prepare(case, out, cpus, manifest, manifest_sha, front)
    with (out / "front.log").open() as log:
        line = next(line for line in log if line.startswith("BLOCK_COVER FAX1="))
    match = re.search(r"FAX1=(\d+) HAX1=(\d+) removed=(\d+)", line)
    for cell, added in zip(("FAX1", "HAX1"), map(int, match.groups()[:2])):
        if added:
            data["protected"][cell] = data["protected"].get(cell, 0) + added
    data["removed_primitives"] += int(match[3])
    return data


def trial_preparer(name, engine):
    if name == "columns-late-binding":
        return partial(prepare_without_early_word, engine)
    if name == "cover":
        return partial(prepare_cover, engine)
    return engine.prepare

