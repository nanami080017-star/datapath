# Invoked after the complete stock synth command, before ABC mapping.
set marker [string trim [yosys tee -q -s result.string scratchpad -get datapath.share.experimental_commit]]
set committed [expr {$marker eq "true"}]
set decision [open decision.tsv w]
puts $decision "$committed\t[clock microseconds]"
close $decision
if {!$committed} {exit 0}
