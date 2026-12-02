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

proc cell_keys {cells} {
    set keys {}
    foreach_in_collection cell $cells {
        lappend keys "[get_attribute $cell ref_name] [get_object_name $cell]"
    }
    return [lsort -ascii $keys]
}
proc protected_cells {} {
    return [get_cells -quiet -hierarchical -filter {dont_touch == true} *]
}

set file [open ../protected_instances.txt r]
set expected [split [string trim [read $file]] "\n"]
close $file
set adder_filter {is_hierarchical == false && (ref_name == FAX1 || ref_name == HAX1)}
if {[llength $expected] != 0} {
    set targets [get_cells -quiet -hierarchical -filter $adder_filter *]
    set before [cell_keys [protected_cells]]
    if {[cell_keys $targets] ne $expected ||
        [sizeof_collection [filter_collection $targets {dont_touch == true}]] != 0} {
        error "Linked adder types, names or flags differ from the certificate"
    }
    if {![set_dont_touch $targets true]} {exit 1}
    set expected_after [lsort -ascii [concat $before $expected]]
    if {[cell_keys [protected_cells]] ne $expected_after} {
        error "dont_touch changed outside the certified adder set"
    }
    puts "ADDER_PROTECT_APPLIED target=[llength $expected]"
}

report_reference -hierarchy > dc_pre_references.rpt
set start_ms [clock milliseconds]
if {![compile]} {exit 1}
set map_elapsed [expr {([clock milliseconds] - $start_ms) / 1000.0}]
puts [format "DC_MAPPING_SECONDS %.3f" $map_elapsed]

if {[llength $expected] != 0} {
    set post [cell_keys [filter_collection [protected_cells] $adder_filter]]
    if {$post ne $expected} {error "Protected adder types, names or flags changed during mapping"}
    set file [open protected_after_compile.txt w]
    puts $file [join $post "\n"]
    close $file
    puts "ADDER_PROTECT_POST_COMPILE retained=[llength $post]"
}
report_area > dc_area.rpt
report_reference -hierarchy > dc_mapped_references.rpt
write_file -format verilog -hierarchy -output dc_mapped.v
puts DC_BACKEND_COMPLETE
exit
