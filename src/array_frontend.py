"""Construct word-to-gate stages in execution order for the GSCL45 array flows."""
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]
BUILD = PROJECT / "build"
SNAPSHOT = PROJECT / "baselines/array16/snapshot"
OPEN_ARRAY_COLUMNS = "open-array-columns"


def plugin_pass(path, command):
    return (f'plugin -i "{path}"', command)


def built_plugin(name):
    return BUILD / name / (name + ".so")


MIXED_DEPTH = plugin_pass(BUILD / "auto_mixed_depth/mixed_depth.so", "mixed_depth -array16")
MATRIX_GUARDS = "auto_matrix_guards"
WIDE_BOOTH_AND_WORD_PRODUCTS = (
    "booth_dadda",
    "alumacc tc/t:$mul tc/r:A_WIDTH=16 %i tc/r:B_WIDTH=16 %i tc/r:Y_WIDTH=32 %i",
)


def column_stages(engine, *, word, products, reducer):
    """Only the word implementation, multiplier lowering and column reducer vary."""
    return (
        "synth -top tc -noabc -run begin:coarse", "proc -noopt",
        *word, "opt_expr -keepdc",
        *engine.COARSE_AFTER_PROC, *engine.FINE_PREFIX,
        "mux_network_trial", "mux_route_share", "sixth_word_rewrite -ripple",
        *products, *plugin_pass(built_plugin(reducer), reducer),
        "maccmap", *plugin_pass(built_plugin("auto_carry"), "auto_carry"),
        *engine.BIT_STAGES, *engine.PROTECT_STAGES,
    )


def open_array_stages(engine):
    # Keep 16x16 products in word form until their observed-width column reduction.
    return column_stages(engine, word=MIXED_DEPTH, products=WIDE_BOOTH_AND_WORD_PRODUCTS,
                         reducer=MATRIX_GUARDS)

