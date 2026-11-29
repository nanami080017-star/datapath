set_app_var sh_continue_on_error false
set_host_options -max_cores 4
set_app_var target_library [list [file normalize ../gscl45nm.db]]
set_app_var link_library [concat "*" $target_library]
file mkdir WORK
define_design_lib WORK -path ./WORK
if {![analyze -format verilog premap.v]} {exit 1}
elaborate tc
current_design tc
if {![link]} {exit 1}
if {![set_map_only [get_designs tc] true]} {exit 1}
puts "DC_MAP_ONLY=[get_attribute [get_designs tc] map_only]"
report_reference -hierarchy > dc_pre_references.rpt
set start_ms [clock milliseconds]
if {![compile]} {exit 1}
set map_elapsed [expr {([clock milliseconds] - $start_ms) / 1000.0}]
puts [format "DC_MAPPING_SECONDS %.3f" $map_elapsed]
report_area > dc_area.rpt
report_reference -hierarchy > dc_mapped_references.rpt
write_file -format verilog -hierarchy -output dc_mapped.v
puts DC_BACKEND_COMPLETE
exit
