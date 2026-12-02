"""Yosys stages for open-array-columns."""
from pathlib import Path

SOURCE = Path(__file__).resolve().parent
PROJECT = SOURCE.parent
BUILD = PROJECT / "build" / "src2"
DATASET = PROJECT / "benchmarks" / "rtl" / "MutexShare-Case-Set"
LIBERTY = DATASET / "lib" / "gscl45nm.lib"

PLUGINS = tuple(BUILD / f"{name}.so" for name in (
    "native_share",
    "booth_dadda",
    "mux_network_trial",
    "mux_route_share",
    "adder_protection",
    "word_rewrite",
))


def front_script(rtl):
    return f"""scratchpad -set datapath.liberty {LIBERTY}
# Keep selectors and arithmetic at word level for the early rewrite.
read_verilog "{rtl}"
synth -top tc -noabc -run begin:coarse
proc -noopt
mixed_depth
# Resume the coarse synthesis sequence after the word rewrite.
opt_expr -keepdc
opt_expr
check
opt_clean
opt -nodffe -nosdff
fsm
opt
wreduce
peepopt
opt_clean
alumacc
share
opt
memory -nomap
opt_clean
opt -fast -full
memory_map
opt -full
# Route word-level signals before lowering the arithmetic.
mux_network_trial
mux_route_share
output_ripple
# Use the wide Booth kernels and leave the selected 16-bit products in MACC form.
booth_dadda
alumacc tc/t:$mul tc/r:A_WIDTH=16 %i tc/r:B_WIDTH=16 %i tc/r:Y_WIDTH=32 %i
plugin -i "{BUILD / 'auto_matrix_guards.so'}"
auto_matrix_guards
maccmap
plugin -i "{BUILD / 'auto_carry.so'}"
auto_carry
# Expose gate-level endpoints before choosing protected library adders.
techmap
opt -fast
hierarchy -check
stat
check -assert
write_verilog -noattr raw_premap.v
read_liberty -lib "{LIBERTY}"
adder_protect -manifest protected_instances.txt
write_verilog -noattr premap.v
"""
