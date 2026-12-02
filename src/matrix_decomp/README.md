# Word-matrix decomposition

Use the repository's Yosys build and compiler environment on bm6.

    source tools/env.sh
    make -C src/matrix_decomp
    python3 run.py --flow matrix --case 146 245 361 1452 1716 4029 1240 --jobs 7 --name wordmatrix
    python3 run.py --flow matrix --matrix-control --case 146 245 361 1452 1716 4029 1240 --jobs 7 --name wordmatrix_control


The optional `--matrix-placement` argument runs a placement experiment before
word extraction. `whole` routes raw operands of matching expression trees.
`staged` also considers existing intermediate words. `cut` solves a two-label
minimum cut for homogeneous operations on a binary MUX network. `layered`
assigns ordered evaluation stages across a connected MUX network, including
external consumers. `frontier` binds rows with a common top operation and
may stop at different depths on the two input ports. `routed` prices direct
BDD routing and decoded routing for the same frontier candidates. The
default uses the existing matrix flow. Area and timing for these modes are in
[the placement study](../../run/mux_demand_cut_20261130/findings.md).

The matrix flow reads the original RTL and runs hierarchy checking, process
lowering, constant simplification, and merging of identical cells. It executes
the word-level pass before width reduction and arithmetic lowering. Both
variants run the same upstream Yosys coarse synthesis, fine-stage preparation,
Booth–Dadda lowering, bit technology mapping, and adder protection. They use
the same Liberty and Design Compiler map-only scripts as the existing
optimized flow. The adder-protection plugin loads after bit optimization. It
links the existing native library for its area estimator.

The matrix pass operates on whole modules after process lowering. From Yosys
it can be invoked directly via the built plugin and the `matrix_decomp` command.
After arithmetic factoring, the pass extracts typed factor multisets from
multiply chains. Shared results, intermediate truncations and sign extensions
delimit flattening. A group of mux roots can route disjoint branches to shared factor ports while
concurrent outputs keep distinct trees. A one-hot parallel mux requires a proof
from the selector functions. Mixed signed and unsigned rows can share signed
lanes when their operands are explicitly extended to preserve both values.
For three and four factors the pass enumerates typed subset trees and charges
each live subproduct once across roots. It compares the original, greedy and
enumerated trees using estimated partial-product, compression and final-adder
area. For unchanged routing, the default keeps the old Booth-compatible shape
when reassociation would lose a supported kernel without saving a physical
multiplier. Longer chains retain greedy candidates. The frontend reports choices
in `MATRIX_PRODUCT_TREE` and `MATRIX_PRODUCT_TREE_ROUTE`.

The affine binder extracts guarded rows from multi-term addition and subtraction
trees. Each term has a sign and an explicit width conversion. Observable or
multiply used intermediate results remain separate inputs. Narrow intermediate
sums retain their original truncation before a later extension. Mutually
exclusive rows can use a common accumulator width and take their own low result
bits. The binder compares replacing arithmetic roots across the module with
replacing only uses inside a mux cone. It aligns terms to operand ports and
compares decision-tree and shared one-hot control routing. For output bypasses,
a legal decoded route bounds the search for a cheaper decision tree. Each
new reachable decision counts toward this bound, and a tie keeps the direct
route. The frontend log
records the selected groups, member roots, widths and term counts in
`MATRIX_AFFINE_GROUP` and `MATRIX_AFFINE_ROW`.

In the default policy guarded binding competes with signed common pairs across
simultaneously observed rows, movement of a common pair across binary muxes,
and explicit multiply-accumulate compression. The evaluator counts only the
live arithmetic and routing after each candidate. A wider shared sum can
supply a narrow root through its low bits. An externally visible intermediate
or a multiplication used elsewhere remains available. See
`MATRIX_AFFINE_JOINT_ROUND` for quoted alternatives and
`MATRIX_AFFINE_JOINT` for committed replacements.

For experiments, `--matrix-affine legacy --matrix-product-tree legacy`
selects the preceding matrix version. `--matrix-affine retain` bypasses
affine binding; `common`, `mux` and `mac` request a legal candidate of that
family on the first round before automatic selection resumes. The diagnostic
policy `no-mac` keeps automatic ranking but excludes explicit MAC candidates.
`--matrix-product-tree alternate` requests an alternative tree for mapping.
The unchanged backend maps each selected implementation.

The pass then considers moving a complete word operation
across a consumer's mux. Each selected arm specifies a guarded operand pair.
A producer may serve several consumers. The pass rewires each selected use
and preserves other uses and bypass arms. It tries single moves and groups of
moves whose selectors consume common producers. Each trial runs binding and
scores the surviving word operators and muxes against binding the original
graph. During routing, the binder checks for conflicting values before
eliminating a selector and reuses projections with the same guard and value
equality pattern within a graph. The score guides the search. The mapped CombArea comes from DC.

After ordinary binary binding, a final pass jointly routes remaining standalone
two-factor products used by several mux roots. It keeps products with external
consumers live and records accepted plans as `MATRIX_PRODUCT_PAIR_JOINT`.

The front-end log records candidate groups in `MATRIX_LIFT`, selected groups
in `MATRIX_LIFT_ACCEPT`, and the arithmetic type and routing form of each
moved selector in `MATRIX_LIFT_MOVE`. The run report counts factors, candidate
and bound operators, removed operators, and routing bits. MUX widths are the sum of the `$mux` and `$pmux`
B-port widths. Pass peak memory is the process high-water mark when the pass
ends. A missing matrix measurement in the control group denotes an omitted pass.

`run/<name>/results.csv` records mapped CombArea in library area units. Wall time
is the sum of the Yosys process and successful DC process measurements. The
reported DC compile time covers the mapping command. RSS is in KiB. The run
manifest includes the scripts, tools, source inputs, and independently assigned
physical cores. Each case retains its front-end script and log, post-pass
`word.il`, word and pre-techmap statistics, the final mapped netlist, and the
original DC report.

A final netlist can be verified against the original RTL through the root
runner.

    python3 run.py --verify-run wordmatrix --case 146 245 361 1452 1716 4029 1240 --jobs 7

Run the plugin's structural and SAT regressions after building it.

    python3 src/matrix_decomp/tests/check.py run/matrix_plugin_checks

The checker records the inputs and plugin hashes, the Yosys scripts, and proof
logs in the supplied directory.
